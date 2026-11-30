/*
 * wifista.cpp - WiFi 站点连接 / 扫描 / 校时 / 下载
 *
 * 射频只有一套，而且这块板子的天线贴着排针，满功率发射会把 3V3 拉塌
 * （见 wifiap.cpp 里的注释），所以 STA 和 AP 一样固定在 8.5dBm。
 *
 * 内存策略：
 *   - 已保存网络、扫描结果都用静态数组，不 malloc；
 *   - 扫描完立刻 WiFi.scanDelete()，把驱动侧那份（几十 KB）还给堆；
 *   - 下载/校时用一个 512B 静态缓冲，边收边写盘。
 */
#include "wifista.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_wifi.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

extern void appLog(const char *fmt, ...);
extern bool appRtcWriteUnix(uint32_t ts);
extern bool webcfgOn();          /* 网页配置的 AP 开着时射频归它 */

#define WF_FILE "/wifi.json"

/* ==================== 已保存网络 ==================== */
struct Saved { char ssid[WF_SSID_MAX + 1]; char pass[WF_PASS_MAX + 1]; };
static Saved gSaved[WF_MAX_SAVED];
static int   gSavedN = 0;

/* ==================== 扫描结果 ==================== */
struct ScanItem { char ssid[33]; int8_t rssi; uint8_t open; };
static ScanItem gScan[WF_SCAN_MAX];
static int      gScanN = 0;

/* ==================== 连接状态 ==================== */
enum { WS_OFF = 0, WS_CONN, WS_OK, WS_FAIL };
static uint8_t  gState = WS_OFF;
static uint32_t gDeadline = 0;
static uint32_t gSyncNext = 0;
static uint8_t  gSyncTries = 0;
static int      gTrying = -1;
static bool     gNeedSync = false;
static char     gCur[WF_SSID_MAX + 1] = "";
static char     gIp[16] = "-";
static bool     gDisabled = false;   /* 用户手动禁用：不自动连、不扫描、不校时 */

static const uint32_t CONN_MS = 25000;   /* 有的路由器 DHCP 慢，给足时间 */

static void copyStr(char *dst, size_t n, const char *src) {
  if (!src) src = "";
  size_t l = strlen(src);
  if (l >= n) l = n - 1;
  memcpy(dst, src, l);
  dst[l] = 0;
}

/* ==================== 持久化 ==================== */
static void wfSave() {
  File f = LittleFS.open(WF_FILE, "w");
  if (!f) { appLog("[sta] save fail\n"); return; }
  f.print("{\"n\":[");
  for (int i = 0; i < gSavedN; i++) {
    if (i) f.print(',');
    f.print("{\"s\":\"");
    for (const char *p = gSaved[i].ssid; *p; p++) {
      if (*p == '"' || *p == '\\') f.print('\\');
      f.print(*p);
    }
    f.print("\",\"p\":\"");
    for (const char *p = gSaved[i].pass; *p; p++) {
      if (*p == '"' || *p == '\\') f.print('\\');
      f.print(*p);
    }
    f.print("\"}");
  }
  f.print("]}");
  f.close();
}

/* 手写解析：这份 JSON 只有我们自己写，格式固定，省掉一整个 Dom 的内存 */
static void wfLoad() {
  gSavedN = 0;
  File f = LittleFS.open(WF_FILE, "r");
  if (!f) return;
  size_t sz = f.size();
  if (sz == 0 || sz > 1024) { f.close(); return; }
  char *buf = (char *)malloc(sz + 1);
  if (!buf) { f.close(); return; }
  size_t rd = f.read((uint8_t *)buf, sz);
  f.close();
  buf[rd] = 0;

  const char *p = buf;
  while (gSavedN < WF_MAX_SAVED && (p = strstr(p, "{\"s\":\"")) != nullptr) {
    p += 6;
    char *out = gSaved[gSavedN].ssid;
    size_t o = 0;
    while (*p && *p != '"' && o < WF_SSID_MAX) {
      if (*p == '\\' && p[1]) p++;
      out[o++] = *p++;
    }
    out[o] = 0;
    if (*p == '"') p++;
    char *pw = gSaved[gSavedN].pass;
    size_t ow = 0;
    const char *q = strstr(p, "\"p\":\"");
    if (q && q - p < 8) {
      q += 5;
      while (*q && *q != '"' && ow < WF_PASS_MAX) {
        if (*q == '\\' && q[1]) q++;
        pw[ow++] = *q++;
      }
      pw[ow] = 0;
      p = q;
    } else {
      pw[0] = 0;
    }
    if (out[0]) gSavedN++;
  }
  free(buf);
  appLog("[sta] saved %d\n", gSavedN);
}

