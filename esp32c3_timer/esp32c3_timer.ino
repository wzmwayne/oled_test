/*
 * ============================================================
 *  桌面时钟 / 课表终端
 *  ESP32-C3 SuperMini + SSD1306 128x64 + DS3231 + 4键
 * ------------------------------------------------------------
 *  按键   K1 = * (GPIO5)   K2 = 0 (GPIO10)
 *         K3 = 1 (GPIO20)  K4 = # (GPIO4)
 *
 *  屏幕 4 个虚拟行   ROW0=0  ROW1=16  ROW2=32  ROW3=48
 *
 *  按键总规则
 *      长按 *  : 任何页面回主页；主页长按 * 进上次应用（没有则提示）
 *      短按 *  : 由各页面自己定义；主页短按 * = 息屏
 *      息屏    : 长按 0 或 1 唤醒；30 秒无操作自动息屏
 *
 *  分区（见 partitions.csv）: app0 1.56MB @0x10000（给 WiFi 留位）
 *                           font 448KB @0x1A0000 / spiffs 1.87MB @0x210000
 * ============================================================
 */

#include <Wire.h>
#include <LittleFS.h>
#include "miniz.h"          /* ROM 里的 tinfl，用来解 tierB 字库块 */
#include <stdarg.h>
#include <esp_partition.h>
#include "src/font_wqy14.h"
#include "src/btconf.h"
#include "src/timetable.h"
#include "src/reader.h"
#include "src/wifiap.h"
#include "src/webcfg.h"
#include "src/wifista.h"
#include <time.h>
#include <Preferences.h>

#define OLED_SDA 6
#define OLED_SCL 7
#define TTL_TX_PIN 21

#define KEY_N 4
static const uint8_t KEY_PIN[KEY_N] = {5, 10, 20, 4};
enum { KEY_STAR = 0, KEY_0 = 1, KEY_1 = 2, KEY_HASH = 3 };

#define DS3231_ADDR 0x68
#define SCREEN_W 128
#define SCREEN_H 64
#define ROW0 0
#define ROW1 16
#define ROW2 32
#define ROW3 48

/* 时区（小时）。RTC 硬件里存的是本地时间，对外的 Unix 接口一律 UTC：
 * 写 RTC 时 +gTzHour，读 RTC 时 -gTzHour。这样显示端直接读 RTC 就是
 * 本地时刻，而 BLE 的 settime/gettime 仍保持标准 UTC 语义。 */
static int gTzHour = 8;
#define I2C_CHUNK 64

#define LONG_MS       700
#define REPEAT_MS     120
#define DEBOUNCE_MS   25
#define SCREEN_OFF_MS 30000UL

/* C3 SuperMini 板载 LED 在 GPIO8，低电平点亮。
 * 启动后闪 3 秒作为开机指示，然后熄灭。 */

/* 屏幕亮度：只有 5 档，直接写 SSD1306 的对比度寄存器 0x81。
 * 这块屏对低端不敏感，0x08 和 0x20 几乎看不出差别，所以档位拉开写死，
 * 不做 gamma、不做百分比换算，0 键降一档、1 键升一档，立即存 NVS。 */
/* 5 级亮度：L1 最暗、L5 最亮 */
static const uint8_t BR_REG[5] = { 0x08, 0x30, 0x60, 0x90, 0xCF };
#define BR_N 5
#define OLED_CONTRAST 0x7F   /* 仅 oledInit 的初始值，运行时由 BR_REG 覆盖 */
static int      gBrIdx        = 2;    /* 0..4，对应 BR_REG[]，默认 L3=0x60 */

#define LED_PIN   8
#define LED_ON    LOW
#define LED_OFF   HIGH

static uint8_t  gBuf[SCREEN_W * SCREEN_H / 8];
static uint8_t  gOledAddr = 0x3C;
static bool     gOledOk = false;
static bool     gRtcOk  = false;
static bool     gFsOk   = false;
static uint32_t gI2cErr = 0;
static uint32_t gClock  = 400000;
static uint32_t gLoopMaxMs = 0;
static bool     gVerbose = false;
static uint16_t gAnimTick = 0;      /* 加载动画帧计数 */

static bool     gScreenOff = false;
static uint32_t gLastActivity = 0;
static uint32_t gWakeLocks = 0;      /* 唤醒锁位掩码，非 0 = 有后台任务要保持活跃 */
static uint32_t gLedStopAt = 0, gLedToggleAt = 0;
static bool     gLedPhase = false;
static bool     gTimerExpired = false;

struct RtcTime {
  uint16_t year;
  uint8_t  month, day, hour, minute, second;
};

/* 唤醒事件来源。必须在第一个函数之前定义：
 * Arduino 会把所有函数原型插到文件开头，类型晚定义会让原型里的类型未声明。 */
enum WakeSource { WAKE_KEY = 0, WAKE_TIMER_DONE, WAKE_RTC_ALARM, WAKE_SQW, WAKE_EXT };
static const char *WAKE_NAME[] = {"按键", "倒计时到点", "RTC闹钟", "SQW引脚", "外部"};

/* ==================== 日志 ====================
 * 原来「缓冲不够就整行丢掉」：扫描 20 个 AP 只打出 5 行，诊断信息也会被吞。
 * 改成先等最多 50ms 让缓冲排空，仍然没有位置才放弃这一路。 */
static void toast(const char *m, uint32_t ms);

/* 运行时可调的日志级别：0=关 1=ERROR 2=WARN 3=INFO 4=DEBUG 5=VERBOSE */
static int gLogLevel = 2;

static esp_log_level_t logLevelEnum() {
  switch (gLogLevel) {
    case 0:  return ESP_LOG_NONE;
    case 1:  return ESP_LOG_ERROR;
    case 2:  return ESP_LOG_WARN;
    case 3:  return ESP_LOG_INFO;
    case 4:  return ESP_LOG_DEBUG;
    default: return ESP_LOG_VERBOSE;
  }
}

static void logSetLevel(int lv) {
  if (lv < 0) lv = 0;
  if (lv > 5) lv = 5;
  gLogLevel = lv;
  esp_log_level_set("*", logLevelEnum());
}

static void logWrite(const char *buf, size_t len) {
  /* USB CDC 的一个坑：插着数据线但没打开串口软件时，USB 是枚举成功的
   * （(bool)Serial 为真），可主机不取数据，发送环形缓冲永远是满的。
   * 原来每行硬等 50ms，setup 几十行下来就是几秒的「假卡死」；
   * 一开串口主机开始取数据，立刻恢复正常。
   *
   * 现在：能塞多少塞多少，最多等 3ms；连续几次都塞不下就当没人看，
   * 静音 3 秒（期间只做非阻塞写），3 秒后再试探一次。
   * 纯供电线根本枚举不到 USB，(bool)Serial 为假，完全不进这段。 */
  static uint32_t muteUntil = 0;
  static uint8_t  stuckHits = 0;

  if (Serial) {
    if ((int32_t)(millis() - muteUntil) < 0) {
      int room = Serial.availableForWrite();
      if (room > 0)
        Serial.write((const uint8_t *)buf, len <= (size_t)room ? len : (size_t)room);
    } else {
      uint32_t t0 = millis();
      while (Serial.availableForWrite() < (int)len && millis() - t0 < 3) delay(1);
      int room = Serial.availableForWrite();
      if (room >= (int)len) {
        Serial.write((const uint8_t *)buf, len);
        stuckHits = 0;
      } else {
        if (room > 0) Serial.write((const uint8_t *)buf, (size_t)room);
        if (++stuckHits >= 6) {          /* 攒够 6 次，判定没人读 */
          muteUntil = millis() + 3000;
          stuckHits = 0;
        }
      }
    }
  }
  {
    uint32_t t0 = millis();
    while (Serial0.availableForWrite() < (int)len && millis() - t0 < 50) delay(1);
    if (Serial0.availableForWrite() >= (int)len)
      Serial0.write((const uint8_t *)buf, len);
  }
}

static void logf(const char *fmt, ...) {
  char buf[288];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  size_t len = ((size_t)n < sizeof(buf)) ? (size_t)n : sizeof(buf) - 1;
  logWrite(buf, len);
}

/* ==================== 供 btconf.cpp 调用 ==================== */
void appLog(const char *fmt, ...) {
  char buf[288];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  size_t len = ((size_t)n < sizeof(buf)) ? (size_t)n : sizeof(buf) - 1;
  logWrite(buf, len);
}
void appToast(const char *msg, uint32_t ms) { toast(msg, ms); }

/* ==================== I2C / OLED ==================== */
/* OLED 掉线检测/自愈：模块会偶发掉线，重新上线后不会自己回到正确状态
 * （显存、对比度、寻址模式都是旧的），必须整段重发初始化序列。
 *   · 被动：任何一次 OLED 的 I2C 写失败就累计，连续 3 次判掉线；
 *   · 主动：每次按键（短按/长按/repeat）顺手 ping 一次；
 *   · 自愈：掉线后按 0.5s→1s→2s→4s→5s 退避重试，成功就整段 re-init。 */
static void oledIoResult(bool ok);
static bool i2cPing(uint8_t addr);

static bool i2cWrite(uint8_t addr, uint8_t ctrl, const uint8_t *d, size_t n) {
  bool ok = true;
  for (size_t off = 0; off < n; off += I2C_CHUNK) {
    size_t m = (n - off < I2C_CHUNK) ? (n - off) : I2C_CHUNK;
    Wire.beginTransmission(addr);
    Wire.write(ctrl);
    Wire.write(d + off, m);
    if (Wire.endTransmission() != 0) { ok = false; gI2cErr++; }
  }
  if (addr == gOledAddr) oledIoResult(ok);   /* 只有屏幕的失败才触发自愈 */
  return ok;
}

/* 只做一次地址探测，不发数据 */
static bool i2cPing(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}
static void oledCmd(uint8_t c) { i2cWrite(gOledAddr, 0x00, &c, 1); }

/* 一条 I2C 事务里连续发若干命令字节（SSD1306 的 Co=0 命令可以这样串）。
 * 以前每个命令字节各走一次 beginTransmission/endTransmission，
 * 光设置页/列窗口就要 6 次事务，开销比数据本身还大。 */
static void oledCmdSeq(const uint8_t *c, size_t n) { i2cWrite(gOledAddr, 0x00, c, n); }
static bool gRowBusy = false;    /* 本帧有行在滚（含起滚前的停顿），clearBuf 每帧清零 */
static bool gUiDirty = false;    /* 有按键改过界面状态：下一轮立刻重画，不等 120ms */
static void clearBuf() { memset(gBuf, 0, sizeof(gBuf)); gRowBusy = false; }

static void setPixel(int x, int y, bool on) {
  if (x < 0 || x >= SCREEN_W || y < 0 || y >= SCREEN_H) return;
  uint16_t i = (uint16_t)y / 8 * SCREEN_W + x;
  uint8_t  b = 1 << (y & 7);
  if (on) gBuf[i] |= b; else gBuf[i] &= (uint8_t)~b;
}
static void hline(int x0, int x1, int y) { for (int x = x0; x <= x1; x++) setPixel(x, y, true); }
static void fillRect(int x0, int y0, int x1, int y1) { for (int y = y0; y <= y1; y++) hline(x0, x1, y); }
static void vline(int y0, int y1, int x) { for (int y = y0; y <= y1; y++) setPixel(x, y, true); }
static void drawRect(int x0, int y0, int x1, int y1) {
  hline(x0, x1, y0); hline(x0, x1, y1);
  vline(y0, y1, x0); vline(y0, y1, x1);
}

static bool flush() {                       /* 全屏，用于初始化/清屏 */
  static const uint8_t win[6] = { 0x21, 0x00, 0x7F, 0x22, 0x00, 0x07 };
  bool ok = i2cWrite(gOledAddr, 0x00, win, sizeof(win));
  if (!i2cWrite(gOledAddr, 0x40, gBuf, sizeof(gBuf))) ok = false;
  return ok;
}

/* 局部刷新：只发送和上一帧不同的页段。
 * 全屏一帧 1024 字节，400kHz 下约 24ms，最多 40fps；
 * 精确时钟只有毫秒几位在变，用 diff 后通常只剩 100 字节左右，约 2ms。 */
static uint8_t gPrevBuf[SCREEN_W * SCREEN_H / 8];
static bool    gPrevValid = false;

static bool flushDiff() {
  if (!gPrevValid) {
    bool ok = flush();
    memcpy(gPrevBuf, gBuf, sizeof(gBuf));
    gPrevValid = true;
    return ok;
  }
  int pMin = 8, pMax = -1, xMin = SCREEN_W, xMax = -1;
  for (int p = 0; p < 8; p++) {
    const uint8_t *a = &gBuf[p * SCREEN_W];
    const uint8_t *b = &gPrevBuf[p * SCREEN_W];
    for (int x = 0; x < SCREEN_W; x++) {
      if (a[x] != b[x]) {
        if (p < pMin) pMin = p;
        if (p > pMax) pMax = p;
        if (x < xMin) xMin = x;
        if (x > xMax) xMax = x;
      }
    }
  }
  if (pMax < 0) return true;               /* 画面没变，什么都不发 */
  int len = xMax - xMin + 1;
  bool all = true;

  if (len == SCREEN_W) {
    /* 整行宽：把页范围一次设成 pMin..pMax，横向寻址模式会自己从本页末尾
     * 跳到下一页开头，而 gBuf 正好是页优先连续排列 —— 一条命令 + 一次数据流发完。 */
    uint8_t win[6] = { 0x22, (uint8_t)pMin, (uint8_t)pMax,
                       0x21, 0x00, (uint8_t)(SCREEN_W - 1) };
    if (!i2cWrite(gOledAddr, 0x00, win, sizeof(win))) all = false;
    if (!i2cWrite(gOledAddr, 0x40, &gBuf[pMin * SCREEN_W],
                  (size_t)SCREEN_W * (pMax - pMin + 1))) all = false;
  } else {
    /* 只改了一窄条：每页单独定位（页/列窗口在一条事务里发完），
     * 免得把整页 128 字节都重发一遍。 */
    for (int p = pMin; p <= pMax; p++) {
      uint8_t w[6] = { 0x22, (uint8_t)p, (uint8_t)p,
                       0x21, (uint8_t)xMin, (uint8_t)xMax };
      if (!i2cWrite(gOledAddr, 0x00, w, sizeof(w))) all = false;
      if (!i2cWrite(gOledAddr, 0x40, &gBuf[p * SCREEN_W + xMin], len)) all = false;
    }
  }
  memcpy(gPrevBuf, gBuf, sizeof(gBuf));
  return all;
}

/* ---- 掉线检测 / 自愈 ---- */
static bool oledInit();          /* 初始化序列（定义在下面） */
static void contrastApply();     /* 亮度（定义在下面） */
static uint8_t brReg();          /* 当前亮度寄存器值 */

/* 轻量"显示开"序列：电荷泵 + 显示开 + 对比度。
 * 模块掉线又插回来时 I2C 是能 ACK 的，但芯片处在复位后的默认状态
 * （显示关、电荷泵关），只靠 ping 检不出来 —— 所以每次唤醒都重发一遍。 */
static void oledDisplayOn() {
  uint8_t seq[6] = { 0x8D, 0x14, 0xAF, 0x81, 0, 0xA4 };
  seq[4] = brReg();
  i2cWrite(gOledAddr, 0x00, seq, sizeof(seq));
}

static uint8_t  gOledFailStreak = 0;      /* 连续失败次数 */
static uint32_t gOledRetryAt    = 0;      /* 下次尝试重连的时刻 */
static uint16_t gOledBackoffMs  = 500;    /* 退避：500→1000→2000→4000→5000 */
static uint8_t  gOledTries      = 0;      /* 本轮已重连尝试次数（3 次后动总线） */

static void oledIoResult(bool ok) {
  if (ok) { gOledFailStreak = 0; return; }
  if (gOledFailStreak < 200) gOledFailStreak++;
  if (gOledFailStreak < 3 || !gOledOk) return;   /* 偶发一次不算掉线 */
  gOledOk = false;
  gOledTries = 0;
  gOledRetryAt = millis() + gOledBackoffMs;
  logf("[oled] lost\n");
  toast("e:oled_lost", 1500);
}

