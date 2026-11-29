/*
 * wifiap.cpp - WiFi AP 试验
 *
 * SuperMini 的板载天线贴着排针：默认 19.5dBm 发射时峰值电流把 3V3 拉塌，
 * 同时近场耦合让天线失谐，表现是 AP 时有时无、手机扫不到。
 * 这里固定把最大发射功率压到 8.5dBm（=34，单位 0.25dBm）再起 AP。
 * 注意：esp_wifi_set_max_tx_power 必须在 esp_wifi_start() 之后调用，
 * 所以顺序是 mode() -> setTxPower() -> softAP()。
 */
#include "wifiap.h"
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>

extern void appLog(const char *fmt, ...);

static bool     gOn = false;
static int      gClients = -1;
static uint32_t gNextPoll = 0;
static char     gIp[16] = "-";     /* 不返回 String 的临时缓冲 */

bool wifiApOn() { return gOn; }
const char *wifiApIp() { return gIp; }
int  wifiApClients() { return gOn ? (int)WiFi.softAPgetStationNum() : 0; }

bool wifiApStart(const char *ssid, const char *pass, int channel) {
  if (gOn) wifiApStop();
  if (channel < 1 || channel > 13) channel = 6;

  appLog("[WiFi] 起 AP ssid=%s ch=%d ...\r\n", ssid, channel);
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);

  /* 关键一步：先限功率再开 AP。8.5dBm 足够十几米，峰值电流减半 */
  bool ok = WiFi.setTxPower(WIFI_POWER_8_5dBm);
  {
    /* 再直接确认一遍底层值（部分核心版本 setTxPower 返回 true 但没生效） */
    int8_t cur = -1;
    esp_err_t e = esp_wifi_get_max_tx_power(&cur);
    appLog("[WiFi] setTxPower=%d 读回=%d(err=%d) 期望 34\r\n", ok ? 1 : 0, (int)cur, (int)e);
  }

  /* WPA2 要求口令 8~63 字符：短于 8 会被 esp_wifi 直接拒掉，
   * 这正是一开始"softAP 失败"的原因（那时生成的是 6 位数字）。 */
  size_t plen = pass ? strlen(pass) : 0;
  if (plen > 0 && plen < 8) {
    appLog("[WiFi] 口令只有 %u 位，WPA2 至少要 8 位，改开开放网络\r\n", (unsigned)plen);
    pass = nullptr;
    plen = 0;
  }

  bool up = false;
  for (int attempt = 0; attempt < 3 && !up; attempt++) {
    if (attempt == 1) {                     /* 换信道再试 */
      channel = (channel == 6) ? 1 : 6;
      appLog("[WiFi] 重试 ch=%d\r\n", channel);
    } else if (attempt == 2) {              /* 最后退回开放网络 */
      appLog("[WiFi] 再失败就退回开放网络\r\n");
      pass = nullptr;
      plen = 0;
      channel = 6;
    }
    WiFi.mode(WIFI_OFF);
    delay(30);
    WiFi.mode(WIFI_AP);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    up = (plen >= 8) ? WiFi.softAP(ssid, pass, channel, 0, 4, false,
                                   WIFI_AUTH_WPA2_PSK, WIFI_CIPHER_TYPE_CCMP)
                     : WiFi.softAP(ssid, nullptr, channel, 0, 4, false,
                                   WIFI_AUTH_OPEN, WIFI_CIPHER_TYPE_NONE);
    appLog("[WiFi] softAP 第 %d 次 = %d（%s, ch%d）\r\n",
           attempt + 1, up ? 1 : 0, plen >= 8 ? "WPA2" : "开放", channel);
  }
  if (!up) {
    appLog("[WiFi] softAP 三次都失败，射频可能真的起不来\r\n");
    WiFi.mode(WIFI_OFF);
    return false;
  }

  gOn = true;
  gClients = 0;
  gNextPoll = millis() + 1000;
  snprintf(gIp, sizeof(gIp), "%s", WiFi.softAPIP().toString().c_str());
  appLog("[WiFi] AP 已起: %s  IP=%s  MAC=%s\r\n",
         ssid, WiFi.softAPIP().toString().c_str(),
         WiFi.softAPmacAddress().c_str());
  return true;
}

void wifiApStop() {
  if (!gOn) return;
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  gOn = false;
  gClients = -1;
  snprintf(gIp, sizeof(gIp), "-");
  appLog("[WiFi] AP 已关闭\r\n");
}

void wifiApPoll() {
  if (!gOn) return;
  uint32_t now = millis();
  if ((int32_t)(now - gNextPoll) < 0) return;
  gNextPoll = now + 1000;

  int n = (int)WiFi.softAPgetStationNum();
  if (n != gClients) {
    gClients = n;
    appLog("[WiFi] 客户端数 %d\r\n", n);
  }
}

int wifiScan(char *out, size_t n) {
  if (gOn) wifiApStop();
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);

  int found = WiFi.scanNetworks(false, true);
  size_t o = 0;
  if (found <= 0) {
    snprintf(out, n, "没扫到热点 (ret=%d)\r\n", found);
    WiFi.scanDelete();
    WiFi.mode(WIFI_OFF);
    return 0;
  }
  for (int i = 0; i < found && o + 56 < n; i++) {
    o += snprintf(out + o, n - o, "  %-18.18s %4d dBm ch%2d %s\r\n",
                  WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i), (int)WiFi.channel(i),
                  WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "开放" : "加密");
  }
  WiFi.scanDelete();
  WiFi.mode(WIFI_OFF);
  return found;
}