bool wifiStaDisabled() { return gDisabled; }

void wifiStaSetDisabled(bool off) {
  if (gDisabled == off) return;
  gDisabled = off;
  Preferences p;
  p.begin("cfg", false);
  p.putBool("wfoff", off);
  p.end();
  if (off) wifiStaAbort();
  appLog("[sta] %s\n", off ? "disabled" : "enabled");
}

void wifiStaBegin() {
  Preferences p;
  p.begin("cfg", true);
  gDisabled = p.getBool("wfoff", false);
  p.end();
  wfLoad();
  if (gDisabled) appLog("[sta] disabled by user\n");
}

int wifiStaCount() { return gSavedN; }

const char *wifiStaSsid(int i) {
  return (i >= 0 && i < gSavedN) ? gSaved[i].ssid : "";
}
const char *wifiStaPass(int i) {
  return (i >= 0 && i < gSavedN) ? gSaved[i].pass : "";
}

int wifiStaFind(const char *ssid) {
  if (!ssid || !*ssid) return -1;
  for (int i = 0; i < gSavedN; i++)
    if (!strcmp(gSaved[i].ssid, ssid)) return i;
  return -1;
}

bool wifiStaAdd(const char *ssid, const char *pass, bool connectNow) {
  if (!ssid || !*ssid || strlen(ssid) > WF_SSID_MAX) return false;
  if (pass && strlen(pass) > WF_PASS_MAX) return false;
  int i = wifiStaFind(ssid);
  if (i < 0) {
    if (gSavedN >= WF_MAX_SAVED) return false;   /* 满了不自动淘汰，别偷偷丢用户的网 */
    i = gSavedN++;
  }
  copyStr(gSaved[i].ssid, sizeof(gSaved[i].ssid), ssid);
  copyStr(gSaved[i].pass, sizeof(gSaved[i].pass), pass ? pass : "");
  wfSave();
  appLog("[sta] save %s\n", ssid);
  if (connectNow) wifiStaConnectIndex(i);
  return true;
}

bool wifiStaDel(int i) {
  if (i < 0 || i >= gSavedN) return false;
  if (i < gSavedN - 1)
    memmove(&gSaved[i], &gSaved[i + 1], sizeof(Saved) * (size_t)(gSavedN - i - 1));
  gSavedN--;
  wfSave();
  return true;
}

/* ==================== 连接 ==================== */
bool wifiStaConnected() { return gState == WS_OK; }
bool wifiStaConnecting() { return gState == WS_CONN; }
bool wifiStaRadioOn() { return gState == WS_CONN || gState == WS_OK; }
const char *wifiStaCurSsid() { return gCur; }
const char *wifiStaIp() { return gIp; }

int wifiStaRssi() {
  if (gState != WS_OK) return 0;
  int r = (int)WiFi.RSSI();
  return r < 0 ? r : 0;
}
int wifiStaLastStatus() { return (int)WiFi.status(); }

int wifiStaStateText(char *buf, size_t n) {
  const char *s;
  switch (gState) {
    case WS_CONN: s = "连接中"; break;
    case WS_OK:   s = "已连接"; break;
    case WS_FAIL: s = "连接失败"; break;
    default:      s = "未连接"; break;
  }
  snprintf(buf, n, "%s", s);
  return gState;
}

int wifiStaConnectIndex(int i) {
  if (i < 0 || i >= gSavedN) return -1;
  if (gDisabled) return -2;               /* 被手动禁用 */
  if (webcfgOn()) return -1;              /* 网页 AP 占着射频 */

  appLog("[sta] connect %s\n", gSaved[i].ssid);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  WiFi.begin(gSaved[i].ssid,
             gSaved[i].pass[0] ? gSaved[i].pass : (const char *)nullptr);
  copyStr(gCur, sizeof(gCur), gSaved[i].ssid);
  copyStr(gIp, sizeof(gIp), "-");
  gTrying = i;
  gState = WS_CONN;
  gDeadline = millis() + CONN_MS;
  gNeedSync = true;
  gSyncTries = 0;
  gSyncNext = 0;
  return 0;
}