/* 注意：这里**不再**用 Wire.end()/begin() 做"总线解卡"。
 * core 3.x 的 Wire 内部用 portMAX_DELAY 拿总线锁，热插拔瞬间很容易把锁卡住，
 * 一旦卡住整个 loop 就停摆（表现为串口没输出、屏黑、只能 RST）。 */

/* 试一次：当前地址 -> 另一个地址；成功才返回 true */
static bool oledTryInit(uint8_t *triedAddr, bool *pinged) {
  *pinged = false;
  if (i2cPing(gOledAddr)) {
    *pinged = true;
    if (oledInit()) return true;
  }
  uint8_t alt = (gOledAddr == 0x3C) ? 0x3D : 0x3C;
  if (i2cPing(alt)) {
    gOledAddr = alt;
    *pinged = true;
    *triedAddr = alt;
    if (oledInit()) return true;
  }
  return false;
}

/* 从掉线里恢复。分级：前两次只重发初始化（模块刚上电，配置丢了）；
 * 连续失败 3 次才动总线，避免每次按键都把 Wire 拆了重建。 */
static bool oledRecover() {
  uint8_t addr = gOledAddr;
  bool pinged = false;
  bool ok = oledTryInit(&addr, &pinged);
  logf("[oled] rec try%u ping%d init%d\n",
       (unsigned)gOledTries, pinged ? 1 : 0, ok ? 1 : 0);
  if (!ok) return false;

  contrastApply();          /* init 里用的是 OLED_CONTRAST，恢复成用户档位 */
  gPrevValid = false;       /* 显存是旧内容，下一帧整屏重画 */
  gOledFailStreak = 0;
  gOledBackoffMs = 500;
  gOledTries = 0;
  return true;
}

/* 主循环调用：掉线时按退避重连 */
static void oledService(uint32_t now) {
  if (gOledOk) return;
  if ((int32_t)(now - gOledRetryAt) < 0) return;

  if (gOledTries == 0) delay(30);   /* 刚掉线：给模块电源一点恢复时间 */
  if (gOledTries < 200) gOledTries++;

  if (oledRecover()) {
    gOledOk = true;
    logf("[oled] back 0x%02X\n", gOledAddr);
    toast("ok:oled_back", 1200);
  } else {
    /* 退避到 30 秒封顶：模块没插好时别一直打总线，
     * 一是省 CPU，二是总线被拉低时每次事务都要等超时。 */
    gOledRetryAt = now + gOledBackoffMs;
    if (gOledBackoffMs < 30000) gOledBackoffMs = (uint16_t)(gOledBackoffMs * 2);
  }
}

/* 运行中定期补一次"显示开"：模块 ACK 正常但面板被静默复位时，
 * 最多一分钟就能自动恢复显示，不用等掉线判定的那套逻辑。 */
#define OLED_KEEPALIVE_MS 60000u
static uint32_t gOledKeepAlive = 0;

static void oledKeepAliveStep(uint32_t now) {
  if (!gOledOk || gScreenOff) return;
  if ((int32_t)(now - gOledKeepAlive) < 0) return;
  gOledKeepAlive = now + OLED_KEEPALIVE_MS;
  oledDisplayOn();
}

/* 按键时主动探一次：模块刚掉线时写操作可能还没发生，ping 更早发现 */
static uint32_t gOledLastPing = 0;

static void oledCheckNow() {
  if (!gOledOk) return;      /* 已经掉线：交给 oledService 按退避重连，别额外打总线 */
  uint32_t now = millis();
  if ((uint32_t)(now - gOledLastPing) < 120) return;   /* 连发按键不用每次都探 */
  gOledLastPing = now;

  if (i2cPing(gOledAddr)) { gOledFailStreak = 0; return; }
  if (gOledOk) {
    gOledOk = false;
    gOledTries = 0;
    logf("[oled] ping fail\n");
    toast("e:oled_lost", 1500);
  }
  /* 允许重连提前到下一次循环，但不要打乱 3 次才动总线的节奏 */
  if (gOledTries == 0) gOledRetryAt = now;
}

static bool oledInit() {
  static const uint8_t seq[] = {
    0xAE, 0xD5, 0x80, 0xA8, 0x3F, 0xD3, 0x00, 0x40,
    0x8D, 0x14, 0x20, 0x00, 0xA1, 0xC8, 0xDA, 0x12,
    0x81, OLED_CONTRAST, 0xD9, 0xF1, 0xDB, 0x40, 0xA4, 0xA6, 0x2E, 0xAF
  };
  if (!i2cWrite(gOledAddr, 0x00, seq, sizeof(seq))) return false;
  clearBuf();
  if (!flush()) return false;    /* 显存也写不进去就等于没初始化成功 */
  gPrevValid = false;
  return true;
}

/* ==================== 字库渲染 ====================
 * 字库烧在独立的 font 分区，启动时 mmap。容器是 FNT2 分层压缩：
 *   tierA: 常用字（默认 3000，按公共字频表选）原样 32B/字，二分直接取；
 *   tierB: 其余 1.8 万字按码位分块（256 字/块）独立 deflate，
 *          查的时候解压那一块到 RAM 再线性扫，块内 8KB。
 * 这样既有全 CJK 覆盖，又比原样存省下 230KB 给书库。
 */
static const wqy14_hdr_t   *gFontHdr  = nullptr;
static const wqy14_glyph_t *gTierA    = nullptr;
static const wqy14_blk_t   *gBlkIdx   = nullptr;
static const uint8_t       *gBlkData  = nullptr;
static bool                 gFontOk   = false;
static bool                 gFontLegacy = false;   /* 旧版容器（块表存 count），兼容读 */
static esp_partition_mmap_handle_t gFontMap = 0;

/* 块解码缓冲：按字形结构体对齐，tinfl 直接往里写 */
static wqy14_glyph_t gBlkGlyphs[WQY14_BLOCK_GLYPHS];
static int           gBlkCur = -1;
static int           gBlkCnt = 0;      /* 当前块里实际有幾個字 */
static tinfl_decompressor *gFontTinf = nullptr;

/* 诊断计数：info 里打印，查"某些字不显示"时先看这几个数 */
static uint32_t gFontBlkLoads = 0;     /* tierB 解压次数 */
static uint32_t gFontBlkFail  = 0;     /* 解压/长度校验失败次数 */
static uint32_t gFontMiss     = 0;     /* 两层都没找到（真的缺字） */

/* 解压第 b 块到 gBlkGlyphs（失败返回 false） */
static bool fontLoadBlock(int b) {
  if (b == gBlkCur) return true;
  if (!gFontHdr || b < 0 || b >= gFontHdr->block_count) return false;
  if (!gFontTinf) {
    gFontTinf = (tinfl_decompressor *)malloc(sizeof(tinfl_decompressor));
    if (!gFontTinf) { logf("[font] no mem\n"); return false; }
  }
  const wqy14_blk_t *e = &gBlkIdx[b];
  uint32_t off = e->rel_off;
  uint32_t end = (b + 1 < gFontHdr->block_count) ? gBlkIdx[b + 1].rel_off
                                                 : gFontHdr->data_len;
  if (end <= off || end > gFontHdr->data_len) return false;

  tinfl_init(gFontTinf);
  size_t inLen = end - off;
  size_t outLen = sizeof(gBlkGlyphs);
  tinfl_status st = tinfl_decompress(gFontTinf, gBlkData + off, &inLen,
                                     (uint8_t *)gBlkGlyphs, (uint8_t *)gBlkGlyphs,
                                     &outLen, TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  uint32_t cnt = (uint32_t)(outLen / WQY14_GLYPH_BYTES);
  if (st != TINFL_STATUS_DONE || cnt == 0 || cnt > WQY14_BLOCK_GLYPHS) {
    gBlkCur = -1;
    if (gFontBlkFail < 3)      /* 只报前几次，别刷屏 */
      logf("[font] blk%d fail st%d %u\n", b, (int)st, (unsigned)outLen);
    gFontBlkFail++;
    return false;
  }
  gBlkCnt = (int)cnt;
  gBlkCur = b;
  gFontBlkLoads++;
  return true;
}

static bool fontMount() {
  const esp_partition_t *p = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "font");
  if (!p) {
    logf("[font] no partition\n");
    return false;
  }
  const void *ptr = nullptr;
  esp_err_t err = esp_partition_mmap(p, 0, p->size,
                                     ESP_PARTITION_MMAP_DATA, &ptr, &gFontMap);
  if (err != ESP_OK || ptr == nullptr) {
    logf("[font] mmap %d\n", (int)err);
    return false;
  }

  const wqy14_hdr_t *h = (const wqy14_hdr_t *)ptr;
  const uint8_t *base = (const uint8_t *)ptr;
  /* 头校验 + 各段越界检查：分区被擦成全 0xFF 或整包写错偏移时，
   * 绝不能让 0xFFFF 的字宽进渲染（以前就是那样画出满屏白块）。 */
  bool ok = (p->size > sizeof(wqy14_hdr_t))
            && !memcmp(h->magic, "FNT2", 4)
            && (h->ver == 3 || h->ver == 2)
            && h->tier_a_count == WQY14_TIER_A
            && h->total_count == WQY14_COUNT
            && h->block_glyphs == WQY14_BLOCK_GLYPHS
            && (uint32_t)h->tier_a_off + (uint32_t)h->tier_a_count * WQY14_GLYPH_BYTES <= p->size
            && (uint32_t)h->block_idx_off + (uint32_t)h->block_count * sizeof(wqy14_blk_t) <= p->size
            && (uint32_t)h->data_off + h->data_len <= p->size;

  if (!ok) {
    logf("[font] bad magic=%c%c%c%c ver%u tA%u/%u tot%u/%u\n",
         h->magic[0], h->magic[1], h->magic[2], h->magic[3], h->ver,
         h->tier_a_count, WQY14_TIER_A, h->total_count, WQY14_COUNT);
    gFontOk = false;
    return false;
  }

  gFontLegacy = (h->ver == 2);
  if (gFontLegacy)
    logf("[font] legacy ver2\n");

  gFontHdr  = h;
  gTierA    = (const wqy14_glyph_t *)(base + h->tier_a_off);
  gBlkIdx   = (const wqy14_blk_t *)(base + h->block_idx_off);
  gBlkData  = base + h->data_off;
  gBlkCur   = -1;
  gFontOk   = true;

  logf("[font] %uKB tA%u tB%u %u块\n",
       (unsigned)(p->size / 1024), (unsigned)p->address,
       h->tier_a_count, h->tier_b_count, h->total_count,
       h->block_count, (unsigned)(h->data_len / 1024));
  return true;
}

static const wqy14_glyph_t *findGlyph(uint32_t cp) {
  if (!gFontOk || cp > 0xFFFF) return nullptr;

  /* tierA：常用字原样存，直接二分 */
  int lo = 0, hi = (int)gFontHdr->tier_a_count - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    uint16_t r = gTierA[mid].rune;
    if (r == cp) return &gTierA[mid];
    if (r < cp) lo = mid + 1; else hi = mid - 1;
  }

  /* tierB：按 [first_rune, last_rune] 二分定位块，解压后线性扫。
   * 注意不能用 first + count 当上界——块内码位是稀疏的（标点/符号区跳得厉害），
   * 之前就是这么写的，导致 2781 个字形（含大量符号）永远查不到。 */
  lo = 0; hi = (int)gFontHdr->block_count - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    const wqy14_blk_t *e = &gBlkIdx[mid];
    /* ver3: 字段是 last_rune；ver2: 同一位置存的是 count，只能按 first+count 估上界 */
    uint32_t upper = gFontLegacy ? (uint32_t)e->first_rune + e->last_rune : e->last_rune;
    if (cp < e->first_rune) { hi = mid - 1; continue; }
    if (cp > upper)         { lo = mid + 1; continue; }
    if (!fontLoadBlock(mid)) return nullptr;
    for (int k = 0; k < gBlkCnt; k++)
      if (gBlkGlyphs[k].rune == cp) return &gBlkGlyphs[k];
    return nullptr;
  }
  gFontMiss++;
  return nullptr;
}

/* 供 reader.cpp 排版用：拿不到字形就按 8px 算 */
int appCpWidth(uint32_t cp) {
  const wqy14_glyph_t *g = findGlyph(cp);
  return g ? g->w : 8;
}

static uint32_t utf8Next(const char *&s) {
  uint8_t c = (uint8_t)*s++;
  if (c < 0x80) return c;
  uint32_t cp; int n;
  if ((c & 0xE0) == 0xC0)      { cp = c & 0x1F; n = 1; }
  else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 2; }
  else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 3; }
  else return '?';
  while (n-- > 0) {
    if ((*s & 0xC0) != 0x80) return '?';
    cp = (cp << 6) | ((uint8_t)*s++ & 0x3F);
  }
  return cp;
}

static int drawTextMode(int x, int y, const char *s, uint8_t scale, bool mode) {
  int cx = x;
  const char *p = s;
  while (*p) {
    uint32_t cp = utf8Next(p);
    const wqy14_glyph_t *g = findGlyph(cp);
    if (!g) { cx += 8 * scale; continue; }
    for (int row = 0; row < WQY14_HEIGHT; row++) {
      uint16_t bits = g->rows[row];
      if (!bits) continue;
      for (int col = 0; col < g->w && col < 16; col++) {
        if (!(bits & (1u << col))) continue;
        if (scale == 1) setPixel(cx + col, y + row, mode);
        else for (int dy = 0; dy < scale; dy++)
               for (int dx = 0; dx < scale; dx++)
                 setPixel(cx + col * scale + dx, y + row * scale + dy, mode);
      }
    }
    cx += g->w * scale;
  }
  return cx;
}

static int textWidthScaled(const char *s, uint8_t scale) {
  int w = 0; const char *p = s;
  while (*p) { const wqy14_glyph_t *g = findGlyph(utf8Next(p)); w += (g ? g->w : 8) * scale; }
  return w;
}

static void drawText(int x, int y, const char *s) { drawTextMode(x, y, s, 1, true); }
static void drawCenter(int y, const char *s) { drawText((SCREEN_W - textWidthScaled(s,1))/2, y, s); }

/* 标题栏：复刻 Pi 面板 drawTitleBar（padX=2, titleY=0, titleH=14） */
static void drawTitleBar(const char *title) {
  drawText(2, 0, title);
  hline(0, SCREEN_W - 1, 14);
}

/* 标题栏右侧再挂一小段文字（目录页显示整本书的进度） */
static void drawTitleBarRight(const char *title, const char *right) {
  drawText(2, 0, title);
  int rw = textWidthScaled(right, 1);
  int lw = textWidthScaled(title, 1);
  if (rw > 0 && 2 + lw + 6 <= SCREEN_W - rw - 2)      /* 挤不下就不画，别叠在一起 */
    drawText(SCREEN_W - rw - 2, 0, right);
  hline(0, SCREEN_W - 1, 14);
}

/* 加载占位：复刻 Pi 面板 uikit.go 的 drawLoading
 *   标题栏 + 说明文字(y=22) + 轨道(y=44..49) + 26px 光条每帧右移 5px
 *   Pi 上 120fps 约 0.26s 一圈；这里 30ms 一帧约 0.5s 一圈，观感接近。 */
static void drawLoading(const char *title, const char *msg, uint16_t tick) {
  clearBuf();
  if (title && *title) drawTitleBar(title);
  drawText(2, 22, msg);

  const int trackY = 44, trackH = 6;
  drawRect(0, trackY, SCREEN_W - 1, trackY + trackH - 1);

  const int barW = 26;
  int span = SCREEN_W + barW;
  int x  = (tick * 5) % span;
  int bx = x - barW;
  for (int i = 0; i < barW; i++) {
    int px = bx + i;
    if (px < 1 || px > SCREEN_W - 2) continue;
    fillRect(px, trackY + 1, px, trackY + trackH - 2);
  }
}
/* ---------- 屏幕亮度（对比度 0x81） ---------- */
static uint8_t brReg() { return BR_REG[gBrIdx]; }

