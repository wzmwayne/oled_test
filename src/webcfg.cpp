/*
 * webcfg.cpp - WiFi 网页配置
 *
 * 与蓝牙配置等价：设备信息 / 时间 / 课表 / 书籍（上传-删除-进度）。
 * AP 用 8.5dBm（SuperMini 板载天线满功率会把 3V3 拉塌，见 wifiap.cpp）。
 *
 * 网页只有一处 CSS：布局与分页。其余全靠标签本身。
 * 传输全部走 fetch + JSON；书走 multipart 流式写盘，不在 RAM 里攒整本。
 */
#include "webcfg.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <esp_random.h>
#include <string.h>
#include <time.h>
#include "miniz.h"
#include "timetable.h"
#include "reader.h"
#include "wifiap.h"
#include "wifista.h"

extern void appLog(const char *fmt, ...);
extern bool appRtcWriteUnix(uint32_t ts);
extern bool appRtcReadUnix(uint32_t *ts);
extern int  btCfgGetTz();
extern void btCfgSetTz(int tz);
extern bool btIsConnected();

#define BOOK_DIR "/books"
#define PAGE_SZ  8

static WebServer *gSrv = nullptr;
static char  gSsid[24] = "OLED-Panel";
static char  gPass[12] = "";
static bool  gOn = false;
static bool  gFail = false;         /* 上次启动失败，页面显示原因 */

static File     gUp;
static char     gUpName[40] = "";
static uint32_t gUpLen = 0;
static bool     gUpBad = false;

bool webcfgOn() { return gOn; }
bool webcfgFailed() { return gFail; }
const char *webcfgSsid() { return gSsid; }
const char *webcfgPass() { return gPass; }
const char *webcfgIp()   { return "192.168.4.1"; }
int  webcfgClients()     { return gOn ? (int)WiFi.softAPgetStationNum() : 0; }

static void jsonOk(bool ok, const char *msg) {
  JsonDocument d;
  d["ok"] = ok;
  if (msg) d["msg"] = msg;
  String s;
  serializeJson(d, s);
  gSrv->send(200, "application/json; charset=utf-8", s);
}

static void jsonDoc(JsonDocument &d) {
  String s;
  serializeJson(d, s);
  gSrv->send(200, "application/json; charset=utf-8", s);
}

static bool bookNameOk(const char *n) {
  size_t l = strlen(n);
  if (l == 0 || l > 32) return false;
  if (strstr(n, "/") || strstr(n, "\\") || strstr(n, ":")) return false;
  return l > 6 && !strcasecmp(n + l - 6, ".ezzbk");
}

static void sanitizeName(const char *in, char *out, size_t n) {
  size_t o = 0;
  const char *base = strrchr(in, '/');
  base = base ? base + 1 : in;
  for (const char *p = base; *p && o + 1 < n; p++) {
    char c = *p;
    if (c == '/' || c == '\\' || c == ':') c = '_';
    out[o++] = c;
  }
  out[o] = 0;
  size_t l = strlen(out);
  if (l > 6 && !strcasecmp(out + l - 6, ".ezzbk")) out[l - 6] = 0;
  if (strlen(out) > 26) {
    size_t k = 26;
    while (k > 0 && ((uint8_t)out[k] & 0xC0) == 0x80) k--;
    out[k] = 0;
  }
  strncat(out, ".ezzbk", n - strlen(out) - 1);
}

static void apiInfo() {
  JsonDocument d;
  d["ok"] = true;
  d["ssid"] = gSsid;
  d["ip"] = webcfgIp();
  d["clients"] = webcfgClients();
  d["chip"] = ESP.getChipModel();
  d["mhz"] = (uint32_t)ESP.getCpuFreqMHz();
  d["sdk"] = ESP.getSdkVersion();
  d["fw"] = (uint32_t)(ESP.getSketchSize() / 1024);
  d["heap"] = (uint32_t)(ESP.getFreeHeap() / 1024);
  d["heapmin"] = (uint32_t)(ESP.getMinFreeHeap() / 1024);
  d["up"] = (uint32_t)(millis() / 1000);
  d["fsfree"] = (uint32_t)((LittleFS.totalBytes() - LittleFS.usedBytes()) / 1024);
  d["fstotal"] = (uint32_t)(LittleFS.totalBytes() / 1024);
  d["tt"] = ttCount();
  d["tz"] = btCfgGetTz();
  d["bt"] = btIsConnected();
  d["wifi"] = wifiStaConnected();
  d["wfdis"] = wifiStaDisabled();
  d["wifis"] = wifiStaCurSsid();
  d["wip"] = wifiStaIp();
  d["tturl"] = ttIsRemote() ? ttRemoteUrl() : "";
  uint32_t ts = 0;
  if (appRtcReadUnix(&ts)) {
    d["ts"] = ts;
    /* 设备本地时间也直接给出来，网页不用再猜时区 */
    time_t tt = (time_t)ts + (time_t)btCfgGetTz() * 3600;
    struct tm tmv;
    gmtime_r(&tt, &tmv);
    char b[24];
    snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    d["local"] = b;
  } else {
    d["ts"] = 0;
    d["local"] = "-";
  }
  jsonDoc(d);
}