void wifiStaConnectBest() {
  if (gDisabled || gSavedN <= 0 || webcfgOn()) return;
  if (gState != WS_OFF) return;
  wifiStaConnectIndex(0);
}

void wifiStaAbort() {
  if (gState == WS_OFF) return;
  gState = WS_OFF;
  gTrying = -1;
  gNeedSync = false;
  gCur[0] = 0;
  copyStr(gIp, sizeof(gIp), "-");
  if (!webcfgOn()) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
  appLog("[sta] abort\n");
}

void wifiStaPoll() {
  if (gState == WS_OFF) return;

  /* 用户在界面里禁用了 WiFi：立刻收摊，射频也一起关掉 */
  if (gDisabled) {
    gState = WS_OFF; gTrying = -1; gNeedSync = false;
    gCur[0] = 0; copyStr(gIp, sizeof(gIp), "-");
    if (!webcfgOn()) { WiFi.disconnect(true); WiFi.mode(WIFI_OFF); }
    return;
  }

  /* 网页配置一开 AP，射频就归它了；这里只清状态，不去关射频 */
  if (webcfgOn()) {
    gState = WS_OFF; gTrying = -1; gNeedSync = false;
    gCur[0] = 0; copyStr(gIp, sizeof(gIp), "-");
    return;
  }

  if (gState != WS_CONN) return;

  wl_status_t st = WiFi.status();
  if (st == WL_CONNECTED) {
    gState = WS_OK;
    copyStr(gIp, sizeof(gIp), WiFi.localIP().toString().c_str());
    appLog("[sta] ok %s ip %s rssi%d\n", gCur, gIp, (int)WiFi.RSSI());
    return;
  }
  if ((int32_t)(millis() - gDeadline) >= 0) {
    appLog("[sta] fail %s st%d\n", gCur, (int)st);
    gState = WS_FAIL;
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    if (gTrying + 1 < gSavedN) {          /* 还有下一个已保存的网，接着试 */
      appLog("[sta] next %d\n", gTrying + 1);
      wifiStaConnectIndex(gTrying + 1);
      return;
    }
    gTrying = -1;
    gCur[0] = 0;
    copyStr(gIp, sizeof(gIp), "-");
  }
}

void wifiStaSyncStep() {
  if (!gNeedSync || gState != WS_OK) return;
  if ((int32_t)(millis() - gSyncNext) < 0) return;
  if (gSyncTries >= 3) { gNeedSync = false; return; }
  gSyncTries++;
  gSyncNext = millis() + 20000;            /* 失败退避 20 秒，最多试 3 次 */
  bool ok = wifiTimeSync();
  if (ok) gNeedSync = false;
  appLog("[sta] ntp %s %d\n", ok ? "ok" : "fail", (int)gSyncTries);
}

/* ==================== 扫描 ==================== */
int wifiStaScan() {
  gScanN = 0;
  if (gDisabled) return -2;
  if (webcfgOn()) return -1;
  if (ESP.getFreeHeap() < 40000) return -5;

  WiFi.persistent(false);
  if (WiFi.getMode() != WIFI_STA) WiFi.mode(WIFI_STA);   /* 扫描要求 STA 模式开着 */
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  int n = WiFi.scanNetworks(false, false);
  if (n < 0) return n;
  for (int i = 0; i < n && gScanN < WF_SCAN_MAX; i++) {
    String s = WiFi.SSID((uint8_t)i);
    if (s.length() == 0) continue;                   /* 隐藏 SSID 不显示 */
    if (s.length() > WF_SSID_MAX) s = s.substring(0, WF_SSID_MAX);
    copyStr(gScan[gScanN].ssid, sizeof(gScan[gScanN].ssid), s.c_str());
    gScan[gScanN].rssi = (int8_t)WiFi.RSSI((uint8_t)i);
    gScan[gScanN].open = (WiFi.encryptionType((uint8_t)i) == WIFI_AUTH_OPEN);
    gScanN++;
  }
  WiFi.scanDelete();                                  /* 拷贝完就把驱动侧那份还给堆 */
  appLog("[sta] scan %d->%d\n", n, gScanN);
  return gScanN;
}