static void contrastApply() {
  uint8_t seq[2] = { 0x81, brReg() };      /* 0x81 后面必须紧跟亮度值 */
  oledCmdSeq(seq, sizeof(seq));
}

static void contrastSave() {
  Preferences p;
  p.begin("cfg", false);
  p.putInt("br6", gBrIdx);   /* 换键名：旧的 br5 是 5 级表的下标，语义不同 */
  p.end();
}

static void contrastLoad() {
  Preferences p;
  p.begin("cfg", true);
  int v = p.getInt("br6", -1);
  p.end();
  if (v >= 0 && v < BR_N) gBrIdx = v;
}

/* 0 键减、1 键加；到端点就停，改完立刻落盘 */
static void contrastStep(int dir) {
  int idx = gBrIdx + dir;
  if (idx < 0) idx = 0;
  if (idx >= BR_N) idx = BR_N - 1;
  if (idx == gBrIdx) return;
  gBrIdx = idx;
  contrastApply();
  contrastSave();
  char b[16];
  snprintf(b, sizeof(b), "L%d %02X", gBrIdx + 1, brReg());
  toast(b, 800);
}

static void drawCenterScaled(int y, const char *s, uint8_t sc) {
  int x = (SCREEN_W - textWidthScaled(s, sc)) / 2;
  drawTextMode(x < 0 ? 0 : x, y, s, sc, true);
}

/* ==================== DS3231 ==================== */
static inline uint8_t bcd2dec(uint8_t b) { return (b >> 4) * 10 + (b & 0x0F); }
static inline uint8_t dec2bcd(uint8_t d) { return ((d / 10) << 4) | (d % 10); }

static int weekdayFromDate(int y, int m, int d) {
  static const int t[] = {0,3,2,5,0,3,5,1,4,6,2,4};
  if (m < 3) y -= 1;
  return (y + y/4 - y/100 + y/400 + t[m-1] + d) % 7;
}
static const char *WEEK_CN[7] = {"日","一","二","三","四","五","六"};

/* weekdayFromDate 返回 0=周日，而课表/APP 的 day 是 1=周一…7=周日。
   这里统一换算，别在各处再拍 +1。 */
static int weekdayIso(int y, int m, int d) {
  int w = weekdayFromDate(y, m, d);
  return w == 0 ? 7 : w;
}

static bool dsReadRaw(uint8_t reg, uint8_t *out, uint8_t len) {
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)DS3231_ADDR, len) != len) return false;
  for (uint8_t i = 0; i < len; i++) out[i] = Wire.read();
  return true;
}
static bool dsWriteRaw(uint8_t reg, const uint8_t *in, uint8_t len) {
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write(reg);
  for (uint8_t i = 0; i < len; i++) Wire.write(in[i]);
  return Wire.endTransmission() == 0;
}
static bool dsReadTime(RtcTime &t) {
  uint8_t b[7];
  if (!dsReadRaw(0x00, b, 7)) return false;
  t.second = bcd2dec(b[0] & 0x7F);
  t.minute = bcd2dec(b[1] & 0x7F);
  t.hour   = bcd2dec(b[2] & 0x3F);
  t.day    = bcd2dec(b[4] & 0x3F);
  t.month  = bcd2dec(b[5] & 0x1F);
  t.year   = 2000 + bcd2dec(b[6]);
  return true;
}
/* Unix 时间戳（客户端已按本地时区加好偏移）<-> DS3231 本地时间 */
static bool dsWriteTimeRaw(const RtcTime &t);
static bool dsReadTime(RtcTime &t);
static bool dsReadTimeFwd(RtcTime &t);
static void rtcAnchorNow();   /* 立刻读一次 RTC 并锚定内部时钟 */

/* 内部时钟的状态（定义在下面 RTC 段，这里先声明：appRtcReadUnix 要用） */
static RtcTime  gNow;
static bool     gNowOk;
static uint32_t gNowMs;

bool appRtcWriteUnix(uint32_t ts) {
  /* 入参是 UTC 秒；RTC 存本地时间，所以先加上时区偏移 */
  time_t tt = (time_t)((int32_t)ts + (int32_t)gTzHour * 3600);
  struct tm tmv;
  gmtime_r(&tt, &tmv);
  RtcTime rt;
  rt.year   = (uint16_t)(tmv.tm_year + 1900);
  rt.month  = (uint8_t)(tmv.tm_mon + 1);
  rt.day    = (uint8_t)tmv.tm_mday;
  rt.hour   = (uint8_t)tmv.tm_hour;
  rt.minute = (uint8_t)tmv.tm_min;
  rt.second = (uint8_t)tmv.tm_sec;
  bool ok = dsWriteTimeRaw(rt);
  if (ok) rtcAnchorNow();     /* 写完立刻读回，屏幕不用等下一轮对表 */
  return ok;
}

/* newlib 没暴露 timegm，自己按 Howard Hinnant 算法算距 1970-01-01 的天数 */
static int32_t daysFromEpoch(int y, int m, int d) {
  y -= (m <= 2);
  int era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
  unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  return era * 146097 + (int)doe - 719468;
}

bool appRtcReadUnix(uint32_t *ts) {
  RtcTime t;
  /* 内部时钟一直在走，直接用它，不用为了取时间再打一次 I2C */
  if (gNowOk) t = gNow;
  else if (!dsReadTimeFwd(t)) return false;
  int32_t days = daysFromEpoch(t.year, t.month, t.day);
  /* RTC 里是本地时间，减掉时区偏移还原成 UTC 秒 */
  int64_t local = (int64_t)days * 86400
                + (int64_t)t.hour * 3600
                + (int64_t)t.minute * 60
                + (int64_t)t.second;
  int64_t utc = local - (int64_t)gTzHour * 3600;
  if (utc < 0) utc = 0;
  *ts = (uint32_t)utc;
  return true;
}

static bool dsReadTimeFwd(RtcTime &t) { return dsReadTime(t); }

static bool dsWriteTimeRaw(const RtcTime &t) {
  uint8_t b[7];
  b[0] = dec2bcd(t.second);
  b[1] = dec2bcd(t.minute);
  b[2] = dec2bcd(t.hour);
  b[3] = weekdayIso(t.year, t.month, t.day);
  b[4] = dec2bcd(t.day);
  b[5] = dec2bcd(t.month);
  b[6] = dec2bcd(t.year % 100);
  if (!dsWriteRaw(0x00, b, 7)) return false;
  uint8_t st = 0;
  dsWriteRaw(0x0F, &st, 1);
  return true;
}

/* ==================== 唤醒锁 ====================
 * 计时类任务运行时持锁，表示"现在不能进深度休眠"。
 * 当前固件没有 MCU 休眠，锁有三个用处：
 *   1. 将来接 light sleep 时作为进入条件（只在 !wakeLockHeld() 时睡）
 *   2. info 里可见，便于排查"为什么没睡"
 *   3. 与息屏解耦：锁只管 MCU，不管屏幕；屏幕该黑还是黑
 */
#define WL_STOPWATCH  0x01u
#define WL_TIMER      0x02u

static void wakeLockAcquire(uint32_t bit, const char *why) {
  if (gWakeLocks & bit) return;
  gWakeLocks |= bit;
  logf("[锁] +%s -> 0x%02X\r\n", why, (unsigned)gWakeLocks);
}
static void wakeLockRelease(uint32_t bit, const char *why) {
  if (!(gWakeLocks & bit)) return;
  gWakeLocks &= ~bit;
  logf("[锁] -%s -> 0x%02X\r\n", why, (unsigned)gWakeLocks);
}
static bool wakeLockHeld() { return gWakeLocks != 0; }

/* ==================== 按键事件 ==================== */
struct KeyEvt { bool shortPress; bool longPress; uint16_t repeat; };
static KeyEvt  gEvt[KEY_N];
static bool    gKeyPrev[KEY_N];
static bool    gKeyStable[KEY_N];
static uint32_t gKeyT[KEY_N], gKeyDownAt[KEY_N], gKeyRepeatAt[KEY_N];
static bool    gKeyLongFired[KEY_N];

static void keysInit() {
  for (int i = 0; i < KEY_N; i++) {
    pinMode(KEY_PIN[i], INPUT_PULLUP);
    gKeyPrev[i] = gKeyStable[i] = (digitalRead(KEY_PIN[i]) == LOW);
    gKeyT[i] = millis();
    gKeyLongFired[i] = false;
  }
}
static void clearEvents() {
  for (int i = 0; i < KEY_N; i++) { gEvt[i].shortPress = false; gEvt[i].longPress = false; gEvt[i].repeat = 0; }
}
static void keysPoll() {
  uint32_t now = millis();
  for (int i = 0; i < KEY_N; i++) {
    bool raw = (digitalRead(KEY_PIN[i]) == LOW);
    if (raw != gKeyPrev[i]) { gKeyPrev[i] = raw; gKeyT[i] = now; continue; }
    if (now - gKeyT[i] < DEBOUNCE_MS) continue;
    if (raw != gKeyStable[i]) {
      gKeyStable[i] = raw;
      if (raw) { gKeyDownAt[i] = now; gKeyLongFired[i] = false; }
      else     { if (!gKeyLongFired[i]) gEvt[i].shortPress = true; gKeyLongFired[i] = false; }
    }
    if (gKeyStable[i]) {
      if (!gKeyLongFired[i] && now - gKeyDownAt[i] >= LONG_MS) {
        gKeyLongFired[i] = true; gEvt[i].longPress = true; gKeyRepeatAt[i] = now;
      } else if (gKeyLongFired[i] && now - gKeyRepeatAt[i] >= REPEAT_MS) {
        gKeyRepeatAt[i] = now; gEvt[i].repeat++;
      }
    }
  }
}

/* ==================== 计时器（后台常驻） ==================== */
static uint32_t gSwAccum = 0, gSwStart = 0;
static bool     gSwRun = false;
static uint32_t gTdTotal = 0, gTdStart = 0;
static bool     gTdRun = false;

static uint32_t swElapsed() { return gSwAccum + (gSwRun ? (millis() - gSwStart) : 0); }
static uint32_t tdRemain() {
  if (!gTdRun) return gTdTotal;
  uint32_t used = millis() - gTdStart;
  return (used >= gTdTotal) ? 0 : (gTdTotal - used);
}
static void swToggle() {
  if (gSwRun) { gSwAccum += millis() - gSwStart; gSwRun = false; wakeLockRelease(WL_STOPWATCH, "正计时"); }
  else        { gSwStart = millis(); gSwRun = true;  wakeLockAcquire(WL_STOPWATCH, "正计时"); }
}
static void swReset() { gSwRun = false; gSwAccum = 0; wakeLockRelease(WL_STOPWATCH, "正计时"); }
static void tdToggle() {
  if (gTdRun) { gTdTotal = tdRemain(); gTdRun = false; wakeLockRelease(WL_TIMER, "倒计时"); }
  else if (gTdTotal > 0) { gTdStart = millis(); gTdRun = true; wakeLockAcquire(WL_TIMER, "倒计时"); }
}
static void tdStopClear() { gTdRun = false; gTdTotal = 0; wakeLockRelease(WL_TIMER, "倒计时"); }

/* ==================== 界面状态 ==================== */
enum AppId {
  APP_HOME = 0, APP_PRECISE, APP_STOPWATCH, APP_TIMER, APP_SCHEDULE,  /* 菜单可见 */
  APP_READER, APP_BTCONF, APP_WIFICONF, APP_TEXTIN, APP_WIFI, APP_BRIGHT,  /* 隐藏，靠 ID 进 */
  APP_COUNT
};
#define MENU_COUNT 5          /* 菜单只列前 5 项 */
#define ID_MAX_BITS 16        /* 普通编号最多 8 位；隐藏编号 = 8 位前缀 + 编号 */
/* 编号输入失败的统一提示：不区分"没这个应用"和"这个编号被隐藏了"，
 * 否则错误文案本身就泄露了哪些编号是隐藏应用。 */
#define ID_ERR_TEXT    "e:app_not_found"
#define HID_PREFIX     "10010011"
#define HID_PREFIX_LEN 8      /* 8 位 @2x 正好占满 128px 屏宽 */
enum Screen { SCR_APP, SCR_MENU, SCR_ID };

static const char *APP_NAME[APP_COUNT] = {
  "主页", "精确时钟", "正计时", "倒计时", "课表",
  "阅读器", "蓝牙配置", "网页配置", "输入法", "WiFi", "亮度"
};

static int      gApp = APP_HOME;
static int      gLastApp = -1;          /* -1 表示还没有"上一次应用" */
static enum Screen gScr = SCR_APP;
static int      gMenuSel = 0;
static char     gIdBuf[ID_MAX_BITS + 1] = {0};
static uint8_t  gIdLen = 0;
static bool     gIdHidden = false;   /* 已输入隐藏前缀，后续位不显示 */
static bool     gHiddenApp = false;  /* 当前应用是隐藏方式进来的 */
static uint32_t gHiddenAt = 0;

static char     gToast[40] = {0};
static uint32_t gToastUntil = 0;
static void toast(const char *m, uint32_t ms) { strncpy(gToast, m, sizeof(gToast) - 1); gToastUntil = millis() + ms; }

/* 倒计时归零：全屏闪 5 秒（白/黑 250ms 交替），按任意键停止。
 * 直接盖在画面上而不是画文字——全屏闪一眼就能看见，不用盯着屏幕看内容。 */
#define FLASH_MS    5000
#define FLASH_STEP  250
static uint32_t gFlashUntil = 0;
static uint32_t gFlashNext  = 0;
static bool     gFlashWhite = false;

static bool flashActive() { return gFlashUntil && (int32_t)(millis() - gFlashUntil) < 0; }
static void flashStart()  {
  gFlashUntil = millis() + FLASH_MS;
  gFlashNext  = 0;
  gFlashWhite = false;
  gLastActivity = millis();      /* 别一闪完就被 30 秒自动息屏吃掉 */
}
static void flashStop()   { gFlashUntil = 0; }

/* ---------------- 时钟：内部走表，定期对表 ----------------
 * 现场 I2C 有接触不良的迹象（偶发卡死/花屏），所以不再每秒读 DS3231：
 *   · 平时完全不碰 RTC，用 millis 把 gNow 一秒一秒推下去；
 *   · 每 RTC_SYNC_MS 对一次表：先读一次记住当前秒，然后每 RTC_POLL_MS 读一次，
 *     等秒数跳变的那一刻把 gNow 锚定到新的整秒（锚点误差 = 一个轮询周期）；
 *   · 读不到、或等了 RTC_SYNC_WAIT 还不跳秒，就判掉线：内部继续走，
 *     第四行弹 e:rtc_offline（走现有 toast，不新造 UI）。
 */
#define RTC_SYNC_MS   30000u    /* 30 秒对一次表 */
#define RTC_POLL_MS      10u    /* 对表时密集轮询的间隔 */
#define RTC_SYNC_WAIT  2500u    /* 最多等 2.5 秒还不跳秒就判掉线 */

/* gNow / gNowOk / gNowMs 在上面已声明（appRtcReadUnix 要用） */
/* gNowMs = 当前这一秒的起点（millis） */
static bool     gRtcOnline  = true;
static bool     gSyncBusy   = false;    /* 正在等跳秒 */
static uint8_t  gSyncSecond = 0;        /* 本轮第一次读到的秒数 */
static uint32_t gSyncStart  = 0;        /* 本轮开始时刻 */
static uint32_t gSyncLast   = 0;        /* 上一次轮询时刻 */
static uint32_t gSyncNext   = 0;        /* 下一轮对表时刻 */