/* ---- WiFi 已保存网络 ---- */
static void apiWifiGet() {
  JsonDocument d;
  d["ok"] = true;
  d["disabled"] = wifiStaDisabled();
  d["cur"] = wifiStaCurSsid();
  d["ip"] = wifiStaIp();
  d["up"] = wifiStaConnected();
  JsonArray arr = d["saved"].to<JsonArray>();
  for (int i = 0; i < wifiStaCount(); i++) {
    JsonObject o = arr.add<JsonObject>();
    o["s"] = wifiStaSsid(i);
    o["cur"] = (wifiStaConnected() && !strcmp(wifiStaSsid(i), wifiStaCurSsid())) ? 1 : 0;
  }
  jsonDoc(d);
}

static void apiWifiSet() {
  JsonDocument d;
  if (deserializeJson(d, gSrv->arg("plain"))) { jsonOk(false, "JSON 解析失败"); return; }
  const char *s = d["ssid"] | "";
  const char *p = d["pass"] | "";
  /* AP 模式下射频归热点用，这里只存不连，下次开机或进 WiFi 应用才连 */
  if (!wifiStaAdd(s, p, false)) { jsonOk(false, "保存失败（SSID 空或已存满 4 个）"); return; }
  jsonOk(true, "已保存，重启或进 WiFi 应用后连接");
}

static void apiWifiDel() {
  int i = wifiStaFind(gSrv->arg("ssid").c_str());
  if (i < 0) { jsonOk(false, "没有这个网络"); return; }
  wifiStaDel(i);
  jsonOk(true, "已删除");
}

static void apiNtp() {
  if (!wifiStaConnected()) { jsonOk(false, "没有连上 WiFi"); return; }
  bool ok = wifiTimeSync();
  jsonOk(ok, ok ? "校时成功" : "校时失败");
}

static void apiSetTime() {
  JsonDocument d;
  if (deserializeJson(d, gSrv->arg("plain"))) { jsonOk(false, "JSON 解析失败"); return; }
  uint32_t ts = d["ts"] | 0u;
  int tz = d["tz"] | btCfgGetTz();
  if (tz < -12 || tz > 14) { jsonOk(false, "时区范围 -12..14"); return; }
  btCfgSetTz(tz);
  if (ts == 0) { jsonOk(false, "时间戳无效"); return; }
  bool ok = appRtcWriteUnix(ts);
  jsonOk(ok, ok ? "时间已写入" : "写 RTC 失败");
}

static void apiTtGet() {
  JsonDocument d;
  if (ttIsRemote()) d["url"] = ttRemoteUrl();
  JsonArray arr = d["c"].to<JsonArray>();
  for (int i = 0; i < ttCount(); i++) {
    const TtCourse *c = ttGet(i);
    if (!c) continue;
    JsonObject o = arr.add<JsonObject>();
    o["n"] = c->name;
    o["d"] = c->day;
    o["s"] = c->start;
    o["e"] = c->end;
    o["p"] = c->parity;
    if (c->global) o["g"] = 1;
  }
  jsonDoc(d);
}

static void apiTtSet() {
  String body = gSrv->arg("plain");
  JsonDocument d;
  if (!deserializeJson(d, body) && d["c"].isNull()) {
    /* {"url":"http://..."} -> 网络课表；url 为空 -> 改回本地课表 */
    if (!ttSetRemote(d["url"] | "")) { jsonOk(false, "链接不合法"); return; }
    JsonDocument r;
    r["ok"] = true;
    r["remote"] = ttIsRemote();
    r["count"] = ttCount();
    jsonDoc(r);
    return;
  }
  int n = ttLoadJson(body.c_str(), body.length());
  if (n < 0) { jsonOk(false, "JSON 解析失败或格式不对"); return; }
  JsonDocument d2;
  d2["ok"] = true;
  d2["count"] = n;
  jsonDoc(d2);
}