int wifiStaScanCount() { return gScanN; }
const char *wifiStaScanSsid(int i) {
  return (i >= 0 && i < gScanN) ? gScan[i].ssid : "";
}
int wifiStaScanRssi(int i) { return (i >= 0 && i < gScanN) ? gScan[i].rssi : -127; }
bool wifiStaScanOpen(int i) { return (i >= 0 && i < gScanN) ? (gScan[i].open != 0) : true; }

/* ==================== SNTP ==================== */
/* 发一次 SNTP 查询，2 秒内没回就再发一次。
 * 返回 UTC 整秒（失败 0），并回填服务器时间戳的小数毫秒和往返时延。 */
static uint32_t ntpQuery(const IPAddress &ip, uint32_t ms,
                         uint32_t *fracMs, uint32_t *rttMs) {
  WiFiUDP udp;
  if (!udp.begin(2390)) { appLog("[ntp] udp begin fail\n"); return 0; }

  uint8_t pkt[48];
  memset(pkt, 0, sizeof(pkt));
  pkt[0] = 0x1B;                       /* LI=0 VN=3 Mode=3(client) */

  uint32_t t0 = millis();
  uint32_t secs = 0;
  int sent = 0;
  while ((uint32_t)(millis() - t0) < ms) {
    uint32_t el = millis() - t0;
    if (sent < 2 && (sent == 0 || el > 1200)) {     /* 第一个包可能被丢，再补一个 */
      udp.beginPacket(ip, 123);
      udp.write(pkt, sizeof(pkt));
      udp.endPacket();
      sent++;
    }
    if (udp.parsePacket() >= 48) {
      if (udp.read(pkt, sizeof(pkt)) >= 48) {
        /* 只认服务端回包（mode=4），transmit timestamp 在第 40 字节 */
        uint8_t mode = pkt[0] & 0x07;
        uint32_t s = ((uint32_t)pkt[40] << 24) | ((uint32_t)pkt[41] << 16) |
                     ((uint32_t)pkt[42] << 8)  |  (uint32_t)pkt[43];
        if (mode == 4 && s > 2208988800u && (s - 2208988800u) > 1700000000u) {
          secs = s - 2208988800u;      /* 1900->1970 */
          if (fracMs) {
            /* transmit timestamp 的小数部分是高 16 位的 1/65536 秒 */
            uint32_t f = ((uint32_t)pkt[44] << 8) | (uint32_t)pkt[45];
            *fracMs = (uint32_t)((uint64_t)f * 1000u / 65536u);
          }
          if (rttMs) *rttMs = millis() - t0;
          break;
        }
        appLog("[ntp] bad reply m%u s%u\n", (unsigned)mode, (unsigned)s);
      }
    }
    delay(20);
  }
  udp.stop();
  return secs;
}

/* ---- HTTP Date 兜底：有些网络把 UDP 123 封了 ---- */
static int32_t daysFromYmd(int y, int m, int d) {
  y -= (m <= 2);
  int era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
  unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  return era * 146097 + (int32_t)doe - 719468;
}

/* " Wed, 29 Nov 2026 05:30:00 GMT" -> UTC 秒 */
static uint32_t parseRfc1123(const char *s) {
  static const char *MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
  if (!s) return 0;
  const char *comma = strchr(s, ',');
  if (!comma) return 0;
  const char *p = comma + 1;
  while (*p == ' ') p++;
  int d = atoi(p);
  while (*p && *p != ' ') p++;
  while (*p == ' ') p++;
  int m = 0;
  for (int i = 0; i < 12; i++) if (!strncmp(p, MON[i], 3)) { m = i + 1; break; }
  if (!m) return 0;
  while (*p && *p != ' ') p++;
  while (*p == ' ') p++;
  int y = atoi(p);
  while (*p && *p != ' ') p++;
  while (*p == ' ') p++;
  int hh = atoi(p), mi = 0, ss = 0;
  if (p[2] == ':' && p[5] == ':') { mi = atoi(p + 3); ss = atoi(p + 6); }
  if (d < 1 || d > 31 || y < 2020 || y > 2100) return 0;
  int32_t days = daysFromYmd(y, m, d);
  return (uint32_t)((int64_t)days * 86400 + hh * 3600 + mi * 60 + ss);
}

