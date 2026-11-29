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

static const uint32_t CONN_MS = 15000;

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

void wifiStaBegin() { wfLoad(); }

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
  if (gSavedN <= 0 || webcfgOn()) return;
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
    gCur[0] = 0;
    copyStr(gIp, sizeof(gIp), "-");
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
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
bool wifiTimeSync() {
  if (gState != WS_OK) return false;
  if (ESP.getFreeHeap() < 40000) return false;

  /* 有些内网只放行国内源：pool.ntp.org 解析不到就换 ntp.aliyun.com */
  IPAddress ip;
  const char *hosts[2] = { "pool.ntp.org", "ntp.aliyun.com" };
  bool resolved = false;
  for (int i = 0; i < 2 && !resolved; i++) {
    resolved = WiFi.hostByName(hosts[i], ip) && ip != IPAddress(0, 0, 0, 0);
    if (!resolved) appLog("[ntp] dns %s fail\n", hosts[i]);
  }
  if (!resolved) return false;

  WiFiUDP udp;
  if (!udp.begin(2390)) return false;
  uint8_t pkt[48];
  memset(pkt, 0, sizeof(pkt));
  pkt[0] = 0x1B;                       /* LI=0 VN=3 Mode=3(client) */
  udp.beginPacket(ip, 123);
  udp.write(pkt, sizeof(pkt));
  udp.endPacket();

  uint32_t t0 = millis();
  bool ok = false;
  uint32_t secs = 0;
  while ((uint32_t)(millis() - t0) < 3000) {
    int sz = udp.parsePacket();
    if (sz >= 48) {
      if (udp.read(pkt, sizeof(pkt)) >= 48) {
        secs = ((uint32_t)pkt[40] << 24) | ((uint32_t)pkt[41] << 16) |
               ((uint32_t)pkt[42] << 8)  |  (uint32_t)pkt[43];
        secs -= 2208988800u;           /* 1900->1970 */
        ok = (secs > 1600000000u);     /* 2020-09 之后才算有效，防止包没填 */
      }
      break;
    }
    delay(20);
  }
  udp.stop();
  if (!ok) return false;
  return appRtcWriteUnix(secs);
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