static void apiTtClear() { ttClear(); jsonOk(true, "课表已清空"); }

static void apiTtFlip() {
  int n = ttFlipParity();
  JsonDocument d;
  d["ok"] = true;
  d["changed"] = n;
  jsonDoc(d);
}

static bool isBookName(const char *b) {
  size_t l = strlen(b);
  return l > 6 && !strcasecmp(b + l - 6, ".ezzbk");
}

static void apiBooks() {
  int page = gSrv->arg("page").toInt();
  if (page < 0) page = 0;

  int total = 0;
  File dir0 = LittleFS.open(BOOK_DIR);
  if (dir0) {
    for (File f = dir0.openNextFile(); f; f = dir0.openNextFile()) {
      if (!f.isDirectory()) {
        const char *nm = f.name();
        const char *b = strrchr(nm, '/');
        b = b ? b + 1 : nm;
        if (isBookName(b)) total++;
      }
      f.close();
    }
    dir0.close();
  }
  int pages = (total + PAGE_SZ - 1) / PAGE_SZ;
  if (pages == 0) pages = 1;
  if (page >= pages) page = pages - 1;

  JsonDocument d;
  d["ok"] = true;
  d["total"] = total;
  d["page"] = page;
  d["pages"] = pages;
  JsonArray arr = d["items"].to<JsonArray>();

  int idx = 0, shown = 0;
  File dir = LittleFS.open(BOOK_DIR);
  if (dir) {
    for (File f = dir.openNextFile(); f && shown < PAGE_SZ; f = dir.openNextFile()) {
      if (!f.isDirectory()) {
        const char *nm = f.name();
        const char *b = strrchr(nm, '/');
        b = b ? b + 1 : nm;
        if (isBookName(b)) {
          if (idx >= page * PAGE_SZ) {
            char title[RD_TITLE_MAX];
            rdBookMetaTitle(b, title, sizeof(title));
            JsonObject o = arr.add<JsonObject>();
            o["name"] = b;
            o["title"] = title;
            o["size"] = (uint32_t)f.size();
            shown++;
          }
          idx++;
        }
      }
      f.close();
    }
    dir.close();
  }
  jsonDoc(d);
}

static void apiBookDel() {
  String name = gSrv->arg("name");
  if (!bookNameOk(name.c_str())) { jsonOk(false, "文件名不合法"); return; }
  char path[64];
  snprintf(path, sizeof(path), BOOK_DIR "/%s", name.c_str());
  bool ok = LittleFS.remove(path);
  if (!ok && !LittleFS.exists(path)) ok = true;
  if (ok) rdForget(name.c_str());
  jsonOk(ok, ok ? "已删除" : "文件不存在");
}

static void handleUpload() {
  HTTPUpload &up = gSrv->upload();
  if (up.status == UPLOAD_FILE_START) {
    gUpBad = false;
    gUpLen = 0;
    sanitizeName(up.filename.c_str(), gUpName, sizeof(gUpName));
    if (!bookNameOk(gUpName)) { gUpBad = true; return; }
    if (!LittleFS.exists(BOOK_DIR)) LittleFS.mkdir(BOOK_DIR);
    char path[64];
    snprintf(path, sizeof(path), BOOK_DIR "/%s", gUpName);
    gUp = LittleFS.open(path, "w");
    if (!gUp) { gUpBad = true; return; }
    appLog("[web] up %s\n", gUpName);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (gUpBad || !gUp) return;
    if (gUp.write(up.buf, up.currentSize) != up.currentSize) {
      gUpBad = true;
      appLog("[web] write fail\n");
      return;
    }
    gUpLen += up.currentSize;
  } else if (up.status == UPLOAD_FILE_END) {
    if (gUp) gUp.close();
    if (gUpBad) {
      char path[64];
      snprintf(path, sizeof(path), BOOK_DIR "/%s", gUpName);
      LittleFS.remove(path);
    } else {
      rdForget(gUpName);
      rdScan();
      appLog("[web] done %s %u\n", gUpName, (unsigned)gUpLen);
    }
  }
}

static void apiBookUploadDone() {
  if (gUpBad) { jsonOk(false, "上传失败（文件名不合法或空间不足）"); return; }
  JsonDocument d;
  d["ok"] = true;
  d["name"] = gUpName;
  d["size"] = gUpLen;
  jsonDoc(d);
}