static void nextSecond(RtcTime &t) {
  if (++t.second < 60) return;
  t.second = 0;
  if (++t.minute < 60) return;
  t.minute = 0;
  if (++t.hour < 24) return;
  t.hour = 0;
  static const uint8_t DIM[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
  bool leap = ((t.year % 4 == 0 && t.year % 100 != 0) || (t.year % 400 == 0));
  int dim = DIM[t.month - 1] + ((t.month == 2 && leap) ? 1 : 0);
  if (++t.day <= dim) return;
  t.day = 1;
  if (++t.month <= 12) return;
  t.month = 1;
  t.year++;
}

/* 用 millis 推进内部时钟（每轮循环调用，几乎零成本） */
static void rtcAdvance(uint32_t now) {
  if (!gNowOk) return;
  while ((uint32_t)(now - gNowMs) >= 1000) {
    gNowMs += 1000;
    nextSecond(gNow);
  }
}

static void rtcMarkOffline(uint32_t now) {
  gSyncBusy = false;
  gSyncNext = now + RTC_SYNC_MS;
  if (!gRtcOnline) return;
  gRtcOnline = false;
  logf("[rtc] offline\n");
  toast("e:rtc_offline", 2500);
}

/* 立刻读一次并锚定：开机、写完时间、唤醒后用 */
static void rtcAnchorNow() {
  RtcTime t;
  uint32_t now = millis();
  if (!dsReadTime(t)) { rtcMarkOffline(now); return; }
  gNow      = t;
  gNowOk    = true;
  gNowMs    = now;
  gSyncBusy = false;
  gSyncNext = now + RTC_SYNC_MS;
  gRtcOnline = true;
}

/* 主循环调用：平时什么都不做，到点才密集轮询等跳秒 */
static void rtcService(uint32_t now) {
  if (gScreenOff) return;                 /* 息屏不碰总线 */

  if (!gSyncBusy) {
    if ((int32_t)(now - gSyncNext) < 0) return;
    RtcTime t;
    if (!dsReadTime(t)) { rtcMarkOffline(now); return; }
    gSyncSecond = t.second;
    gSyncStart  = now;
    gSyncLast   = now;
    gSyncBusy   = true;
    return;
  }

  if ((uint32_t)(now - gSyncLast) < RTC_POLL_MS) return;
  gSyncLast = now;

  RtcTime t;
  if (dsReadTime(t) && t.second != gSyncSecond) {
    /* 跳秒这一刻：秒边界就在上次轮询到现在之间，取当前时刻当锚点 */
    gNow       = t;
    gNowOk     = true;
    gNowMs     = now;
    gSyncBusy  = false;
    gSyncNext  = now + RTC_SYNC_MS;
    if (!gRtcOnline) { gRtcOnline = true; logf("[rtc] back\n"); }
    return;
  }
  if ((uint32_t)(now - gSyncStart) >= RTC_SYNC_WAIT) rtcMarkOffline(now);
}

static uint32_t subMilli() { return (millis() - gNowMs) % 1000; }

/* 供 timetable.cpp 算 ISO 周数用，避免它直接依赖这里的 static 变量 */
bool appNowYmd(int *y, int *m, int *d) {
  if (!gNowOk) return false;
  *y = gNow.year; *m = gNow.month; *d = gNow.day;
  return true;
}

/* ---------------- 唤醒后的按键锁 ----------------
 * 长按 0/1 唤醒时手指还按着，按键的 repeat 事件会持续产生。
 * 直接放开的话，倒计时页会被一路加秒。
 * 所以唤醒后先锁住全部按键：等所有键松开，再等 200ms 才解锁。 */
static bool     gKeyLocked = false;
static uint32_t gKeyUnlockAt = 0;

static void keyLock() { gKeyLocked = true; gKeyUnlockAt = 0; }

/* 返回 true 表示仍处于锁定状态，调用方应忽略本帧全部按键 */
static bool keyLockPoll() {
  if (!gKeyLocked) return false;
  bool anyDown = false;
  for (int i = 0; i < KEY_N; i++) if (gKeyStable[i]) { anyDown = true; break; }
  if (anyDown) { gKeyUnlockAt = 0; return true; }
  if (gKeyUnlockAt == 0) { gKeyUnlockAt = millis() + 200; return true; }
  if ((int32_t)(millis() - gKeyUnlockAt) < 0) return true;
  gKeyLocked = false;
  logf("[key] unlock\n");
  return false;
}

/* ---------------- 息屏 ---------------- */
/* 定义在下面的导航段，这里先用 */
static void goHome();
static bool appHidden(int id);

static void screenOff() {
  if (gScreenOff) return;
  gScreenOff = true;

  /* 隐藏应用息屏即退出：唤醒后回到主页，别人碰这台机器不会直接看到
   * 阅读器还开着（也免得"上次应用"绕回去）。普通应用不这么做——
   * 它们本来就能从菜单进，退出反而丢上下文。 */
  if (appHidden(gApp)) {
    goHome();
    logf("[scr] hidden quit\n");
  }

  /* 0xAE 直接把像素全关，不需要再往 GDDRAM 写 1024 字节空白；
   * 唤醒时 screenWake() 会置 gPrevValid=false，整屏重画一遍。 */
  clearBuf();
  oledCmd(0xAE);
  logf("[scr] off\n");
}
static void screenWake() {
  if (!gScreenOff) return;
  gScreenOff = false;
  /* 息屏期间模块可能重启过（热插拔/供电抖动）：它的 I2C 还会 ACK，
   * 但显存和寄存器都是默认值，光发 0xAF 不一定真的亮。
   * 这里先补一遍"显示开 + 电荷泵 + 对比度"，下一帧再整屏重画。 */
  oledDisplayOn();
  if (gOledFailStreak >= 3 && gOledOk) {   /* 唤醒序列就写不进去：直接判掉线 */
    gOledOk = false;
    gOledTries = 0;
    gOledRetryAt = millis();
    logf("[oled] lost on wake\n");
    toast("e:oled_lost", 1500);
  }
  gSyncNext = millis();    /* 息屏期间不碰总线，醒来下一轮循环立刻对表 */
  gPrevValid = false;      /* 息屏时屏幕被清空过，唤醒必须整屏重画 */
  keyLock();               /* 唤醒用的长按不能漏进应用 */
  gLastActivity = millis();
  logf("[scr] on\n");
}

static void wakeUp(WakeSource src) {
  if (gScreenOff) {
    screenWake();
    gLastActivity = millis();
    mqHold();                       /* 亮屏后先让滚动条停 1.5 秒 */
    logf("[wake] %s\n", WAKE_NAME[src]);
  }
}

/* ---------------- 通用行 / 列表 ----------------
 * 全机只有这一套行渲染：放得下就静止，放不下就滚动（1.5s 停顿 / 45ms 一步 /
 * 2px），选中行整行反白，right 是右侧固定列（如百分比），不会被滚动内容盖住。
 * 以前主页、书目、目录、课表各有一份走马灯，改一处漏三处。 */
static uint32_t gRowKey  = 0;
static int16_t  gRowOff  = 0;
static uint32_t gRowNext = 0;

#define MQ_HOLD_MS 1500
#define MQ_STEP_MS 45

static uint32_t mqKey(const char *s) {
  uint32_t h = 2166136261u;
  for (const uint8_t *p = (const uint8_t *)s; *p; p++) { h ^= *p; h *= 16777619u; }
  return h ? h : 1u;                 /* 0 留给"强制重排" */
}

/* 定义在 fitText 之后，这里先声明（主页/课表在上面就要用） */
static void uiRow(int y, const char *text, bool sel, const char *right, bool scroll);
typedef void (*UiItemFn)(int i, char *buf, size_t n, char *right, size_t rn);
static void uiList(const char *title, const char *pageRight, int n, int sel,
                   int visible, int y0, UiItemFn item);

/* 回到主页 / 亮屏时，先让滚动条停 1.5 秒再滚 */
static void mqHold() {
  gRowNext = millis() + MQ_HOLD_MS;
  gRowOff  = 0;
  gRowKey  = 0;
}

static void hhmm(char *buf, size_t n, uint16_t min) {
  snprintf(buf, n, "%u:%02u", (unsigned)(min / 60), (unsigned)(min % 60));
}

/* 还有多久：2小时15分 / 45分 / 不到1分 */
static void durText(char *buf, size_t n, int min) {
  if (min <= 0)      snprintf(buf, n, "不到1分");
  else if (min < 60) snprintf(buf, n, "%d分", min);
  else               snprintf(buf, n, "%d小时%d分", min / 60, min % 60);
}

/* 主页第 4 行：固定句式，一眼看完当前状态。不加「上课：/下课：」前缀——
 * 时态已经由「正在上 / 还剩」和「下节 / 还有」表达清楚，前缀白占 3 个字。
 *   正在上 X，还剩 A，下节 Y
 *   下节 X，还有 A，下下节 Y
 *   今天的课都上完了
 * 后面那句（下节 / 下下节）没有对应课程时整段省掉，不显示「无」。
 * 名词用课名，时间统一成人话（"45分" / "1小时20分"）。 */
/* 按天取课表用的索引缓冲：TT_MAX 提到 192 后，四处各压 768B 到栈上太浪费，
 * 统一用这一块（同一时刻只有一处在用）。 */
static int gDayIdx[TT_MAX];

static void drawHomeSchedule() {
  if (!gNowOk) { drawCenter(ROW3, "--"); return; }

  char line[160], d1[16], d2[16];
  int  today  = weekdayIso(gNow.year, gNow.month, gNow.day);
  int  nowMin = (int)gNow.hour * 60 + gNow.minute;

  int n = ttDayList(today, gDayIdx, TT_MAX);
  if (n == 0) { drawCenter(ROW3, "今天没课"); return; }

  /* 一次遍历：正在上 / 下节 / 下下节。
   * 事件（start==end）不会"正在上"，只会作为下节/下下节出现。 */
  int cur = -1, nx = -1, nn = -1;
  for (int i = 0; i < n; i++) {
    const TtCourse *c = ttGet(gDayIdx[i]);
    if (!c || c->global) continue;               /* 全局事件不参与时间线 */
    if (c->start != c->end && nowMin >= (int)c->start && nowMin < (int)c->end) {
      cur = gDayIdx[i];
    } else if ((int)c->start > nowMin) {
      if (nx < 0)      nx = gDayIdx[i];
      else if (nn < 0) { nn = gDayIdx[i]; break; }
    }
  }
  const char *nxN = (nx >= 0 && ttGet(nx)) ? ttGet(nx)->name : nullptr;
  const char *nnN = (nn >= 0 && ttGet(nn)) ? ttGet(nn)->name : nullptr;

  if (cur >= 0) {
    const TtCourse *c = ttGet(cur);
    durText(d1, sizeof(d1), (int)c->end - nowMin);
    if (nxN)
      snprintf(line, sizeof(line), "正在上 %s，还剩 %s，下节 %s", c->name, d1, nxN);
    else
      snprintf(line, sizeof(line), "正在上 %s，还剩 %s", c->name, d1);
  } else if (nxN) {
    const TtCourse *c = ttGet(nx);
    durText(d1, sizeof(d1), (int)c->start - nowMin);
    if (nnN)
      snprintf(line, sizeof(line), "下节 %s，还有 %s，下下节 %s", nxN, d1, nnN);
    else
      snprintf(line, sizeof(line), "下节 %s，还有 %s", nxN, d1);
  } else {
    snprintf(line, sizeof(line), "今天的课都上完了");
  }

  /* 全局事件：取离现在最近的两个（已过去的跳过），拼在句子末尾。
   * 显示成「<相对>后 名称 <绝对时间>」，如「1小时20分后 放学 18:40」。
   * 一遍扫出两个最小 start，不再需要 used[TT_MAX]（192 条时是 192B 栈 + O(2n)）。 */
  {
    int e1 = -1, e2 = -1;
    for (int i = 0; i < n; i++) {
      const TtCourse *c = ttGet(gDayIdx[i]);
      if (!c || !c->global) continue;
      if ((int)c->start <= nowMin) continue;                 /* 已经过去 */
      if (e1 < 0 || c->start < ttGet(gDayIdx[e1])->start) { e2 = e1; e1 = i; }
      else if (e2 < 0 || c->start < ttGet(gDayIdx[e2])->start) { e2 = i; }
    }
    char tail[64];
    int  pick[2] = { e1, e2 };
    for (int k = 0; k < 2; k++) {
      if (pick[k] < 0) continue;                             /* 最多两个 */
      const TtCourse *c = ttGet(gDayIdx[pick[k]]);
      durText(d2, sizeof(d2), (int)c->start - nowMin);
      snprintf(tail, sizeof(tail), "，%s后 %s %02u:%02u", d2, c->name,
               (unsigned)(c->start / 60), (unsigned)(c->start % 60));
      strncat(line, tail, sizeof(line) - strlen(line) - 1);
    }
  }

  /* 放得下就居中（短句如"今天没课"），放不下才交给 uiRow 去滚 */
  if (textWidthScaled(line, 1) <= SCREEN_W) drawCenter(ROW3, line);
  else                                      uiRow(ROW3, line, false, nullptr, true);
}

/* ---------------- 各页面绘制 ---------------- */
static void drawHome() {
  char l1[32], l2[16];
  if (gNowOk) {
    snprintf(l1, sizeof(l1), "%02u.%02u.%02u-周%s", (unsigned)(gNow.year % 100),
             gNow.month, gNow.day, WEEK_CN[weekdayFromDate(gNow.year, gNow.month, gNow.day)]);
    drawText(0, ROW0, l1);
    snprintf(l2, sizeof(l2), "%02u:%02u:%02u", gNow.hour, gNow.minute, gNow.second);
    drawCenterScaled(ROW1 + 1, l2, 2);
  } else {
    drawText(0, ROW0, "--.--.--");
    drawCenterScaled(ROW1 + 1, "--:--:--", 2);
  }
  drawHomeSchedule();
}

static void drawPrecise() {
  char l2[16], l3[12];
  if (gNowOk) {
    snprintf(l2, sizeof(l2), "%02u:%02u:%02u", gNow.hour, gNow.minute, gNow.second);
    drawCenterScaled(ROW1 - 2, l2, 2);
    snprintf(l3, sizeof(l3), ".%03u", (unsigned)subMilli());
    drawCenter(ROW3, l3);
  } else {
    drawCenterScaled(ROW1, "--:--:--", 2);
    drawCenter(ROW3, ".---");
  }
}

static void drawStopwatch() {
  uint32_t ms = swElapsed();
  uint32_t totalSec = ms / 1000;
  char l0[24], l2[16], l3[12];
  snprintf(l0, sizeof(l0), "正计时 %s", gSwRun ? "运行中" : "已暂停");
  drawText(0, ROW0, l0);
  snprintf(l2, sizeof(l2), "%02u:%02u:%02u", (unsigned)(totalSec / 3600),
           (unsigned)((totalSec / 60) % 60), (unsigned)(totalSec % 60));
  drawCenterScaled(ROW1 + 1, l2, 2);
  snprintf(l3, sizeof(l3), ".%03u", (unsigned)(ms % 1000));   /* 与精确时钟同精度 */
  drawCenter(ROW3, l3);
}

static void drawTimer() {
  uint32_t rem = tdRemain();
  uint32_t totalSec = rem / 1000;
  char l0[24], l2[16], l3[20];
  if (gTdRun)   snprintf(l0, sizeof(l0), "倒计时 运行中");
  else if (rem) snprintf(l0, sizeof(l0), "倒计时 已暂停");
  else          snprintf(l0, sizeof(l0), "倒计时 待设定");
  drawText(0, ROW0, l0);

  snprintf(l2, sizeof(l2), "%02u:%02u:%02u", (unsigned)(totalSec / 3600),
           (unsigned)((totalSec / 60) % 60), (unsigned)(totalSec % 60));
  drawCenterScaled(ROW1 + 1, l2, 2);

  if (gTdTotal == 0) drawCenter(ROW3, "0加1分 1加1秒");
  else {
    snprintf(l3, sizeof(l3), "%u分%u秒", (unsigned)(gTdTotal / 60000),
             (unsigned)((gTdTotal / 1000) % 60));
    drawCenter(ROW3, l3);
  }
}

static const char *DAY_CN[7] = {"一", "二", "三", "四", "五", "六", "日"};

static int  gSchSel = 0;    /* 列表光标 */
static int  gSchDay = 0;    /* 0=跟随今天，1..7=指定星期 */

static int schShowDay() {
  if (gSchDay >= 1 && gSchDay <= 7) return gSchDay;
  if (!gNowOk) return 1;
  return weekdayIso(gNow.year, gNow.month, gNow.day);
}

/* 把光标落在"正在上"或"下一个"的课/事件上。
 * 课程看 end > now（含正在进行），事件是单点，看 start >= now。 */
static void schFocusNow() {
  int n = ttDayList(schShowDay(), gDayIdx, TT_MAX);
  if (n <= 0) { gSchSel = 0; return; }
  if (!gNowOk || gSchDay != 0) { gSchSel = 0; return; }   /* 非今天就不猜 */

  int nowMin = (int)gNow.hour * 60 + gNow.minute;
  for (int i = 0; i < n; i++) {
    const TtCourse *c = ttGet(gDayIdx[i]);
    if (!c) continue;
    bool hit = (c->start == c->end) ? ((int)c->start >= nowMin)
                                    : ((int)c->end > nowMin);
    if (hit) { gSchSel = i; return; }
  }
  gSchSel = n - 1;          /* 今天已经上完，停在最后一节 */
}

/* 课表页：行文字由 itemSch 拼（事件前面加 ·），右侧没有附加列 */
static const int *gSchIdx = nullptr;      /* 显示行 -> 课程下标 */

static void itemSch(int i, char *buf, size_t n, char *rt, size_t rn) {
  (void)rt; (void)rn;
  const TtCourse *c = (gSchIdx && i < TT_MAX) ? ttGet(gSchIdx[i]) : nullptr;
  if (!c) return;
  char t1[8], t2[8];
  hhmm(t1, sizeof(t1), c->start);
  if (c->start == c->end) {
    snprintf(buf, n, "· %s %s", t1, c->name);          /* 事件：单点 */
  } else {
    hhmm(t2, sizeof(t2), c->end);
    snprintf(buf, n, "%s-%s %s", t1, t2, c->name);
  }
}

static void drawSchedule() {
  int  day = schShowDay();
  int  n   = ttDayList(day, gDayIdx, TT_MAX);
  char title[64];

  snprintf(title, sizeof(title), "课表 %s周%s", (gSchDay == 0) ? "今天·" : "", DAY_CN[day - 1]);
  if (n == 0) { drawTitleBar(title); drawCenter(ROW2, "这天没有课"); return; }
  if (gSchSel >= n) gSchSel = n - 1;
  if (gSchSel < 0)  gSchSel = 0;

  gSchIdx = gDayIdx;
  uiList(title, nullptr, n, gSchSel, 3, ROW1, itemSch);
  gSchIdx = nullptr;
}

static void itemMenu(int i, char *buf, size_t n, char *rt, size_t rn) {
  (void)rt; (void)rn;
  snprintf(buf, n, "%s", APP_NAME[i]);
}

static void drawMenu() {
  uiList(nullptr, nullptr, MENU_COUNT, gMenuSel, 4, ROW0, itemMenu);
}

static void drawIdInput() {
  char l2[20];
  uint8_t sc = 2;

  if (gIdLen == 0) { l2[0] = '_'; l2[1] = 0; }
  else if (gIdHidden) {
    /* 隐藏模式：只画那 8 位前缀（@2x 正好占满一行），后面的位一个字都不显示 */
    memcpy(l2, gIdBuf, HID_PREFIX_LEN);
    l2[HID_PREFIX_LEN] = 0;
  } else {
    if (gIdLen > 8) sc = 1;               /* 普通输入超长时缩到 1 倍免得溢出 */
    memcpy(l2, gIdBuf, gIdLen);
    l2[gIdLen] = 0;
  }

  drawCenterScaled(8 + (sc == 1 ? 6 : 0), l2, sc);
  drawCenter(ROW3, "#确认 *返回");
}

/* 编号 → 应用。编号是二进制位串，前导 0 不影响结果。
 *   0/00   主页        1/01  精确时钟    10   正计时
 *   11     倒计时      100   阅读器（隐藏）      101  蓝牙配置
 *   111    课表        110   未定义（输入后无效）
 * 输入最多 ID_MAX_BITS=16 位，够放「8 位前缀 + 8 位编号」。
 */
/* 应用的三级可见性：
 *   1) 注册进菜单（MENU_COUNT 以内）      —— 主页 # 选
 *   2) 不注册、也不隐藏                  —— 直接输 appid 启动
 *   3) 不注册、且启用高级隐藏            —— 必须「前缀 + appid」才能启动，
 *                                          且不会被主页长按 * 返回
 * 隐藏只影响"怎么进"，编号解析本身仍是同一套。
 */
static bool appHidden(int id) {
  switch (id) {
    case APP_READER: return true;      /* 阅读器：高级隐藏 */
    default:         return false;
  }
}


/* 纯解析：只看位串的值，不看是否隐藏。前导 0 不影响（00100 == 100）*/
static int idToAppRaw(const char *bits, int len) {
  if (len <= 0) return -1;
  int v = 0;
  for (int i = 0; i < len; i++) v = (v << 1) | (bits[i] - '0');
  switch (v) {
    case 0: return APP_HOME;
    case 1: return APP_PRECISE;
    case 2: return APP_STOPWATCH;
    case 3: return APP_TIMER;
    case 4: return APP_READER;
    case 5: return APP_BTCONF;
    case 7: return APP_SCHEDULE;
    case 8: return APP_WIFICONF;      /* 1000 */
    case 9: return APP_TEXTIN;        /* 1001 */
    case 10: return APP_WIFI;         /* 1010 */
    case 11: return APP_BRIGHT;       /* 1011 */
    default: return -1;
  }
}

/* 普通输入：隐藏应用不认，必须走前缀 */
static int idToApp(const char *bits, int len) {
  int id = idToAppRaw(bits, len);
  return (id >= 0 && appHidden(id)) ? -1 : id;
}

/* 前缀之后：切掉前缀按普通规则解析（含前导 0），但只认隐藏应用。
 * 与普通入口严格互斥：隐藏应用只能用「前缀+appid」进，
 * 其他应用只能用纯 appid 进。 */
static int idToHiddenApp(const char *bits, int len) {
  int id = idToAppRaw(bits, len);
  return (id >= 0 && appHidden(id)) ? id : -1;
}

/* 网页配置页：显示 SSID / 密码 / IP / 客户端数。
 * 和蓝牙配置互斥：进这个页面会先关蓝牙，退出时关 AP。 */
static void drawWifiConf() {
  if (webcfgFailed()) {
    clearBuf();
    drawTitleBar("网页配置");
    drawCenter(ROW1 + 4, "热点启动失败");
    drawCenter(ROW2 + 4, "串口看 [WiFi] 日志");
    drawCenter(ROW3 + 4, "* 重试");
    return;
  }
  if (!webcfgOn()) { drawLoading("网页配置", "启动热点", gAnimTick); return; }
  clearBuf();
  drawTitleBar("网页配置");
  char b[32];
  snprintf(b, sizeof(b), "%s", webcfgSsid());
  drawCenter(18, b);
  snprintf(b, sizeof(b), "%s", webcfgPass());
  drawCenterScaled(32, b, 1);
  snprintf(b, sizeof(b), "%s %d台", webcfgIp(), webcfgClients());
  drawCenter(40, b);
  drawCenter(54, "#SSID 0口令 *重来");
}

/* ---------------- 二进制输入法 ----------------
 * 只用 4 个键敲 ASCII：下面一行是 0/1 位，凑满 8 位立刻自动转成一个字符
 * 追加到上面一行；转出来是退格(0x08/0x7F)就删掉最后一个字符，
 * 是回车(0x0D/0x0A)就提交。短按 * 清空当前位，长按 * 回主页。
 * # 是"提交"：不足 8 位的半截位直接丢掉。
 */
#define TI_MAX 32
static char     gTiText[TI_MAX + 1] = "";
static uint16_t gTiBits = 0;
static uint8_t  gTiNBits = 0;
static uint8_t  gTiTarget = 0;          /* 0=SSID 1=口令 */
static int      gTiAfter  = APP_HOME;   /* 提交后回到哪一页 */
static void   (*gTiDone)(const char *) = nullptr;

static void tiBegin(uint8_t target, const char *initial, void (*done)(const char *), int after) {
  gTiTarget = target;
  gTiAfter  = after;
  gTiDone = done;
  snprintf(gTiText, sizeof(gTiText), "%s", initial ? initial : "");
  gTiBits = 0;
  gTiNBits = 0;
}

static void tiSubmit() {
  if (gTiDone) gTiDone(gTiText);
  gTiDone = nullptr;
}

/* 只有两行：上面是已输入的字符，下面是正在敲的 0/1 位。
 * 位数放在标题栏右侧（8/8 时带个 #，提示可以转换了），
 * 不再单占一行 —— 原来第三行正好压在 toast 上，看着像"没刷新"。 */
static void drawTextInput() {
  char title[16], cnt[12];
  snprintf(title, sizeof(title), "%s", gTiTarget ? "输入口令" : "输入SSID");
  snprintf(cnt, sizeof(cnt), "%d/8", gTiNBits);
  drawTitleBarRight(title, cnt);

  /* 第一行：已输入的字符，太长就显示尾部（留 1px 边距，别贴边） */
  int w = textWidthScaled(gTiText, 1);
  int x = (w > SCREEN_W - 2) ? (SCREEN_W - 2 - w) : 1;
  if (gTiText[0]) drawText(x, 16, gTiText);

  /* 第二行：当前位，4 位一组分开，末尾补 '_' 当光标 */
  char b[24];
  int o = 0;
  for (int i = 0; i < gTiNBits; i++) {
    if (i == 4) b[o++] = ' ';
    b[o++] = ((gTiBits >> (gTiNBits - 1 - i)) & 1) ? '1' : '0';
  }
  b[o] = 0;
  if (gTiNBits < 8) { b[o++] = '_'; b[o] = 0; }
  drawText(2, 34, o ? b : "_");
}

/* 把已经凑满的 8 位转成一个字符：追加 / 退格 / 提交 */
static void tiConvert() {
  uint8_t c = (uint8_t)gTiBits;
  gTiBits = 0; gTiNBits = 0;
  if (c == 0x08 || c == 0x7F) {                   /* 退格：删掉最后一个字符 */
    size_t l = strlen(gTiText);
    if (l > 0) {
      size_t k = l - 1;
      while (k > 0 && ((uint8_t)gTiText[k] & 0xC0) == 0x80) k--;
      gTiText[k] = 0;
    }
  } else if (c == 0x0D || c == 0x0A) {            /* 回车：直接提交 */
    tiSubmit();
    gApp = gTiAfter;
  } else if (c >= 0x20 && c < 0x7F) {             /* 普通可打印字符 */
    size_t l = strlen(gTiText);
    if (l < TI_MAX) { gTiText[l] = (char)c; gTiText[l + 1] = 0; }
  } else {
    toast("不可打印", 900);
  }
}

/* zeroCnt/oneCnt 是这一轮要压进多少位：短按 1 下，长按按住会连发。
 * 满 8 位立刻自动转换；# 是提交（半截位丢掉）。 */
static void tiKey(uint8_t zeroCnt, uint8_t oneCnt, bool hashS, bool starS) {
  while (zeroCnt-- && gTiNBits < 8) { gTiBits = (uint16_t)(gTiBits << 1); gTiNBits++; }
  while (oneCnt--  && gTiNBits < 8) { gTiBits = (uint16_t)((gTiBits << 1) | 1); gTiNBits++; }
  if (starS) { gTiBits = 0; gTiNBits = 0; }

  if (gTiNBits >= 8) tiConvert();                 /* 满 8 位自动转换，不用按 # */

  if (hashS) {                                    /* # 提交 */
    gTiBits = 0; gTiNBits = 0;
    tiSubmit();
    gApp = gTiAfter;
  }
}

/* 亮度页：5 级亮度条 + 当前档位；0 减 / 1 加，* 回主页 */
static void drawBrightness() {
  char buf[24];
  clearBuf();
  snprintf(buf, sizeof(buf), "L%d", gBrIdx + 1);
  drawTitleBarRight("亮度", buf);

  /* 5 格亮度条：当前档反白 */
  const int x0 = 6, y0 = 20, cw = 20, gap = 4, h = 16;
  char lb[2] = { 0, 0 };
  for (int i = 0; i < BR_N; i++) {
    int x = x0 + i * (cw + gap);
    if (i == gBrIdx) fillRect(x, y0, x + cw - 1, y0 + h - 1);
    else             drawRect(x, y0, x + cw - 1, y0 + h - 1);
    lb[0] = (char)('1' + i);
    drawTextMode(x + 7, y0 + 2, lb, 1, i != gBrIdx);
  }

  snprintf(buf, sizeof(buf), "0x%02X  0暗 1亮", brReg());
  drawCenter(42, buf);
}

/* 蓝牙配置页：启动中显示加载动画，就绪后显示 PIN 与状态 */
static void drawBtConf() {
  if (btStarting()) { drawLoading("蓝牙配置", "启动服务", gAnimTick); return; }
  clearBuf();
  drawTitleBar("蓝牙配置");
  drawCenterScaled(18, btPinText(), 2);      /* 6 位 PIN ×2 倍 = 96px */
  drawCenter(50, btStateText());
}

/* ---------------- 阅读器 ---------------- */
static int gRdView = 0;   /* 0=书目 1=正文 2=目录 */
static int gRdSel  = 0;
static int gTocSel = 0;

/* 按像素宽度截断，超出补省略号（不切断 UTF-8） */
static void fitText(char *dst, size_t dn, const char *src, int maxW) {
  int w = 0;
  size_t o = 0;
  const char *p = src;
  while (*p) {
    const char *q = p;
    uint32_t cp = utf8Next(q);
    const wqy14_glyph_t *g = findGlyph(cp);
    int gw = g ? g->w : 8;
    if (w + gw > maxW - 8) break;
    size_t len = (size_t)(q - p);
    if (o + len + 4 >= dn) break;
    memcpy(dst + o, p, len);
    o += len;
    w += gw;
    p = q;
  }
  if (*p && o + 3 < dn) {
    dst[o++] = (char)0xE2; dst[o++] = (char)0x80; dst[o++] = (char)0xA6;
  }
  dst[o] = 0;
}

/* ---------------- 通用行渲染的具体实现 ---------------- */
static void uiRow(int y, const char *text, bool sel, const char *right, bool scroll) {
  int rw    = (right && *right) ? textWidthScaled(right, 1) : 0;
  int avail = SCREEN_W - (rw ? rw + 6 : 3);
  int tw    = textWidthScaled(text, 1);
  int x     = 2;
  char cut[96];
  const char *draw = text;

  if (sel) fillRect(0, y, SCREEN_W - 1, y + 14);

  if (scroll && tw > avail) {
    gRowBusy = true;                       /* 起滚前的停顿也要出帧 */
    uint32_t now = millis();
    uint32_t k   = mqKey(text);
    if (k != gRowKey) { gRowKey = k; gRowOff = 0; gRowNext = now + MQ_HOLD_MS; }
    if ((int32_t)(now - gRowNext) >= 0) {
      gRowOff += 2;
      if (gRowOff > tw - avail + 16) { gRowOff = 0; gRowNext = now + MQ_HOLD_MS; }
      else                           { gRowNext = now + MQ_STEP_MS; }
    }
    x = 2 - gRowOff;
  } else if (tw > avail) {
    fitText(cut, sizeof(cut), text, avail); /* 不滚动就截断加省略号 */
    draw = cut;
  }

  if (sel) drawTextMode(x, y, draw, 1, false);
  else     drawText(x, y, draw);

  if (rw) {
    /* 右侧固定列：先把滚过来的字擦掉，再画，保证永远看得见 */
    if (sel) fillRect(SCREEN_W - rw - 4, y, SCREEN_W - 1, y + 14);
    if (sel) drawTextMode(SCREEN_W - rw - 2, y, right, 1, false);
    else     drawText(SCREEN_W - rw - 2, y, right);
  }
}

/* 列表页：header（可空）+ 若干行 + 上下越界小三角。
 * item() 负责把第 i 项的文字填进 buf、右侧列填进 rt（可留空）。 */
static void uiList(const char *title, const char *pageRight, int n, int sel,
                   int visible, int y0, UiItemFn item) {
  if (title) {
    if (pageRight && *pageRight) drawTitleBarRight(title, pageRight);
    else                         drawTitleBar(title);
  }
  int first = (sel >= visible) ? sel - (visible - 1) : 0;
  char buf[96], rt[16];
  for (int i = 0; i < visible; i++) {
    int k = first + i;
    if (k >= n) break;
    buf[0] = 0; rt[0] = 0;
    item(k, buf, sizeof(buf), rt, sizeof(rt));
    uiRow(y0 + i * 16, buf, k == sel, rt, k == sel);   /* 只有选中行会滚 */
  }
  if (first > 0)           fillRect(124, 2, 127, 5);
  if (first + visible < n) fillRect(124, 58, 127, 61);
}

static void itemBook(int i, char *buf, size_t n, char *rt, size_t rn) {
  snprintf(buf, n, "%s", rdBookTitle(i));      /* 优先用 ezzbk 元数据里的书名 */
  snprintf(rt, rn, "%d%%", rdBookPercent(i));
}

static void itemToc(int i, char *buf, size_t n, char *rt, size_t rn) {
  (void)rt; (void)rn;
  snprintf(buf, n, "%s", rdTocName(i));
}

static void drawBookList() {
  int n = rdBookCount();
  if (n == 0) {
    drawTitleBar("阅读器");
    drawCenter(ROW2, "还没有书");
    drawCenter(ROW3 + 2, "App 上传 ezzbk");
    return;
  }
  if (gRdSel >= n) gRdSel = n - 1;
  if (gRdSel < 0)  gRdSel = 0;
  uiList("阅读器", nullptr, n, gRdSel, 3, ROW1, itemBook);
}

static void drawToc() {
  char pct[8];
  snprintf(pct, sizeof(pct), "%d%%", rdPercent());
  int n = rdTocCount();
  if (n == 0) {
    drawTitleBarRight("目录", pct);
    drawCenter(ROW2, "这本书没有目录");
    return;
  }
  if (gTocSel >= n) gTocSel = n - 1;
  if (gTocSel < 0)  gTocSel = 0;
  uiList("目录", pct, n, gTocSel, 3, ROW1, itemToc);
}


/* ---------------- WiFi 应用 ----------------
 * 列表 = 已保存的网 + 最后一条"添加 WiFi"：
 *   #=连接选中    长按#=详情（连接/改口令/删除/返回）    * =回主页（不断线）
 * 扫描页 = 周围所有可见 AP + 最后一条"重新扫描"：
 *   #=已存过就直接连；没存过就进二进制输入法敲口令，存下来再连
 * 蓝牙和网页都能预存：/wifi.json（最多 WF_MAX_SAVED 个）。
 */
enum { WF_LIST = 0, WF_SCAN = 1, WF_INFO = 2 };
static uint8_t gWfView = WF_LIST;
static int     gWfSel = 0;
static int     gWfInfoSel = 0;
static int     gWfInfoIdx = -1;
static char    gWfNewSsid[WF_SSID_MAX + 1] = "";

/* 列表尾部两个固定项：立即校时、添加 WiFi */
static int wfRowCount() { return wifiStaCount() + 2; }

static void itemWfSaved(int i, char *buf, size_t n, char *rt, size_t rn) {
  int c = wifiStaCount();
  if (i == c)      { snprintf(buf, n, "立即校时"); rt[0] = 0; return; }
  if (i > c)       { snprintf(buf, n, "+ 添加 WiFi"); rt[0] = 0; return; }
  snprintf(buf, n, "%s", wifiStaSsid(i));
  bool cur = wifiStaConnected() && !strcmp(wifiStaSsid(i), wifiStaCurSsid());
  snprintf(rt, rn, "%s", cur ? "已连" : "");
}

static void itemWfScan(int i, char *buf, size_t n, char *rt, size_t rn) {
  if (i >= wifiStaScanCount()) { snprintf(buf, n, "+ 重新扫描"); rt[0] = 0; return; }
  bool saved = wifiStaFind(wifiStaScanSsid(i)) >= 0;
  snprintf(buf, n, "%s%s", saved ? "* " : "", wifiStaScanSsid(i));
  snprintf(rt, rn, "%d%s", wifiStaScanRssi(i), wifiStaScanOpen(i) ? "" : " L");
}

static const char *const WF_ACT[4] = { "连接", "改口令", "删除", "返回" };
static void itemWfAct(int i, char *buf, size_t n, char *rt, size_t rn) {
  (void)rt; (void)rn;
  snprintf(buf, n, "%s", (i >= 0 && i < 4) ? WF_ACT[i] : "");
}

static void drawWifiList() {
  int n = wfRowCount();
  if (gWfSel >= n) gWfSel = n - 1;
  if (gWfSel < 0)  gWfSel = 0;
  char st[12];
  wifiStaStateText(st, sizeof(st));
  uiList("WiFi", st, n, gWfSel, 3, ROW1, itemWfSaved);
}

static void drawWifiScan() {
  int n = wifiStaScanCount() + 1;
  if (gWfSel >= n) gWfSel = n - 1;
  if (gWfSel < 0)  gWfSel = 0;
  char rt[12];
  snprintf(rt, sizeof(rt), "%d", wifiStaScanCount());
  uiList("选择网络", rt, n, gWfSel, 3, ROW1, itemWfScan);
}

static void drawWifiInfo() {
  char st[12], t[32];
  wifiStaStateText(st, sizeof(st));
  if (gWfInfoIdx >= 0 && gWfInfoIdx < wifiStaCount())
    fitText(t, sizeof(t), wifiStaSsid(gWfInfoIdx), 70);
  else
    t[0] = 0;
  uiList(t, st, 4, gWfInfoSel, 3, ROW1, itemWfAct);
}

/* 扫描会阻塞 1~2 秒：先把"扫描中"打到屏上，再去扫 */
static void wfScanNow() {
  clearBuf();
  drawLoading("WiFi", "扫描中", 0);
  flushDiff();
  wifiStaScan();
  gWfSel = 0;
}

/* 输入法回调：拿到口令 -> 保存 -> 连接 */
static void wfPassDone(const char *pass) {
  gWfView = WF_LIST;
  if (wifiStaAdd(gWfNewSsid, pass, true)) {
    gWfSel = wifiStaFind(gWfNewSsid);
    appToast(wifiStaConnecting() ? "已保存，连接中" : "已保存", 1200);
  } else {
    appToast("保存失败：已存满 4 个", 1800);
  }
}

static void wfAskPass(int savedIdx) {
  snprintf(gWfNewSsid, sizeof(gWfNewSsid), "%s", wifiStaSsid(savedIdx));
  tiBegin(2, wifiStaPass(savedIdx), wfPassDone, APP_WIFI);
  gApp = APP_TEXTIN;
}

/* 手动 NTP：先画"校时中"再发（DNS+等包最多 3 秒），成功后写 RTC 并重画 */
static void wfSyncNow() {
  if (!wifiStaConnected()) { appToast("先连 WiFi", 1500); return; }
  clearBuf();
  drawLoading("WiFi", "校时中", 0);
  flushDiff();
  bool ok = wifiTimeSync();
  appLog("[ntp] manual %s\n", ok ? "ok" : "fail");
  appToast(ok ? "校时成功" : "校时失败", 1600);
}

static void wfKey(bool zeroS, bool zeroR, bool oneS, bool oneR,
                  bool hashS, bool hashL, bool starS) {
  if (starS) {
    if (gWfView == WF_LIST) { goHome(); return; }   /* 回主页但不断线 */
    gWfView = WF_LIST;
    gWfSel = 0;
    return;
  }

  if (gWfView == WF_LIST) {
    int n = wfRowCount();
    if (zeroS || zeroR) { gWfSel = (gWfSel + n - 1) % n; return; }
    if (oneS  || oneR)  { gWfSel = (gWfSel + 1) % n; return; }
    if (gWfSel == wifiStaCount()) {                 /* 立即校时 */
      if (hashS) wfSyncNow();
      return;
    }
    if (gWfSel > wifiStaCount()) {                  /* 添加 WiFi */
      if (hashS) { wfScanNow(); gWfView = WF_SCAN; }
      return;
    }
    if (hashL) {
      gWfInfoIdx = gWfSel;
      gWfInfoSel = 0;
      gWfView = WF_INFO;
      return;
    }
    if (hashS) {
      int r = wifiStaConnectIndex(gWfSel);
      if (r == 0) appToast("连接中…", 1200);
      else        appToast("射频被占用", 1800);
    }
    return;
  }

  if (gWfView == WF_SCAN) {
    int n = wifiStaScanCount() + 1;
    if (zeroS || zeroR) { gWfSel = (gWfSel + n - 1) % n; return; }
    if (oneS  || oneR)  { gWfSel = (gWfSel + 1) % n; return; }
    if (!hashS) return;
    if (gWfSel >= wifiStaScanCount()) { wfScanNow(); return; }
    const char *ss = wifiStaScanSsid(gWfSel);
    int idx = wifiStaFind(ss);
    if (idx >= 0) {
      if (wifiStaConnectIndex(idx) == 0) appToast("连接中…", 1200);
      gWfView = WF_LIST;
      gWfSel = idx;
      return;
    }
    if (wifiStaScanOpen(gWfSel)) {                  /* 开放网络不用问口令 */
      if (wifiStaAdd(ss, "", true)) { gWfSel = wifiStaFind(ss); gWfView = WF_LIST; appToast("已保存并连接", 1200); }
      else appToast("保存失败：已存满 4 个", 1800);
      return;
    }
    snprintf(gWfNewSsid, sizeof(gWfNewSsid), "%s", ss);
    tiBegin(2, "", wfPassDone, APP_WIFI);
    gApp = APP_TEXTIN;
    return;
  }

  /* WF_INFO：连接 / 改口令 / 删除 / 返回 */
  if (zeroS || zeroR) { gWfInfoSel = (gWfInfoSel + 3) % 4; return; }
  if (oneS  || oneR)  { gWfInfoSel = (gWfInfoSel + 1) % 4; return; }
  if (!hashS) return;
  int i = gWfInfoIdx;
  if (i < 0 || i >= wifiStaCount()) { gWfView = WF_LIST; return; }
  if (gWfInfoSel == 0) {
    if (wifiStaConnectIndex(i) == 0) appToast("连接中…", 1200);
    gWfView = WF_LIST;
    gWfSel = i;
  } else if (gWfInfoSel == 1) {
    wfAskPass(i);
  } else if (gWfInfoSel == 2) {
    wifiStaDel(i);
    appToast("已删除", 1200);
    gWfView = WF_LIST;
    gWfSel = 0;
  } else {
    gWfView = WF_LIST;
  }
}

/* 开机联网后自动更新一次网络课表；失败退避重试两次 */
static uint8_t  gNetTtTries = 0;
static uint32_t gNetTtNext  = 0;

static void netTtAutoStep() {
  if (gNetTtTries >= 3) return;
  if (!wifiStaConnected() || !ttIsRemote()) return;
  if ((int32_t)(millis() - gNetTtNext) < 0) return;
  gNetTtTries++;
  gNetTtNext = millis() + 30000;
  int r = netFetchToFile(ttRemoteUrl(), "/tt_net.tmp");
  if (r > 0) {
    int n = ttLoadFile("/tt_net.tmp");
    appLog("[tt] net %d -> %d\n", r, n);
    if (n >= 0) gNetTtTries = 3;      /* 成功就不再重试 */
  } else {
    appLog("[tt] net fail %d\n", r);
  }
  LittleFS.remove("/tt_net.tmp");
}

static void drawReader() {
  if (gRdView == 2 && rdLoaded()) { drawToc(); return; }
  if (gRdView == 0 || !rdLoaded()) { drawBookList(); return; }

  /* 正文：无标题栏，4 行铺满，底部 1px 进度条。
   * 卷/章标题行反白显示；页首那一行是"焦点"，太宽时先停 1 秒再走马灯。 */
  for (int i = 0; i < RD_LINES; i++) {
    const char *s = rdLine(i);
    int y = i * 15;
    if (!*s) continue;

    if (rdLineLevel(i) == 0) { drawText(0, y, s); continue; }

    fillRect(0, y, SCREEN_W - 1, y + 13);
    drawTextMode(0, y, s, 1, false);
  }
  /* 底部那条 1px 进度条去掉了：位置固定、宽度随进度变化，
   * OLED 长时间停在同一个百分点上会把那条线烧进去。
   * 进度改由书目列表的百分比和目录页标题右侧的百分比显示。 */
}

/* toast 覆盖第 4 行 */
static void drawToast() {
  if (millis() >= gToastUntil) return;
  fillRect(0, ROW3, SCREEN_W - 1, ROW3 + 14);
  int x = (SCREEN_W - textWidthScaled(gToast, 1)) / 2;
  drawTextMode(x > 0 ? x : 0, ROW3, gToast, 1, false);
}


/* ==================== 射频归属（蓝牙 / 网页热点 / STA 三选一） ====================
 * ESP32-C3 只有一套 2.4G 射频，三个功能同时开会互相抢：实测蓝牙搜不到、
 * 广播名乱码、连上也断。所以进任何需要射频的应用前都先做互斥确认，
 * 让用户自己决定"关掉谁、开启谁"。 */
enum { RADIO_FREE = 0, RADIO_BT, RADIO_AP, RADIO_STA };

static int8_t gCfmApp = -1;                 /* 待确认进入的应用，-1 = 没有弹窗 */
static char   gCfmL1[28] = "";
static char   gCfmL2[28] = "";

static uint8_t radioOwner() {
  if (btActive())        return RADIO_BT;
  if (webcfgOn())        return RADIO_AP;
  if (wifiStaRadioOn())  return RADIO_STA;
  return RADIO_FREE;
}

static const char *radioName(uint8_t r) {
  switch (r) {
    case RADIO_BT:  return "蓝牙";
    case RADIO_AP:  return "网页热点";
    case RADIO_STA: return "WiFi";
    default:        return "";
  }
}

/* 这个应用需要哪种射频 */
static uint8_t radioNeed(int id) {
  if (id == APP_BTCONF)   return RADIO_BT;
  if (id == APP_WIFICONF) return RADIO_AP;
  if (id == APP_WIFI)     return RADIO_STA;
  return RADIO_FREE;
}

/* 执行切换：把别人的射频关掉（自己要的那路不动） */
static void radioSwitchFor(int id) {
  uint8_t need = radioNeed(id);
  if (need == RADIO_FREE) return;
  if (need != RADIO_BT  && btActive())       btEnd();
  if (need != RADIO_AP  && webcfgOn())       webcfgEnd();
  if (need != RADIO_STA && wifiStaRadioOn()) wifiStaAbort();
  appLog("[rf] -> %s\n", radioName(need));
}

/* 确认弹窗：三行字 + 底部提示 */
static void drawRadioConfirm() {
  drawTitleBar("切换射频");
  drawCenter(20, gCfmL1);
  drawCenter(36, gCfmL2);
  drawCenter(52, "#确定 *取消");
}

/* ==================== 导航 ==================== */
static void goHome() {
  if (gApp == APP_BTCONF) btEnd();          /* 离开蓝牙页立即关服务 */
  if (gApp == APP_WIFICONF) webcfgEnd();    /* 离开网页页关 AP */
  if (gApp == APP_READER) rdSaveProgress(); /* 离开阅读器先记下读到的位置 */
  if (gApp != APP_HOME) {
    if (appHidden(gApp)) {
      if (gLastApp == gApp) gLastApp = -1;  /* 隐藏应用不算"上次应用" */
    } else {
      gLastApp = gApp;
    }
  }
  gHiddenApp = false;
  gApp = APP_HOME;
  gScr = SCR_APP;
  gLastActivity = millis();
  mqHold();
}
static void enterApp(int id) {
  if (id < 0 || id >= APP_COUNT) return;

  /* 射频互斥：要的射频正被别的功能占着 -> 弹确认，按 # 才真的切 */
  uint8_t need = radioNeed(id);
  if (need != RADIO_FREE) {
    uint8_t own = radioOwner();
    if (own != RADIO_FREE && own != need) {
      snprintf(gCfmL1, sizeof(gCfmL1), "关闭%s", radioName(own));
      snprintf(gCfmL2, sizeof(gCfmL2), "并开启%s？", radioName(need));
      gCfmApp = (int8_t)id;
      gScr = SCR_APP;
      gLastActivity = millis();
      logf("[rf] ask %s->%s\n", radioName(own), radioName(need));
      return;
    }
  }
  radioSwitchFor(id);                 /* 顺序：先把别人的关掉，再开自己的 */

  /* 隐藏应用永远不进"上次应用"，否则主页长按 * 又能回去 */
  gHiddenApp = appHidden(id);
  if (gHiddenApp) {
    if (gLastApp == id) gLastApp = -1;
  } else if (gApp != APP_HOME && gApp != id) {
    gLastApp = gApp;
  }
  gApp = id;
  gScr = SCR_APP;
  gLastActivity = millis();
  logf("[app] %s\n", APP_NAME[id]);
  if (id == APP_BTCONF) btBegin();          /* 进页面异步启动蓝牙 */
  if (id == APP_READER) { gRdView = 0; gRdSel = 0; rdScan(); }  /* 先进书目 */
  if (id == APP_WIFICONF) webcfgBegin();    /* 射频已由 radioSwitchFor 清场 */
  if (id == APP_TEXTIN) tiBegin(0, "", nullptr, APP_HOME);  /* 编号进的空缓冲区 */
  if (id == APP_WIFI) {
    /* 不自动连：进来只是"允许用 WiFi"，具体连哪个由用户按 # 决定 */
    gWfView = WF_LIST;
    gWfSel = 0;
  }
  if (id == APP_SCHEDULE) {                 /* 进课表就落在当前这节上 */
    gSchDay = 0;
    gSchSel = 0;
    schFocusNow();
  }
}

/* ==================== 按键分发 ==================== */
static void handleKeys() {
  if (keyLockPoll()) return;    /* 唤醒后等松手 +200ms 再收按键 */

  /* 息屏：只有长按 0 / 1 能唤醒 */
  if (gScreenOff) {
    /* 息屏只禁用按键输入，RTC / 计时器 / 后台全部照常跑。
     * 但屏幕可以掉线：唤醒前先探一次，坏了就趁这次按键立刻重连，
     * 免得"按了没反应、以为死机"（实际是屏没亮）。 */
    for (int i = 0; i < KEY_N; i++) {
      if (gEvt[i].shortPress || gEvt[i].longPress || gEvt[i].repeat) { oledCheckNow(); break; }
    }
    if (gEvt[KEY_0].longPress || gEvt[KEY_1].longPress) wakeUp(WAKE_KEY);
    return;
  }

  bool any = false;
  for (int i = 0; i < KEY_N; i++)
    if (gEvt[i].shortPress || gEvt[i].longPress || gEvt[i].repeat) { any = true; break; }
  if (any) {
    gLastActivity = millis();
    gUiDirty = true;
    oledCheckNow();          /* 每次按键顺手探一下屏幕还在不在 */
  }

  /* 倒计时闪烁期间，任意键都算"我看见了"，直接停 */
  if (any && flashActive()) { flashStop(); return; }

  bool starS = gEvt[KEY_STAR].shortPress, starL = gEvt[KEY_STAR].longPress;
  bool hashS = gEvt[KEY_HASH].shortPress, hashL = gEvt[KEY_HASH].longPress;
  bool zeroS = gEvt[KEY_0].shortPress,  oneS  = gEvt[KEY_1].shortPress;
  uint16_t zeroR = gEvt[KEY_0].repeat,  oneR  = gEvt[KEY_1].repeat;

  /* ---- 射频切换确认：吃掉所有按键 ---- */
  if (gCfmApp >= 0) {
    if (hashS) {
      int id = gCfmApp;
      gCfmApp = -1;
      enterApp(id);
    } else if (starS || starL) {
      gCfmApp = -1;
      logf("[rf] cancel\n");
    }
    return;
  }

  /* ---- 长按 * ：全局规则 ---- */
  if (starL) {
    if (gScr != SCR_APP) { goHome(); return; }
    if (gApp == APP_HOME) {
      if (gLastApp >= 0 && gLastApp != APP_HOME) enterApp(gLastApp);
      else toast("没有上次应用", 1500);
    } else {
      goHome();
    }
    return;
  }

  /* ---- 长按 # ：主页进 ID 输入 ---- */
  if (hashL && gApp == APP_HOME && gScr == SCR_APP) {
    gScr = SCR_ID;
    gIdLen = 0;
    gIdHidden = false;
    logf("[id] input\n");
    return;
  }

  /* ---- 菜单 ---- */
  if (gScr == SCR_MENU) {
    /* 0/1 上下翻，长按连发（repeat 事件每帧一次），到顶/到底循环 */
    if (zeroS || zeroR) gMenuSel = (gMenuSel + MENU_COUNT - 1) % MENU_COUNT;
    if (oneS  || oneR)  gMenuSel = (gMenuSel + 1) % MENU_COUNT;
    if (hashS) enterApp(gMenuSel);
    if (starS) goHome();
    return;
  }

  /* ---- ID 输入 ---- */
  if (gScr == SCR_ID) {
    bool added = false;
    if (zeroS && gIdLen < ID_MAX_BITS) { gIdBuf[gIdLen++] = '0'; added = true; }
    if (oneS  && gIdLen < ID_MAX_BITS) { gIdBuf[gIdLen++] = '1'; added = true; }
    if (added && !gIdHidden && gIdLen == HID_PREFIX_LEN &&
        !memcmp(gIdBuf, HID_PREFIX, HID_PREFIX_LEN)) {
      /* 前缀刚好输满，转入隐藏模式：后面再输的位一个字都不画 */
      gIdHidden = true;
      logf("[id] hidden\n");
    }

    if (hashS) {
      if (gIdHidden) {
        if (gIdLen <= HID_PREFIX_LEN) { toast(ID_ERR_TEXT, 1500); return; }
        int id = idToHiddenApp(gIdBuf + HID_PREFIX_LEN, gIdLen - HID_PREFIX_LEN);
        logf("[id] hid->%s\n", id >= 0 ? APP_NAME[id] : "无效");
        if (id >= 0) enterApp(id);
        else { gIdHidden = false; goHome(); toast(ID_ERR_TEXT, 1500); }
        return;
      }
      int id = idToApp(gIdBuf, gIdLen);
      logf("[id] %s(%d)->%s\n", gIdLen ? gIdBuf : "(空)", gIdLen,
           id >= 0 ? APP_NAME[id] : "无效");
      if (id >= 0) enterApp(id);
      else { goHome(); toast(ID_ERR_TEXT, 1500); }
      return;
    }
    if (starS) { gIdHidden = false; goHome(); }
    return;
  }

  /* ---- 各应用 ---- */
  switch (gApp) {
    case APP_HOME:
      if (starS) { screenOff(); break; }      /* 主页短按 * = 息屏 */
      if (zeroS || zeroR) contrastStep(-1);   /* 0 键调暗 */
      if (oneS  || oneR)  contrastStep(+1);   /* 1 键调亮 */
      if (hashS) { gScr = SCR_MENU; gMenuSel = 0; }
      break;

    case APP_PRECISE:
      if (starS) goHome();
      break;

    case APP_STOPWATCH:
      if (hashS) swToggle();
      if (starS) swReset();
      break;

    case APP_TIMER: {
      /* 只有暂停时才接受递增，运行中调总量会让剩余时间跳变 */
      if (!gTdRun) {
        uint32_t adds  = (zeroS ? 1 : 0) + zeroR;
        uint32_t addss = (oneS ? 1 : 0) + oneR;
        if (adds)  gTdTotal += adds * 60000UL;
        if (addss) gTdTotal += addss * 1000UL;
        if (gTdTotal > 99UL * 3600000UL) gTdTotal = 99UL * 3600000UL;
      }
      if (hashS) tdToggle();
      if (starS) tdStopClear();
      break;
    }

    case APP_SCHEDULE: {
      /* 0/1 翻课；# 短按换星期（今天→周一…周日），长按回今天；短按 * 回主页 */
      int n = ttDayList(schShowDay(), gDayIdx, TT_MAX);
      if ((zeroS || zeroR) && gSchSel > 0)     gSchSel--;
      if ((oneS  || oneR)  && gSchSel < n - 1) gSchSel++;
      if (hashL) {
        if (ttIsRemote()) {                       /* 网络课表：长按 # 立刻更新 */
          if (!wifiStaConnected()) appToast("先连 WiFi", 1500);
          else {
            int r = netFetchToFile(ttRemoteUrl(), "/tt_net.tmp");
            int n = (r > 0) ? ttLoadFile("/tt_net.tmp") : -1;
            LittleFS.remove("/tt_net.tmp");
            appLog("[tt] manual %d -> %d\n", r, n);
            appToast(n > 0 ? "课表已更新" : "更新失败", 1500);
          }
        } else { gSchDay = 0; gSchSel = 0; schFocusNow(); }
      }
      else if (hashS) { gSchDay = (gSchDay + 1) % 8; gSchSel = 0; schFocusNow(); }
      if (starS) goHome();
      break;
    }

    case APP_READER:
      if (gRdView == 0) {
        /* 书目：0/1 选，短按 # 打开，短按 * 回主页 */
        int n = rdBookCount();
        if ((zeroS || zeroR) && gRdSel > 0)     gRdSel--;
        if ((oneS  || oneR)  && gRdSel < n - 1) gRdSel++;
        if (hashS && n > 0) {
          if (rdOpenIndex(gRdSel)) { gRdView = 1; gTocSel = 0; }
          else appToast("打开失败", 1500);
        }
        if (starS) goHome();
      } else if (gRdView == 2) {
        /* 目录：0/1 长按连续翻，短按 # 跳转，* 回正文 */
        int n = rdTocCount();
        if ((zeroS || zeroR) && gTocSel > 0)     gTocSel--;
        if ((oneS  || oneR)  && gTocSel < n - 1) gTocSel++;
        if (hashS) {
          if (rdGotoToc(gTocSel)) gRdView = 1;
          else appToast("跳转失败", 1500);
        }
        if (starS) gRdView = 1;
      } else {
        /* 正文：0/1 翻页，# 目录，* 回书目 */
        bool turned = oneS || oneR || zeroS || zeroR;
        if (oneS  || oneR)  rdNext();
        if (zeroS || zeroR) rdPrev();
        /* 翻页后复位走马灯：相邻两页首行文字相同时，FNV 一样不会自动复位，
         * 新的一页会接着上一页的滚动偏移画，看起来像"缺字/错位"。 */
        if (turned) mqHold();
        if (hashS) {
          /* 目录是后台分帧扫的，刚开书时可能还没扫到当前位置。这里阻塞补扫
           * （带加载动画），扫到了再定位，避免"显示一个早得多的章节"。 */
          if (!rdTocCovers(rdPos())) {
            clearBuf();
            drawLoading("目录", "整理中", gAnimTick);
            flushDiff();
            rdTocScanTo(rdPos());
          }
          if (rdTocCount() == 0) appToast("无目录", 1200);
          else {
            int sel = rdCurrentTocIndex();
            if (sel < 0) appToast("e:toc_missing", 1500);
            else { gTocSel = sel; gRdView = 2; }
          }
        }
        if (starS) { rdSaveProgress(); gRdView = 0; rdScan(); }
      }
      break;

    case APP_BRIGHT:
      /* 只保留增/减两档操作；主页也保留了 0/1 快捷键 */
      if (zeroS || zeroR) contrastStep(-1);
      if (oneS  || oneR)  contrastStep(+1);
      if (starS) goHome();
      break;

    case APP_TEXTIN:
      /* 长按 0/1 要能连发，否则按住不动看起来就像"屏幕不刷新" */
      if (starS) { gTiBits = 0; gTiNBits = 0; }
      else tiKey((uint8_t)((zeroS ? 1 : 0) + zeroR),
                 (uint8_t)((oneS  ? 1 : 0) + oneR), hashS, false);
      break;

    case APP_WIFI:
      wfKey(zeroS, zeroR, oneS, oneR, hashS, hashL, starS);
      break;

    case APP_WIFICONF:
      /* # 改 SSID、0 改口令（走二进制输入法）；* 重新随机生成 */
      if (hashS) {
        tiBegin(0, webcfgSsid(), [](const char *s) {
          char pw[16];
          snprintf(pw, sizeof(pw), "%s", webcfgPass());
          webcfgEnd();
          webcfgBeginEx(s, pw);
        }, APP_WIFICONF);
        gApp = APP_TEXTIN;
      } else if (zeroS) {
        tiBegin(1, webcfgPass(), [](const char *s) {
          char ss[24];
          snprintf(ss, sizeof(ss), "%s", webcfgSsid());
          webcfgEnd();
          if (strlen(s) < 8) { webcfgBeginEx(ss, nullptr); appToast("口令<8，已开开放", 1500); }
          else               webcfgBeginEx(ss, s);
        }, APP_WIFICONF);
        gApp = APP_TEXTIN;
      } else if (starS) { webcfgEnd(); webcfgBegin(); }
      break;

    case APP_BTCONF:
      /* 短按 * 清配对并重启服务（长按 * 是全局回主页） */
      if (starS) { btClearBonds(); appToast("已清除配对", 1800); }
      break;
  }
}


/* ==================== 命令行 ==================== */
static void printPartitions() {
  logf("---- 分区 ----\r\n");
  esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
  while (it) {
    const esp_partition_t *p = esp_partition_get(it);
    logf("  %-10s @0x%06X %6u KB\r\n", p->label, (unsigned)p->address, (unsigned)(p->size / 1024));
    it = esp_partition_next(it);
  }
  esp_partition_iterator_release(it);
}

static void printInfo() {
  logf("info %s %uMHz fw%uKB heap%u\n", ESP.getChipModel(),
       (unsigned)ESP.getCpuFreqMHz(), (unsigned)(ESP.getSketchSize() / 1024),
       (unsigned)(ESP.getFreeHeap() / 1024));
  logf("oled %s 0x%02X L%d i2cerr%u fail%u\n", gOledOk ? "ok" : "fail", gOledAddr,
       gBrIdx + 1, (unsigned)gI2cErr, (unsigned)gOledFailStreak);
  if (gNowOk)
    logf("rtc %04u-%02u-%02u %02u:%02u:%02u w%d\n", gNow.year, gNow.month, gNow.day,
         gNow.hour, gNow.minute, gNow.second,
         weekdayIso(gNow.year, gNow.month, gNow.day));
  else
    logf("rtc fail\n");
  logf("app %s scr%d %s\n", APP_NAME[gApp], gScr, gScreenOff ? "off" : "on");
  logf("fs %s %u/%uKB\n", gFsOk ? "ok" : "fail",
       (unsigned)((LittleFS.totalBytes() - LittleFS.usedBytes()) / 1024),
       (unsigned)(LittleFS.totalBytes() / 1024));
  logf("font %s %u glyph\n", gFontOk ? "ok" : "fail", (unsigned)WQY14_COUNT);
  logf("tt %d %s\n", ttCount(), ttIsOddWeek() ? "odd" : "even");
  logf("wifi %s bt %s\n", wifiApOn() ? "ap" : "-", btIsConnected() ? "conn" : "-");
}

/* 解析 "YYYY-MM-DD HH:MM:SS"。手写而不用 sscanf：
 * sscanf 会把整个 vfscanf 家族（约 8KB flash）拉进固件。 */
static bool parseDateTime(const char *s, int *y, int *mo, int *d,
                          int *hh, int *mi, int *ss) {
  int v[6], n = 0;
  const char *p = s;
  while (n < 6) {
    while (*p == ' ' || *p == '-' || *p == ':' || *p == '/') p++;
    if (*p < '0' || *p > '9') break;
    int acc = 0;
    while (*p >= '0' && *p <= '9') { acc = acc * 10 + (*p - '0'); p++; }
    v[n++] = acc;
  }
  if (n != 6) return false;
  *y = v[0]; *mo = v[1]; *d = v[2]; *hh = v[3]; *mi = v[4]; *ss = v[5];
  return true;
}

/* 解析 __DATE__("Nov 17 2026") 与 __TIME__("22:58:00")，同样避开 sscanf */
static bool parseBuildDate(int *y, int *mo, int *d, int *hh, int *mi, int *ss) {
  static const char *mon = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char *dt = __DATE__;
  const char *tm = __TIME__;
  char mb[4] = { dt[0], dt[1], dt[2], 0 };
  const char *hit = strstr(mon, mb);
  if (!hit) return false;
  *mo = (int)((hit - mon) / 3) + 1;
  *d  = atoi(dt + 4);
  *y  = atoi(dt + 7);
  *hh = atoi(tm);
  *mi = atoi(tm + 3);
  *ss = atoi(tm + 6);
  return true;
}

static void handleCmd(char *cmd) {
  while (*cmd == ' ') cmd++;
  char *sp = strchr(cmd, ' ');
  if (sp) *sp = 0;
  char *args = sp ? sp + 1 : NULL;

  if (!strcasecmp(cmd, "info")) printInfo();
  else if (!strcasecmp(cmd, "help") || !strcmp(cmd, "?")) {
    logf("help: info|light on/off|contrast 1-5|settime Y-M-D H:M:S|"
         "oled reinit|ntp|verbose|wifi|ls\n");
  }
  else if (!strcasecmp(cmd, "light") && args) {
    if (!strcasecmp(args, "on")) screenWake(); else screenOff();
  }
  else if (!strcasecmp(cmd, "settime") && args) {
    int y, mo, d, hh, mi, ss;
    if (parseDateTime(args, &y, &mo, &d, &hh, &mi, &ss)) {
      RtcTime t; t.year = y; t.month = mo; t.day = d; t.hour = hh; t.minute = mi; t.second = ss;
      logf("[cmd] %s\n", dsWriteTimeRaw(t) ? "写入成功" : "写入失败");
      rtcAnchorNow();
    } else logf("[cmd] settime Y-M-D H:M:S\n");
  }
  else if (!strcasecmp(cmd, "oled")) {
    /* oled          看状态
     * oled reinit   强制重新初始化（排查接触不良时用） */
    if (args && !strcasecmp(args, "reinit")) {
      gOledOk = false;
      bool ok = oledRecover();
      gOledOk = ok;
      logf("[oled] reinit %s 0x%02X\n", ok ? "ok" : "fail", gOledAddr);
    } else {
      logf("oled %s 0x%02X ping%d fail%u i2cerr%u backoff%ums\n",
           gOledOk ? "ok" : "fail", gOledAddr, i2cPing(gOledAddr) ? 1 : 0,
           (unsigned)gOledFailStreak, (unsigned)gI2cErr, (unsigned)gOledBackoffMs);
    }
  }
  else if (!strcasecmp(cmd, "ntp")) {
    /* 和 WiFi 应用里"立即校时"一样：连上才能发 SNTP */
    if (!wifiStaConnected()) logf("[ntp] no wifi\n");
    else logf("[ntp] %s\n", wifiTimeSync() ? "ok" : "fail");
  }
  else if (!strcasecmp(cmd, "wifi")) {
    char st[12];
    int code = wifiStaStateText(st, sizeof(st));
    logf("sta %s(%d) '%s' ip %s rssi%d wl%d\n", st, code,
         wifiStaCurSsid(), wifiStaIp(), wifiStaRssi(), wifiStaLastStatus());
    for (int i = 0; i < wifiStaCount(); i++)
      logf("  %d '%s'\n", i, wifiStaSsid(i));
    if (ttIsRemote()) logf("  tt %s\n", ttRemoteUrl());
  }
  else if (!strcasecmp(cmd, "contrast") && args) {
    int v = (int)strtol(args, NULL, 0);
    if (v >= 1 && v <= BR_N) {
      gBrIdx = v - 1;
      contrastApply();
      contrastSave();
    }
    logf("[cmd] br=L%d %02X\n", gBrIdx + 1, brReg());
  }

  else if (!strcasecmp(cmd, "loglevel") && args) {
    int lv = atoi(args);
    logSetLevel(lv);
    logf("[cmd] log %d\n", gLogLevel);
  }
  else if (!strcasecmp(cmd, "verbose") && args) {
    gVerbose = !strcasecmp(args, "on");
    logf("[cmd] verbose %s\n", gVerbose ? "开" : "关");
  }
  else if (!strcasecmp(cmd, "ls")) {
    if (!gFsOk) { logf("[cmd] fs not mounted\n"); return; }
    File root = LittleFS.open("/");
    File f = root.openNextFile();
    if (!f) logf("[cmd] empty\n");
    while (f) { logf("  %-20s %6u B\r\n", f.path(), (unsigned)f.size()); f = root.openNextFile(); }
  }
  else if (*cmd) logf("[cmd] unknown %s\n", cmd);
}

/* 命令行最长 191 字节：settime 带时间戳、长文件名的 ls 都在这条缓冲里拼 */
static char gCmdBuf[192];
static uint16_t gCmdLen = 0;
static void cmdPoll(Stream &s) {
  while (s.available()) {
    char c = (char)s.read();
    if (c == '\r') continue;
    if (c == '\n') {
      if (gCmdLen) { gCmdBuf[gCmdLen] = 0; handleCmd(gCmdBuf); gCmdLen = 0; }
    } else if (gCmdLen < sizeof(gCmdBuf) - 1) gCmdBuf[gCmdLen++] = c;
  }
}

/* ==================== setup / loop ==================== */
void setup() {
  Serial.begin(115200);
  /* 核心与驱动的 log_x 默认走 UART0；插上 USB 时没人看得到。
   * 打开后改走 USB CDC，配合 build_opt.h 的 CORE_DEBUG_LEVEL=5 才有效。 */
  Serial.setDebugOutput(true);
  Serial0.begin(115200, SERIAL_8N1, -1, TTL_TX_PIN);
  uint32_t tUsb = millis();
  while (!Serial && millis() - tUsb < 1200) delay(10);
  delay(200);

  logf("oled-clock %s\n", __DATE__);

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LED_OFF);
  gLedStopAt = millis() + 3000;
  gLedToggleAt = millis();

  keysInit();
  Wire.begin(OLED_SDA, OLED_SCL, 100000);
  Wire.setClock(gClock);
  Wire.beginTransmission(0x3D);
  if (Wire.endTransmission() == 0) gOledAddr = 0x3D;

  gOledOk = oledInit();
  contrastLoad();
  if (gOledOk) contrastApply();
  logf("[oled] %s 0x%02X L%d=%02X\n", gOledOk ? "ok" : "fail", gOledAddr,
       gBrIdx + 1, brReg());

  fontMount();          /* 字库从 font 分区 mmap，失败的话屏幕会显示方块 */

  /* 时区必须在任何 RTC 读写之前载入，否则手机下发的时间会差几个小时 */
  gTzHour = btCfgGetTz();
  logf("[cfg] tz %+d\n", gTzHour);

  uint8_t st = 0xFF;
  gRtcOk = dsReadRaw(0x0F, &st, 1);
  if (gRtcOk) {
    logf("[rtc] ok 0x%02X\n", st);
    if (st & 0x80) {
      RtcTime t = {0};
      int y = 0, mo = 1, d = 1, hh = 0, mi = 0, ss = 0;
      if (parseBuildDate(&y, &mo, &d, &hh, &mi, &ss)) {
        t.year = y; t.month = mo; t.day = d; t.hour = hh; t.minute = mi; t.second = ss;
        dsWriteTimeRaw(t);
        logf("[rtc] osf, from build\n");
      }
    }
  } else {
    logf("[rtc] no ack\n");
  }
  rtcAnchorNow();

  gFsOk = LittleFS.begin(true, "/littlefs", 10, "spiffs");
  logf("[fs] %s %uKB\n", gFsOk ? "OK" : "失败", gFsOk ? (unsigned)(LittleFS.totalBytes() / 1024) : 0u);
  if (gFsOk) {
    ttBegin();
    logf("[tt] %d %s%s\n", ttCount(), ttIsOddWeek() ? "单周" : "双周",
         ttIsRemote() ? " 网络" : "");
    rdInit();
    wifiStaBegin();                     /* 读 /wifi.json，连不连由主循环决定 */
  }

  gApp = APP_HOME;
  gScr = SCR_APP;
  gLastApp = -1;
  gLastActivity = millis();
  logf("[ready]\n");
}