/* 从 HTTP 响应的 Date 头取时间；这里连的是明文 80 端口 */
static uint32_t httpDateEpoch(const char *host) {
  WiFiClient c;
  c.setTimeout(8);
  if (!c.connect(host, 80)) { appLog("[ntp] http conn %s fail\n", host); return 0; }
  c.print("GET / HTTP/1.0\r\nHost: ");
  c.print(host);
  c.print("\r\nUser-Agent: oled-panel\r\n\r\n");

  char date[48] = {0};
  for (int i = 0; i < 24; i++) {
    String line = c.readStringUntil('\n');
    if (!line.length()) break;
    if (!strncasecmp(line.c_str(), "Date:", 5)) {
      snprintf(date, sizeof(date), "%s", line.c_str() + 5);
      break;
    }
    if (line.length() > 200) break;
  }
  c.stop();
  return date[0] ? parseRfc1123(date) : 0;
}

bool wifiTimeSync() {
  if (gDisabled) { appLog("[ntp] wifi disabled\n"); return false; }
  if (gState != WS_OK) { appLog("[ntp] no link\n"); return false; }
  if (ESP.getFreeHeap() < 40000) { appLog("[ntp] low heap\n"); return false; }

  uint32_t secs = 0, frac = 0, rtt = 0;

  /* 先按域名来；一台不行就换下一台 */
  static const char *SRV[2] = { "pool.ntp.org", "ntp.aliyun.com" };
  for (int s = 0; s < 2 && !secs; s++) {
    IPAddress ip;
    if (!WiFi.hostByName(SRV[s], ip) || ip == IPAddress(0, 0, 0, 0)) {
      appLog("[ntp] dns %s fail\n", SRV[s]);
      continue;
    }
    secs = ntpQuery(ip, 4000, &frac, &rtt);
    if (!secs) appLog("[ntp] no reply %s %s\n", SRV[s], ip.toString().c_str());
  }

  /* 域名解析都挂了就直接打到已知 IP（阿里云 NTP） */
  if (!secs) {
    static const uint8_t RAW[2][4] = { { 203, 107, 6, 88 }, { 120, 25, 115, 20 } };
    for (int i = 0; i < 2 && !secs; i++) {
      IPAddress ip(RAW[i][0], RAW[i][1], RAW[i][2], RAW[i][3]);
      secs = ntpQuery(ip, 4000, &frac, &rtt);
      if (!secs) appLog("[ntp] no reply %s\n", ip.toString().c_str());
    }
  }

  if (secs) {
    /* 对齐到整秒再写：NTP 只给整秒，如果正好在"秒中间"写 RTC，时钟就会
     * 系统性偏慢最多 1 秒。这里换算出现在离服务器整秒还有多久，等过去再写
     * secs+1，写入误差就只剩几毫秒。 */
    uint32_t pos = (frac + rtt / 2) % 1000;      /* 当前处在这一秒的第几毫秒 */
    uint32_t wait = (1000 - pos) % 1000;
    if (wait > 0) delay(wait);
    bool ok = appRtcWriteUnix(secs + 1);
    appLog("[ntp] sntp %s ts%u +%ums rtt%ums\n", ok ? "ok" : "rtc fail",
           (unsigned)(secs + 1), (unsigned)wait, (unsigned)rtt);
    if (ok) return true;
  }

  /* UDP 被封的网络：退一步用 HTTP 的 Date 头 */
  if (ESP.getFreeHeap() < 40000) return false;
  static const char *WEB[2] = { "www.baidu.com", "www.qq.com" };
  for (int i = 0; i < 2; i++) {
    uint32_t t = httpDateEpoch(WEB[i]);
    if (!t) { appLog("[ntp] http %s fail\n", WEB[i]); continue; }
    bool ok = appRtcWriteUnix(t);
    appLog("[ntp] http %s ts%u %s\n", WEB[i], (unsigned)t, ok ? "ok" : "rtc fail");
    if (ok) return true;
  }
  return false;
}