/* ==================== 页面 ==================== */
/* 页面在 tools/webpage.html，构建期由 tools/pack_page.py 压成
 * src/webpage_gz.h（raw deflate），运行时用 ROM tinfl 解到 4KB 缓冲再发。 */
#include "webpage_gz.h"

static uint8_t *pageBuf = nullptr;

static bool pageSend() {
  if (!pageBuf) {
    pageBuf = (uint8_t *)malloc(WEBPAGE_LEN + 1);
    if (!pageBuf) return false;
  }
  static tinfl_decompressor tinf;         /* 约 11KB，只在这一处用 */
  tinfl_init(&tinf);
  size_t inLen = WEBPAGE_GZ_LEN, outLen = WEBPAGE_LEN;
  tinfl_status st = tinfl_decompress(&tinf, WEBPAGE_GZ, &inLen,
                                     pageBuf, pageBuf, &outLen,
                                     TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  if (st != TINFL_STATUS_DONE || outLen != WEBPAGE_LEN) {
    gSrv->send(500, "text/plain", "page err");
    return false;
  }
  pageBuf[WEBPAGE_LEN] = 0;      /* send_P 靠 strlen 求长度，没这个 0 会多吐一段垃圾 */
  gSrv->send_P(200, "text/html; charset=utf-8", (const char *)pageBuf);
  return true;
}

/* ==================== 路由 ==================== */
static void bindRoutes() {
  gSrv->on("/", []() { pageSend(); });
  gSrv->on("/api/info", HTTP_GET, apiInfo);
  gSrv->on("/api/time", HTTP_POST, apiSetTime);
  gSrv->on("/api/tt", HTTP_GET, apiTtGet);
  gSrv->on("/api/tt", HTTP_POST, apiTtSet);
  gSrv->on("/api/tt/clear", HTTP_POST, apiTtClear);
  gSrv->on("/api/tt/flip", HTTP_POST, apiTtFlip);
  gSrv->on("/api/wifi", HTTP_GET, apiWifiGet);
  gSrv->on("/api/wifi", HTTP_POST, apiWifiSet);
  gSrv->on("/api/wifi", HTTP_DELETE, apiWifiDel);
  gSrv->on("/api/ntp", HTTP_POST, apiNtp);
  gSrv->on("/api/books", HTTP_GET, apiBooks);
  gSrv->on("/api/book", HTTP_DELETE, apiBookDel);
  gSrv->on("/api/book", HTTP_POST, apiBookUploadDone, handleUpload);
  gSrv->onNotFound([]() { gSrv->send(404, "text/plain", "not found"); });
}

/* 用屏幕上输入法敲出来的 SSID/口令起 AP */
void webcfgBeginEx(const char *ssid, const char *pass) {
  if (gOn) return;
  gFail = false;
  snprintf(gSsid, sizeof(gSsid), "%s", (ssid && *ssid) ? ssid : "OLED-Panel");
  snprintf(gPass, sizeof(gPass), "%s", pass ? pass : "");
  if (!wifiApStart(gSsid, gPass, 6)) {
    gFail = true;
    appLog("[web] ap fail\n");
    return;
  }
  gSrv = new WebServer(80);
  bindRoutes();
  gSrv->begin();
  gOn = true;
  appLog("[web] %s pw %s\n", webcfgIp(), gPass);
}

void webcfgBegin() {
  if (gOn) return;
  gFail = false;
  /* WPA2 口令必须 8~63 位：给 8 位数字，屏幕上用 1 倍字显示正好放得下 */
  snprintf(gPass, sizeof(gPass), "%08u",
           (unsigned)(10000000u + (esp_random() % 90000000u)));
  snprintf(gSsid, sizeof(gSsid), "OLED-%04X", (unsigned)(esp_random() & 0xFFFF));

  if (!wifiApStart(gSsid, gPass, 6)) {
    gFail = true;
    gPass[0] = 0;
    appLog("[web] ap fail\n");
    return;
  }

  gSrv = new WebServer(80);
  bindRoutes();
  gSrv->begin();
  gOn = true;
  appLog("[web] %s pw %s\n", webcfgIp(), gPass);
}

/* 主循环必须持续调用：WebServer 是轮询式的，不调 handleClient
 * 就只完成 TCP 握手、永远不回响应 —— 表现就是浏览器/curl 一直转圈。 */
void webcfgPoll() {
  if (gOn && gSrv) gSrv->handleClient();
}

void webcfgEnd() {
  if (gOn) {
    if (gSrv) { gSrv->stop(); delete gSrv; gSrv = nullptr; }
    gOn = false;
  }
  wifiApStop();
}