void loop() {
  uint32_t tLoop = micros();
  static uint32_t lastDraw = 0;
  static bool toastPrev = false;
  static uint8_t homeSec = 255;    /* 主页上一帧画的是哪一秒 */
  static int lastAppDrawn = -1, lastScrDrawn = -1;
  static bool flashWas = false;

  keysPoll();
  if (Serial) cmdPoll(Serial);
  btPoll();
  wifiApPoll();
  webcfgPoll();          /* WebServer 轮询，少调一次就卡住不响应 */
  wifiStaPoll();         /* STA 连接状态机 */
  wifiStaSyncStep();     /* 连上后做一次 SNTP 校时 */
  netTtAutoStep();       /* 网络课表：开机拉一次 */

  uint32_t now = millis();

  /* 开机不再自动联网：射频只有一套，蓝牙/热点/STA 抢起来会互相搞坏。
   * 要联网就手动进 WiFi 应用（见 radioSwitchFor）。 */

  /* 开机指示：闪 3 秒后熄灭 */
  if (gLedStopAt) {
    if ((int32_t)(now - gLedStopAt) >= 0) {
      digitalWrite(LED_PIN, LED_OFF);
      gLedStopAt = 0;
      logf("[led] off\n");
    } else if ((int32_t)(now - gLedToggleAt) >= 0) {
      gLedToggleAt = now + 250;
      gLedPhase = !gLedPhase;
      digitalWrite(LED_PIN, gLedPhase ? LED_ON : LED_OFF);
    }
  }

  /* 时钟：内部用 millis 推进，每 30 秒才密集对一次表（见 rtcService）。
   * 息屏期间完全不碰 I2C，醒来自动补一次。 */
  rtcAdvance(now);
  rtcService(now);
  oledService(now);          /* 屏幕掉线就按退避重连 */
  oledKeepAliveStep(now);    /* 每分钟补一次显示开，防"能 ACK 但不显示" */

  /* 倒计时归零 */
  if (gTdRun && tdRemain() == 0) {
    gTdRun = false;
    gTdTotal = 0;
    wakeLockRelease(WL_TIMER, "倒计时");
    flashStart();
    wakeUp(WAKE_TIMER_DONE);
    logf("[timer] done\n");
  }

  /* 大书目录分帧补扫：每轮最多 6ms，扫完自动停 */
  if (!gScreenOff && gScr == SCR_APP && gApp == APP_READER && rdLoaded() && !rdTocReady())
    rdTocPump(6);

  /* 30 秒无操作自动息屏 */
  /* 持锁时屏幕常亮：计时跑着的时候不该黑屏 */
  if (!gScreenOff && !wakeLockHeld() && now - gLastActivity >= SCREEN_OFF_MS) screenOff();

  if (!gScreenOff) {
    /* toast 出现/消失时强制补画一帧 */
    bool toastNow = (now < gToastUntil);
    if (toastNow != toastPrev) { toastPrev = toastNow; lastDraw = 0; }

    /* 倒计时闪烁：白/黑 250ms 交替 */
    if (gUiDirty) { gUiDirty = false; lastDraw = 0; }   /* 按键后立即补一帧 */

    bool flashing = flashActive();
    if (flashing && (int32_t)(now - gFlashNext) >= 0) {
      gFlashNext  = now + FLASH_STEP;
      gFlashWhite = !gFlashWhite;
    }
    if (flashWas && !flashing) { lastDraw = 0; homeSec = 255; lastAppDrawn = -1; }
    flashWas = flashing;

    /* 走毫秒的页面都要高帧率；局部刷新后单帧 2-3ms，60fps 撑得住 */
    uint32_t interval = 120;
    bool wantFrame = true;

    if (gScr == SCR_APP && gApp == APP_HOME) {
      interval = 60;                                   /* 走马灯 45ms 一步 */
      /* 主页只有三样东西会变：秒数、走马灯、toast。
       * 走马灯静止时不必每秒重画十几次——只在秒数变了才出一帧。 */
      bool secChanged = !gNowOk || gNow.second != homeSec;
      /* !gPrevValid：刚唤醒/刚开机，GDDRAM 里是上一帧，必须整屏重画一次
       * ctxChanged：从菜单/别的应用切回主页，画面上还是旧内容 */
      bool ctxChanged = (gApp != lastAppDrawn || gScr != lastScrDrawn);
      wantFrame = secChanged || gRowBusy || toastNow || toastPrev
                  || !gPrevValid || ctxChanged || flashing;
    }
    if (gScr == SCR_APP && (gApp == APP_PRECISE || gApp == APP_STOPWATCH)) interval = 16;
    if (gScr == SCR_APP && gApp == APP_BTCONF) interval = 30;   /* 加载动画 33fps */
    if (gRowBusy) interval = 60;                                /* 有行在滚：统一 60ms */
    if (wantFrame && now - lastDraw >= interval) {
      lastDraw = now;
      clearBuf();
      if (gCfmApp >= 0) drawRadioConfirm();
      else if (gScr == SCR_MENU)    drawMenu();
      else if (gScr == SCR_ID) drawIdInput();
      else {
        switch (gApp) {
          case APP_HOME:      drawHome(); break;
          case APP_PRECISE:   drawPrecise(); break;
          case APP_STOPWATCH: drawStopwatch(); break;
          case APP_TIMER:     drawTimer(); break;
          case APP_SCHEDULE:  drawSchedule(); break;
          case APP_READER:    drawReader(); break;
          case APP_BTCONF:    drawBtConf(); break;
          case APP_WIFICONF:  drawWifiConf(); break;
          case APP_TEXTIN:    drawTextInput(); break;
          case APP_BRIGHT:    drawBrightness(); break;
          case APP_WIFI:
            if (gWfView == WF_SCAN)      drawWifiScan();
            else if (gWfView == WF_INFO) drawWifiInfo();
            else                         drawWifiList();
            break;
        }
      }
      drawToast();
      if (flashing) memset(gBuf, gFlashWhite ? 0xFF : 0x00, sizeof(gBuf));  /* 整屏盖掉 */
      if (gOledOk) flushDiff();
      if (gScr == SCR_APP && gApp == APP_HOME) homeSec = gNowOk ? gNow.second : 255;
      lastAppDrawn = gApp;
      lastScrDrawn = gScr;

      gAnimTick++;

      if (gVerbose)
        logf("[t] %s %s e%u %ums\n", APP_NAME[gApp], gScreenOff ? "灭" : "亮",
             (unsigned)gI2cErr, (unsigned)gLoopMaxMs);
    }
  }

  handleKeys();
  clearEvents();

  uint32_t dt = (micros() - tLoop) / 1000;
  if (dt > gLoopMaxMs) gLoopMaxMs = dt;

  /* 让出 CPU：以前 loop 全程空转，160MHz 一直满跑，纯白耗电。
   * 这里按状态睡一小觉，空转时进 WFI；息屏后只有按键需要响应，睡得更长。
   * 放在 dt 统计之后，免得把睡眠时间算进"最坏循环耗时"。 */
  delay(gScreenOff ? 8 : 1);
}