/* ==================== HTTP 下载 ==================== */
bool netHttpsReady() { return false; }   /* TLS 占位，见文件末尾注释 */

/* 只解析 http://host[:port]/path，https 直接判失败 */
static int parseUrl(const char *url, char *host, size_t hn, uint16_t *port,
                    const char **path) {
  if (!url) return -2;
  if (!strncmp(url, "https://", 8)) return -2;
  if (strncmp(url, "http://", 7)) return -2;
  const char *p = url + 7;
  const char *slash = strchr(p, '/');
  if (!slash) return -2;
  const char *colon = (const char *)memchr(p, ':', (size_t)(slash - p));
  size_t hl = colon ? (size_t)(colon - p) : (size_t)(slash - p);
  if (hl == 0 || hl >= hn) return -2;
  memcpy(host, p, hl);
  host[hl] = 0;
  *port = 80;
  if (colon) {
    int v = atoi(colon + 1);
    if (v <= 0 || v > 65535) return -2;
    *port = (uint16_t)v;
  }
  *path = slash;
  return 0;
}

int netFetchToFile(const char *url, const char *path) {
  if (gState != WS_OK) return -1;
  if (ESP.getFreeHeap() < 45000) return -5;

  char host[64];
  uint16_t port = 80;
  const char *reqPath = nullptr;
  int pr = parseUrl(url, host, sizeof(host), &port, &reqPath);
  if (pr) { appLog("[http] url bad %d\n", pr); return pr; }

  WiFiClient c;
  c.setTimeout(10);
  appLog("[http] %s:%u%s\n", host, (unsigned)port, reqPath);
  if (!c.connect(host, port)) { appLog("[http] conn fail\n"); return -3; }

  c.print("GET ");
  c.print(reqPath);
  c.print(" HTTP/1.0\r\nHost: ");
  c.print(host);
  c.print("\r\nUser-Agent: oled-panel\r\nConnection: close\r\n\r\n");

  /* 读状态行 + 头，拿到 200 才收正文 */
  String line = c.readStringUntil('\n');
  int code = 0;
  { const char *sp = strchr(line.c_str(), ' ');
    if (sp) code = atoi(sp + 1); }
  long contentLen = -1;
  for (;;) {
    line = c.readStringUntil('\n');
    if (line.length() == 0 || line == "\r") break;
    if (!strncasecmp(line.c_str(), "Content-Length:", 15))
      contentLen = atol(line.c_str() + 15);
    if (line.length() > 200) break;
  }
  if (code != 200) {
    appLog("[http] http %d\n", code);
    c.stop();
    return -3;
  }
  size_t free = LittleFS.totalBytes() - LittleFS.usedBytes();
  if (contentLen > 0 && (size_t)contentLen + 1024 > free) {
    appLog("[http] no space %ld>%u\n", contentLen, (unsigned)free);
    c.stop();
    return -4;
  }

  File f = LittleFS.open(path, "w");
  if (!f) { c.stop(); return -4; }

  static uint8_t buf[512];
  int total = 0;
  uint32_t idle = millis();
  for (;;) {
    int n = c.read(buf, sizeof(buf));
    if (n > 0) {
      if ((int)f.write(buf, (size_t)n) != n) { total = -4; break; }
      total += n;
      idle = millis();
    } else if (!c.connected() || (uint32_t)(millis() - idle) > 10000) {
      break;
    } else {
      delay(20);
    }
  }
  f.close();
  c.stop();
  appLog("[http] got %d\n", total);
  return total;
}

/*
 * ---- HTTPS / 阅读器进度同步（占位，暂不实现）----
 * 真做的时候要打开 mbedTLS（WiFiClientSecure + 根证书），flash +60~80KB，
 * 每次握手要 40~50KB 连续堆。阅读器打开书时也占着文件缓冲，
 * 所以两者必须互斥：只在"不在阅读器里"的时机做同步。
 * 现在把接口留出来，调用方按 false 处理即可。
 */
bool netReaderSyncProgress() { return false; }
