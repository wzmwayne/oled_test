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
#include "timetable.h"
#include "reader.h"
#include "wifiap.h"

extern void appLog(const char *fmt, ...);
extern bool appRtcWriteUnix(uint32_t ts);
extern bool appRtcReadUnix(uint32_t *ts);
extern int  btCfgGetTz();
extern void btCfgSetTz(int tz);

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
  d["ip"] = webcfgIp();
  d["ssid"] = gSsid;
  d["clients"] = webcfgClients();
  d["free"] = (uint32_t)(LittleFS.totalBytes() - LittleFS.usedBytes());
  d["total"] = (uint32_t)LittleFS.totalBytes();
  d["heap"] = (uint32_t)ESP.getFreeHeap();
  d["uptime"] = (uint32_t)(millis() / 1000);
  d["tt"] = ttCount();
  d["tz"] = btCfgGetTz();
  uint32_t ts = 0;
  d["ts"] = appRtcReadUnix(&ts) ? ts : 0;
  jsonDoc(d);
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
  int n = ttLoadJson(body.c_str(), body.length());
  if (n < 0) { jsonOk(false, "JSON 解析失败或格式不对"); return; }
  JsonDocument d;
  d["ok"] = true;
  d["count"] = n;
  jsonDoc(d);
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
    appLog("[web] 上传开始 %s\r\n", gUpName);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (gUpBad || !gUp) return;
    if (gUp.write(up.buf, up.currentSize) != up.currentSize) {
      gUpBad = true;
      appLog("[web] 写盘失败，空间不足？\r\n");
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
      appLog("[web] 上传完成 %s %u B\r\n", gUpName, (unsigned)gUpLen);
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
/* 只有一处 CSS：布局与分页；其余全用标签本来的样子 */
static const char PAGE[] PROGMEM =
"<!doctype html><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>OLED-Panel</title>"
"<style>body{font:14px/1.6 monospace;margin:12px;max-width:40rem}"
"table{border-collapse:collapse}td,th{padding:2px 10px 2px 0;text-align:left}"
"section{margin:18px 0}.row{margin:6px 0}</style>"
"<section><h3>设备</h3><div id=info>读取中…</div>"
"<div class=row><button onclick=info()>刷新</button></div></section>"
"<section><h3>时间</h3>"
"<div class=row>时区 <input id=tz size=4 value=8> "
"<button onclick=setTime()>用本机时间同步</button></div>"
"<div class=row id=timeMsg></div></section>"
"<section><h3>课表 <span id=ttc></span></h3>"
"<div class=row><button onclick=ttLoad()>读取</button>"
"<button onclick=ttSave()>写入</button>"
"<button onclick=ttFlip()>单双周互换</button>"
"<button onclick=ttClear()>清空</button></div>"
"<div class=row><textarea id=tt rows=8 style='width:100%'></textarea></div>"
"<div class=row id=ttMsg></div></section>"
"<section><h3>书籍 <span id=bkc></span></h3>"
"<div class=row><input type=file id=f accept=.ezzbk> "
"<button onclick=up()>上传</button> "
"<button onclick=books(-1)>&lt;</button> <span id=pg></span> "
"<button onclick=books(1)>&gt;</button></div>"
"<table id=bk></table><div class=row id=bkMsg></div></section>"
"<script>"
"var $=function(s){return document.querySelector(s)};"
"function J(u,o){return fetch(u,o).then(function(r){return r.json()})}"
"function P(u,b){return J(u,{method:'POST',body:b})}"
"function esc(s){return String(s).split('&').join('&amp;')"
".split('<').join('&lt;').split('>').join('&gt;')"
".split(String.fromCharCode(34)).join('&quot;')}"
"function info(){J('/api/info').then(function(d){"
"$('#info').textContent='IP '+d.ip+'  客户端 '+d.clients+'  剩余 '+"
"((d.free/1024)|0)+'KB / '+((d.total/1024)|0)+'KB  堆 '+((d.heap/1024)|0)+"
"'KB  已开机 '+d.uptime+'s';"
"$('#tz').value=d.tz;$('#ttc').textContent=d.tt+' 条'})}"
"function setTime(){var tz=+$('#tz').value||0;"
"P('/api/time',JSON.stringify({ts:Math.floor(Date.now()/1000),tz:tz}))"
".then(function(d){$('#timeMsg').textContent=d.msg||'ok';info()})}"
"function ttLoad(){J('/api/tt').then(function(d){"
"$('#tt').value=JSON.stringify({c:d.c},null,1);"
"$('#ttMsg').textContent='共 '+d.c.length+' 条'})}"
"function ttSave(){var v;try{v=JSON.parse($('#tt').value)}"
"catch(e){return alert('JSON 格式不对')}"
"P('/api/tt',JSON.stringify(v)).then(function(d){"
"$('#ttMsg').textContent=d.ok?('已写入 '+d.count+' 条'):('失败：'+d.msg);info()})}"
"function ttFlip(){P('/api/tt/flip','{}').then(function(d){"
"$('#ttMsg').textContent='互换 '+d.changed+' 条';ttLoad()})}"
"function ttClear(){if(!confirm('清空设备上的全部课表？'))return;"
"P('/api/tt/clear','{}').then(function(){"
"$('#ttMsg').textContent='已清空';info()})}"
"var page=0;"
"function books(dp){page+=dp;if(page<0)page=0;"
"J('/api/books?page='+page).then(function(d){page=d.page;"
"$('#pg').textContent=(d.page+1)+' / '+d.pages;"
"$('#bkc').textContent=d.total+' 本';"
"var h='<tr><th>书名</th><th>文件</th><th>大小</th><th></th></tr>';"
"for(var i=0;i<d.items.length;i++){var b=d.items[i];"
"h+='<tr><td>'+esc(b.title||b.name)+'</td><td>'+esc(b.name)+'</td><td>'+"
"((b.size/1024)|0)+'KB</td><td><button onclick=del(\''+"
"encodeURIComponent(b.name)+'\')>删除</button></td></tr>'}"
"$('#bk').innerHTML=h})}"
"function del(n){if(!confirm('删除 '+decodeURIComponent(n)+' ?'))return;"
"J('/api/book?name='+n,{method:'DELETE'}).then(function(d){"
"$('#bkMsg').textContent=d.msg||'';books(0)})}"
"function up(){var f=$('#f').files[0];if(!f)return alert('先选一个 .ezzbk');"
"var fd=new FormData();fd.append('f',f,f.name);"
"$('#bkMsg').textContent='上传中…';"
"J('/api/book',{method:'POST',body:fd}).then(function(d){"
"$('#bkMsg').textContent=d.ok?('已上传 '+d.name+' '+((d.size/1024)|0)+'KB')"
":('失败：'+d.msg);books(0);info()})}"
"info();books(0);"
"</script>";

/* ==================== 路由 ==================== */
static void bindRoutes() {
  gSrv->on("/", []() { gSrv->send_P(200, "text/html; charset=utf-8", PAGE); });
  gSrv->on("/api/info", HTTP_GET, apiInfo);
  gSrv->on("/api/time", HTTP_POST, apiSetTime);
  gSrv->on("/api/tt", HTTP_GET, apiTtGet);
  gSrv->on("/api/tt", HTTP_POST, apiTtSet);
  gSrv->on("/api/tt/clear", HTTP_POST, apiTtClear);
  gSrv->on("/api/tt/flip", HTTP_POST, apiTtFlip);
  gSrv->on("/api/books", HTTP_GET, apiBooks);
  gSrv->on("/api/book", HTTP_DELETE, apiBookDel);
  gSrv->on("/api/book", HTTP_POST, apiBookUploadDone, handleUpload);
  gSrv->onNotFound([]() { gSrv->send(404, "text/plain", "not found"); });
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
    appLog("[web] 热点没起来，网页配置不可用\r\n");
    return;
  }

  gSrv = new WebServer(80);
  bindRoutes();
  gSrv->begin();
  gOn = true;
  appLog("[web] http://%s  密码 %s\r\n", webcfgIp(), gPass);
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
