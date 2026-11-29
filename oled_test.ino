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
/* SSD1306 对比度 0x00-0xFF。0xCF 偏亮刺眼，降到 0x7F（手册默认）。
 * 嫌暗就调 0x9F，嫌亮就调 0x5F。 */
#define OLED_CONTRAST 0x7F
#define BR_LEVELS    100    /* 用户档位 0..100，0 最暗 */
#define BR_STEP      2
#define BR_REG_SAVE_MIN 10  /* 寄存器值低于这个数只在本次运行生效，不写 flash */

/* gamma 2.2 查表：0..100 档 -> 寄存器比例 0..1（放大 1000 倍取整）。
 * 用表代替 pow()：省掉 libm 的 pow 实现（约 4.5KB flash），
 * 也避免在中断/绘制路径里做浮点。 */
static const uint16_t gGammaTab[BR_LEVELS + 1] = {
     0,    0,    0,    0,    1,    1,    2,    3,    4,    5,
     6,    8,    9,   11,   13,   15,   18,   20,   23,   26,
    29,   32,   36,   39,   43,   47,   52,   56,   61,   66,
    71,   76,   82,   87,   93,   99,  106,  112,  119,  126,
   133,  141,  148,  156,  164,  173,  181,  190,  199,  208,
   218,  227,  237,  247,  258,  268,  279,  290,  302,  313,
   325,  337,  349,  362,  375,  388,  401,  414,  428,  442,
   456,  471,  485,  500,  516,  531,  547,  563,  579,  595,
   612,  629,  646,  664,  681,  699,  718,  736,  755,  774,
   793,  813,  832,  852,  873,  893,  914,  935,  957,  978,
  1000,
};

static int      gBright       = 72;   /* 用户档位（不是寄存器值） */
static bool     gContrastDirty = false;
static uint32_t gContrastSaveAt = 0;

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
static bool i2cWrite(uint8_t addr, uint8_t ctrl, const uint8_t *d, size_t n) {
  bool ok = true;
  for (size_t off = 0; off < n; off += I2C_CHUNK) {
    size_t m = (n - off < I2C_CHUNK) ? (n - off) : I2C_CHUNK;
    Wire.beginTransmission(addr);
    Wire.write(ctrl);
    Wire.write(d + off, m);
    if (Wire.endTransmission() != 0) { ok = false; gI2cErr++; }
  }
  return ok;
}
static void oledCmd(uint8_t c) { i2cWrite(gOledAddr, 0x00, &c, 1); }

/* 一条 I2C 事务里连续发若干命令字节（SSD1306 的 Co=0 命令可以这样串）。
 * 以前每个命令字节各走一次 beginTransmission/endTransmission，
 * 光设置页/列窗口就要 6 次事务，开销比数据本身还大。 */
static void oledCmdSeq(const uint8_t *c, size_t n) { i2cWrite(gOledAddr, 0x00, c, n); }
static bool gRowBusy = false;    /* 本帧有行在滚（含起滚前的停顿），clearBuf 每帧清零 */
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

static void flush() {                       /* 全屏，用于初始化/清屏 */
  static const uint8_t win[6] = { 0x21, 0x00, 0x7F, 0x22, 0x00, 0x07 };
  oledCmdSeq(win, sizeof(win));
  i2cWrite(gOledAddr, 0x40, gBuf, sizeof(gBuf));
}

/* 局部刷新：只发送和上一帧不同的页段。
 * 全屏一帧 1024 字节，400kHz 下约 24ms，最多 40fps；
 * 精确时钟只有毫秒几位在变，用 diff 后通常只剩 100 字节左右，约 2ms。 */
static uint8_t gPrevBuf[SCREEN_W * SCREEN_H / 8];
static bool    gPrevValid = false;

static void flushDiff() {
  if (!gPrevValid) {
    flush();
    memcpy(gPrevBuf, gBuf, sizeof(gBuf));
    gPrevValid = true;
    return;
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
  if (pMax < 0) return;                    /* 画面没变，什么都不发 */
  int len = xMax - xMin + 1;

  if (len == SCREEN_W) {
    /* 整行宽：把页范围一次设成 pMin..pMax，横向寻址模式会自己从本页末尾
     * 跳到下一页开头，而 gBuf 正好是页优先连续排列 —— 一条命令 + 一次数据流发完。 */
    uint8_t win[6] = { 0x22, (uint8_t)pMin, (uint8_t)pMax,
                       0x21, 0x00, (uint8_t)(SCREEN_W - 1) };
    oledCmdSeq(win, sizeof(win));
    i2cWrite(gOledAddr, 0x40, &gBuf[pMin * SCREEN_W], (size_t)SCREEN_W * (pMax - pMin + 1));
  } else {
    /* 只改了一窄条：每页单独定位（页/列窗口在一条事务里发完），
     * 免得把整页 128 字节都重发一遍。 */
    for (int p = pMin; p <= pMax; p++) {
      uint8_t w[6] = { 0x22, (uint8_t)p, (uint8_t)p,
                       0x21, (uint8_t)xMin, (uint8_t)xMax };
      oledCmdSeq(w, sizeof(w));
      i2cWrite(gOledAddr, 0x40, &gBuf[p * SCREEN_W + xMin], len);
    }
  }
  memcpy(gPrevBuf, gBuf, sizeof(gBuf));
}

static bool oledInit() {
  static const uint8_t seq[] = {
    0xAE, 0xD5, 0x80, 0xA8, 0x3F, 0xD3, 0x00, 0x40,
    0x8D, 0x14, 0x20, 0x00, 0xA1, 0xC8, 0xDA, 0x12,
    0x81, OLED_CONTRAST, 0xD9, 0xF1, 0xDB, 0x40, 0xA4, 0xA6, 0x2E, 0xAF
  };
  if (!i2cWrite(gOledAddr, 0x00, seq, sizeof(seq))) return false;
  clearBuf(); flush();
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
    if (!gFontTinf) { logf("[字库] tinfl 状态分配失败\r\n"); return false; }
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
      logf("[字库] 块 %d 解压失败 st=%d out=%u\r\n", b, (int)st, (unsigned)outLen);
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
    logf("[字库] 找不到 font 分区（分区表或字库没刷）\r\n");
    return false;
  }
  const void *ptr = nullptr;
  esp_err_t err = esp_partition_mmap(p, 0, p->size,
                                     ESP_PARTITION_MMAP_DATA, &ptr, &gFontMap);
  if (err != ESP_OK || ptr == nullptr) {
    logf("[字库] mmap 失败 err=%d\r\n", (int)err);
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
    logf("[字库] 分区内容与固件不匹配（magic=%02X%02X%02X%02X ver=%u 需要 3 tierA=%u/%u total=%u/%u）\r\n",
         h->magic[0], h->magic[1], h->magic[2], h->magic[3], h->ver,
         h->tier_a_count, WQY14_TIER_A, h->total_count, WQY14_COUNT);
    if (h->ver == 2)
      logf("[字库] 这是旧版容器（块表存的是 count），必须刷整包换字库，只刷 app 不够\r\n");
    else
      logf("[字库] 很可能是整包把 font.bin 写到了旧偏移，请重刷 full 镜像\r\n");
    gFontOk = false;
    return false;
  }

  gFontLegacy = (h->ver == 2);
  if (gFontLegacy)
    logf("[字库] 旧版容器（块表存 count），按旧规则兼容读取；部分符号会缺失，请刷整包\r\n");

  gFontHdr  = h;
  gTierA    = (const wqy14_glyph_t *)(base + h->tier_a_off);
  gBlkIdx   = (const wqy14_blk_t *)(base + h->block_idx_off);
  gBlkData  = base + h->data_off;
  gBlkCur   = -1;
  gFontOk   = true;

  logf("[字库] mmap %u KB @0x%06X, tierA %u + tierB %u = %u 字形, %u 块 %u KB\r\n",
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
/* ---------- 屏幕亮度（对比度 0x81） ----------
 * 寄存器 0..255 与人眼感知不是线性的：低端挤在一起，高端又差很多。
 * 所以对外只暴露 0..100 档，按 gamma 2.2 映射到寄存器，
 * 这样低亮度区间每一档都能看出区别（第 1 档约 1，第 10 档约 16）。 */
static uint8_t brightToReg(int lv) {
  if (lv <= 0) return 1;
  if (lv > BR_LEVELS) lv = BR_LEVELS;
  if (lv <= 0)   return 0;
  if (lv >= BR_LEVELS) return 255;
  int v = (255 * gGammaTab[lv] + 500) / 1000;
  if (v < 1) v = 1;
  if (v > 255) v = 255;
  return (uint8_t)v;
}

/* 反向映射，给串口 contrast 命令用 */
static int regToBright(int reg) {
  if (reg <= 0) return 0;
  if (reg > 255) reg = 255;
  /* 反查：从表里找最接近的档位（代替 pow(reg/255, 1/2.2)） */
  int best = 0, bd = 9999;
  for (int i = 0; i <= BR_LEVELS; i++) {
    int d2 = (255 * gGammaTab[i] + 500) / 1000 - (int)reg;
    if (d2 < 0) d2 = -d2;
    if (d2 < bd) { bd = d2; best = i; if (!d2) break; }
  }
  int lv = best;
  if (lv < 0) lv = 0;
  if (lv > BR_LEVELS) lv = BR_LEVELS;
  return lv;
}

static void contrastApply() {
  uint8_t seq[2] = { 0x81, brightToReg(gBright) };   /* 0x81 后面必须紧跟亮度值 */
  oledCmdSeq(seq, sizeof(seq));
}

static void contrastLoad() {
  Preferences p;
  p.begin("cfg", true);
  int v = p.getInt("br", -1);       /* 新键 "br"：用户档位；旧的 "bl" 是寄存器值，不兼容 */
  p.end();
  if (v >= 0 && v <= BR_LEVELS) gBright = v;
}

static void contrastSave() {
  Preferences p;
  p.begin("cfg", false);
  p.putInt("br", gBright);
  p.end();
  gContrastDirty = false;
}

/* 0 键减、1 键加；连按或长按都按步长走 */
static void contrastStep(int dir) {
  int lv = gBright + dir * BR_STEP;
  if (lv < 0) lv = 0;
  if (lv > BR_LEVELS) lv = BR_LEVELS;
  if (lv == gBright) return;
  gBright = lv;
  contrastApply();

  char b[32];
  if (brightToReg(gBright) < BR_REG_SAVE_MIN) {
    /* 寄存器打到 10 以下就是"关了灯看"的临时状态，别存成开机值 ——
     * 否则下次开机几乎黑屏，还会以为设备坏了。松手也不落盘，
     * 重启回到上次寄存器 >= 10 的档位。 */
    gContrastDirty = false;
    snprintf(b, sizeof(b), "亮度 %d%% → 0x%02X（临时，不保存）", gBright, brightToReg(gBright));
  } else {
    gContrastDirty  = true;
    gContrastSaveAt = millis() + 700;   /* 松手 0.7s 后再写，避开连按 */
    snprintf(b, sizeof(b), "亮度 %d%% → 0x%02X", gBright, brightToReg(gBright));
  }
  appToast(b, 900);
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
  if (!dsReadTimeFwd(t)) return false;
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
  APP_READER, APP_BTCONF, APP_SELFTEST, APP_WIFICONF,                /* 隐藏，靠 ID 进 */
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
  "阅读器", "蓝牙配置", "自检", "网页配置"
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

/* 时间缓存：1 Hz 读 RTC，毫秒用 millis 补 */
static RtcTime  gNow;
static bool     gNowOk = false;
static uint32_t gNowMs = 0;
static void rtcTick() {
  RtcTime t;
  if (dsReadTime(t)) { gNow = t; gNowOk = true; gNowMs = millis(); }
  else gNowOk = false;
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
  logf("[按键] 解锁\r\n");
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
    logf("[屏] 隐藏应用随息屏退出\r\n");
  }

  /* 0xAE 直接把像素全关，不需要再往 GDDRAM 写 1024 字节空白；
   * 唤醒时 screenWake() 会置 gPrevValid=false，整屏重画一遍。 */
  clearBuf();
  oledCmd(0xAE);
  logf("[屏] 息屏\r\n");
}
static void screenWake() {
  if (!gScreenOff) return;
  gScreenOff = false;
  oledCmd(0xAF);
  rtcTick();               /* 息屏期间没读 RTC，醒来先对一次 */
  gPrevValid = false;      /* 息屏时屏幕被清空过，唤醒必须整屏重画 */
  keyLock();               /* 唤醒用的长按不能漏进应用 */
  gLastActivity = millis();
  logf("[屏] 唤醒\r\n");
}

static void wakeUp(WakeSource src) {
  if (gScreenOff) {
    screenWake();
    gLastActivity = millis();
    mqHold();                       /* 亮屏后先让滚动条停 1.5 秒 */
    logf("[唤醒] 来源 %s\r\n", WAKE_NAME[src]);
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
    case 6: return APP_SELFTEST;      /* 110 */
    case 7: return APP_SCHEDULE;
    case 8: return APP_WIFICONF;      /* 1000 */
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
  drawCenter(52, b);
}

/* ---------------- 自检（隐藏应用，编号 110） ----------------
 * 五页：设备 / 屏幕 / 时钟 / 字库 / 符号。0、1 翻页，* 回主页。
 * 字库那页会把 FNT2 版本、tier 分布、tierB 解压次数与缺字数都摆出来，
 * 遇到"某个字不显示"先看这里：缺字=没收录，失败=解压坏了，都没涨=显示问题。 */
static int gSelfPage = 0;
#define SELF_PAGES 5

static uint8_t selfRtcStatus() {          /* 0x0F 的 OSF 位：1 表示掉过电 */
  uint8_t st = 0xFF;
  return dsReadRaw(0x0F, &st, 1) ? st : 0xFF;
}

static void selfDevice() {
  char b[40];
  snprintf(b, sizeof(b), "%s %uMHz", ESP.getChipModel(), (unsigned)ESP.getCpuFreqMHz());
  drawText(0, ROW1, b);
  snprintf(b, sizeof(b), "固件 %uKB 堆 %uKB",
           (unsigned)(ESP.getSketchSize() / 1024), (unsigned)(ESP.getFreeHeap() / 1024));
  drawText(0, ROW2, b);
  snprintf(b, sizeof(b), "I2C错 %u 亮 %d%%", (unsigned)gI2cErr, gBright);
  drawText(0, ROW3, b);
}

static void selfScreen() {
  /* 标题下面画 2x2 棋盘：有断线/坏列一眼能看出来 */
  for (int y = ROW1; y < ROW3; y++)
    for (int x = 0; x < SCREEN_W; x++)
      if (((x >> 2) ^ (y >> 2)) & 1) setPixel(x, y, true);
  drawRect(0, ROW1, SCREEN_W - 1, ROW3 - 1);
  drawText(0, ROW3, "棋盘 2x2 看断线");
}

static void selfClock() {
  char b[40];
  if (gNowOk) {
    snprintf(b, sizeof(b), "%04u-%02u-%02u 周%s", gNow.year, gNow.month, gNow.day,
             WEEK_CN[weekdayFromDate(gNow.year, gNow.month, gNow.day)]);
    drawText(0, ROW1, b);
    snprintf(b, sizeof(b), "%02u:%02u:%02u", gNow.hour, gNow.minute, gNow.second);
    drawText(0, ROW2, b);
  } else {
    drawText(0, ROW1, "RTC 读取失败");
    drawText(0, ROW2, "--:--:--");
  }
  uint8_t st = selfRtcStatus();
  snprintf(b, sizeof(b), "RTC %s OSF=%d", st == 0xFF ? "??" : "OK", (st & 0x80) ? 1 : 0);
  drawText(0, ROW3, b);
}

static void selfFont() {
  char b[40];
  if (!gFontOk) {
    drawText(0, ROW1, "字库未加载");
    drawText(0, ROW2, "刷整包换 font");
    return;
  }
  snprintf(b, sizeof(b), "FNT2 v%u %s", (unsigned)gFontHdr->ver,
           gFontLegacy ? "旧版!" : "全CJK");
  drawText(0, ROW1, b);
  snprintf(b, sizeof(b), "A%u B%u %u块",
           (unsigned)gFontHdr->tier_a_count, (unsigned)gFontHdr->tier_b_count,
           (unsigned)gFontHdr->block_count);
  drawText(0, ROW2, b);
  snprintf(b, sizeof(b), "解码%u 失败%u 缺%u",
           (unsigned)gFontBlkLoads, (unsigned)gFontBlkFail, (unsigned)gFontMiss);
  drawText(0, ROW3, b);
}

static const char *SELF_SYMBOLS[] = {
  "—", "…", "“", "”", "‘", "’", "、", "。",
  "，", "！", "？", "：", "；", "（", "）", "《",
  "》", "【", "】", "※", "•", "‰", "±", "×",
};

static void selfSymbols() {
  int n = (int)(sizeof(SELF_SYMBOLS) / sizeof(SELF_SYMBOLS[0]));
  int per = 8;
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < per; c++) {
      int i = r * per + c;
      if (i >= n) break;
      drawText(4 + c * 15, ROW1 + r * 16, SELF_SYMBOLS[i]);
    }
  }
}

static void drawSelfTest() {
  char title[20];
  if (gSelfPage < 0) gSelfPage = 0;
  if (gSelfPage >= SELF_PAGES) gSelfPage = SELF_PAGES - 1;
  snprintf(title, sizeof(title), "自检 %d/%d", gSelfPage + 1, SELF_PAGES);
  drawTitleBar(title);

  switch (gSelfPage) {
    case 0: selfDevice();  break;
    case 1: selfScreen();  break;
    case 2: selfClock();   break;
    case 3: selfFont();    break;
    default: selfSymbols(); break;
  }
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
  if (gApp == APP_BTCONF && id != APP_BTCONF) btEnd();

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
  logf("[界面] -> %s\r\n", APP_NAME[id]);
  if (id == APP_BTCONF) btBegin();          /* 进页面异步启动蓝牙 */
  if (id == APP_READER) { gRdView = 0; gRdSel = 0; rdScan(); }  /* 先进书目 */
  if (id == APP_SELFTEST) gSelfPage = 0;
  if (id == APP_WIFICONF) { btEnd(); webcfgBegin(); }     /* 射频只有一套，先关蓝牙 */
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
    /* 息屏只禁用按键输入，RTC / 计时器 / 后台全部照常跑 */
    if (gEvt[KEY_0].longPress || gEvt[KEY_1].longPress) wakeUp(WAKE_KEY);
    return;
  }

  bool any = false;
  for (int i = 0; i < KEY_N; i++)
    if (gEvt[i].shortPress || gEvt[i].longPress || gEvt[i].repeat) { any = true; break; }
  if (any) gLastActivity = millis();

  /* 倒计时闪烁期间，任意键都算"我看见了"，直接停 */
  if (any && flashActive()) { flashStop(); return; }

  bool starS = gEvt[KEY_STAR].shortPress, starL = gEvt[KEY_STAR].longPress;
  bool hashS = gEvt[KEY_HASH].shortPress, hashL = gEvt[KEY_HASH].longPress;
  bool zeroS = gEvt[KEY_0].shortPress,  oneS  = gEvt[KEY_1].shortPress;
  uint16_t zeroR = gEvt[KEY_0].repeat,  oneR  = gEvt[KEY_1].repeat;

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
    logf("[界面] ID 输入\r\n");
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
      logf("[界面] 隐藏 ID 模式\r\n");
    }

    if (hashS) {
      if (gIdHidden) {
        if (gIdLen <= HID_PREFIX_LEN) { toast(ID_ERR_TEXT, 1500); return; }
        int id = idToHiddenApp(gIdBuf + HID_PREFIX_LEN, gIdLen - HID_PREFIX_LEN);
        logf("[界面] 隐藏 ID -> %s\r\n", id >= 0 ? APP_NAME[id] : "无效");
        if (id >= 0) enterApp(id);
        else { gIdHidden = false; goHome(); toast(ID_ERR_TEXT, 1500); }
        return;
      }
      int id = idToApp(gIdBuf, gIdLen);
      logf("[界面] ID=%s (%d 位) -> %s\r\n", gIdLen ? gIdBuf : "(空)", gIdLen,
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
      if (hashL) { gSchDay = 0; gSchSel = 0; schFocusNow(); }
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
        if (oneS  || oneR)  rdNext();
        if (zeroS || zeroR) rdPrev();
        if (hashS) {
          if (rdTocCount() > 0) {
            gTocSel = rdCurrentTocIndex();   /* 直接定位到正在读的这章 */
            gRdView = 2;
          } else appToast("无目录", 1200);
        }
        if (starS) { rdSaveProgress(); gRdView = 0; rdScan(); }
      }
      break;

    case APP_SELFTEST:
      /* 0/1 翻页，* 回主页（长按 * 是全局回主页） */
      if (zeroS || zeroR) { gSelfPage = (gSelfPage + SELF_PAGES - 1) % SELF_PAGES; }
      if (oneS  || oneR)  { gSelfPage = (gSelfPage + 1) % SELF_PAGES; }
      if (starS) goHome();
      break;

    case APP_WIFICONF:
      /* 短按 *：换一组 SSID/密码并重启热点 */
      if (starS) { webcfgEnd(); webcfgBegin(); }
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
  logf("\r\n========== 运行信息 ==========\r\n");
  logf("芯片    : %s rev%d %u MHz\r\n", ESP.getChipModel(), ESP.getChipRevision(), (unsigned)ESP.getCpuFreqMHz());
  logf("固件    : %u KB / 1024 KB（app0）\r\n", (unsigned)(ESP.getSketchSize() / 1024));
  logf("屏幕    : SSD1306 0x%02X %dx%d  I2C错误 %u\r\n", gOledAddr, SCREEN_W, SCREEN_H, (unsigned)gI2cErr);
  if (gNowOk)
    logf("时钟    : %04u-%02u-%02u %02u:%02u:%02u 周%s\r\n", gNow.year, gNow.month, gNow.day,
         gNow.hour, gNow.minute, gNow.second,
         WEEK_CN[weekdayFromDate(gNow.year, gNow.month, gNow.day)]);
  else
    logf("时钟    : 读取失败\r\n");
  logf("界面    : %s / %s / 屏%s\r\n", APP_NAME[gApp],
       gScr == SCR_MENU ? "菜单" : gScr == SCR_ID ? "ID输入" : "应用",
       gScreenOff ? "灭" : "亮");
  logf("上次应用: %s\r\n", gLastApp >= 0 ? APP_NAME[gLastApp] : "无");
  logf("正计时  : %u ms %s\r\n", (unsigned)swElapsed(), gSwRun ? "运行" : "停");
  logf("倒计时  : 总 %u ms 剩 %u ms %s\r\n", (unsigned)gTdTotal, (unsigned)tdRemain(), gTdRun ? "运行" : "停");
  logf("存储    : %s\r\n", gFsOk ? "已挂载" : "未挂载");
  logf("唤醒锁  : 0x%02X (%s%s)\r\n", (unsigned)gWakeLocks,
       (gWakeLocks & WL_STOPWATCH) ? "正计时 " : "",
       (gWakeLocks & WL_TIMER) ? "倒计时" : "");
  logf("字库    : %s\r\n", gFontOk ? "已 mmap" : "未加载");
  logf("WiFi    : %s%s\r\n", wifiApOn() ? "AP " : "关",
       wifiApOn() ? wifiApIp() : "");
  if (webcfgOn())
    logf("网页配置: http://%s  密码 %s  客户端 %d\r\n",
         webcfgIp(), webcfgPass(), webcfgClients());
  if (gFontOk)
    logf("字库读取: tierB 解压 %u 次，失败 %u，缺字 %u\r\n",
         (unsigned)gFontBlkLoads, (unsigned)gFontBlkFail, (unsigned)gFontMiss);
  logf("课表    : %d 条，本周%s\r\n", ttCount(), ttIsOddWeek() ? "单周" : "双周");
  logf("循环    : 最坏 %u ms\r\n", (unsigned)gLoopMaxMs);
  logf("自由堆  : %u B\r\n", (unsigned)ESP.getFreeHeap());
  printPartitions();
  logf("==============================\r\n\r\n");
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
    logf("\r\n========== 串口命令 ==========\r\n");
    logf("基础\r\n");
    logf("  help | ?                         本帮助\r\n");
    logf("  info                             芯片/屏幕/字库/课表/内存/分区\r\n");
    logf("  light on|off                     强制亮屏 / 息屏\r\n");
    logf("  contrast 0x7F                    对比度 0-255\r\n");
    logf("  settime YYYY-MM-DD HH:MM:SS      写 DS3231（本地时间）\r\n");
    logf("  verbose on|off                   心跳日志（排查卡顿用）\r\n");
    logf("  loglevel 0..5                    核心库日志级别（编译默认 0=关）\r\n");
    logf("  ls                               列 LittleFS 文件\r\n");
    logf("  wifitest [on|off] [ssid] [pass]  起 8.5dBm 的测试 AP（诊断射频）\r\n");
    logf("  wifiscan                         扫周边热点（会先关掉 AP）\r\n");
    logf("==============================\r\n\r\n");
  }
  else if (!strcasecmp(cmd, "light") && args) {
    if (!strcasecmp(args, "on")) screenWake(); else screenOff();
  }
  else if (!strcasecmp(cmd, "settime") && args) {
    int y, mo, d, hh, mi, ss;
    if (parseDateTime(args, &y, &mo, &d, &hh, &mi, &ss)) {
      RtcTime t; t.year = y; t.month = mo; t.day = d; t.hour = hh; t.minute = mi; t.second = ss;
      logf("[命令] %s\r\n", dsWriteTimeRaw(t) ? "写入成功" : "写入失败");
      rtcTick();
    } else logf("[命令] 格式: settime YYYY-MM-DD HH:MM:SS\r\n");
  }
  else if (!strcasecmp(cmd, "contrast") && args) {
    int v = (int)strtol(args, NULL, 0);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    gBright = regToBright(v);
    contrastApply();
    if (v >= BR_REG_SAVE_MIN) contrastSave();
    logf("[命令] 对比度设为 0x%02X\r\n", (unsigned)v);
  }
  else if (!strcasecmp(cmd, "loglevel") && args) {
    int lv = atoi(args);
    logSetLevel(lv);
    logf("[命令] 日志级别 %d（0关 1错 2警告 3信息 4调试 5详细）\r\n", gLogLevel);
  }
  else if (!strcasecmp(cmd, "verbose") && args) {
    gVerbose = !strcasecmp(args, "on");
    logf("[命令] 心跳 %s\r\n", gVerbose ? "开" : "关");
  }
  else if (!strcasecmp(cmd, "wifitest")) {
    if (args && !strcasecmp(args, "off")) {
      wifiApStop();
    } else {
      char ssid[33] = "OLED-TEST";
      char pass[64] = "";
      if (args && *args) {
        char *sp2 = strchr(args, ' ');
        if (sp2) { *sp2 = 0; snprintf(pass, sizeof(pass), "%s", sp2 + 1); }
        snprintf(ssid, sizeof(ssid), "%s", args);
      }
      if (!wifiApStart(ssid, pass, 6))
        logf("[WiFi] 起不来，看上面日志\r\n");
    }
  }
  else if (!strcasecmp(cmd, "wifiscan")) {
    static char buf[1024];
    int n = wifiScan(buf, sizeof(buf));
    logf("[WiFi] 扫描到 %d 个：\r\n%s", n, buf);
  }
  else if (!strcasecmp(cmd, "ls")) {
    if (!gFsOk) { logf("[命令] 未挂载\r\n"); return; }
    File root = LittleFS.open("/");
    File f = root.openNextFile();
    if (!f) logf("[命令] 空\r\n");
    while (f) { logf("  %-20s %6u B\r\n", f.path(), (unsigned)f.size()); f = root.openNextFile(); }
  }
  else if (*cmd) logf("[命令] 未知: %s\r\n", cmd);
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

  logf("\r\n===== 桌面时钟终端 =====\r\n");
  logf("按键 K1=* K2=0 K3=1 K4=#\r\n");
  logf("[调试] CORE_DEBUG_LEVEL=%d（0=关 5=最详细）\r\n", CORE_DEBUG_LEVEL);
  /* Arduino 的 log_x 已由 CORE_DEBUG_LEVEL=5 打开；这里再把 IDF 组件的运行时
   * 过滤阈值放到最低。是否真有输出取决于 sdkconfig 的 LOG_MAXIMUM_LEVEL，
   * 预编译库若在更高级别把它编掉了，这一行不会有额外输出，也无副作用。 */
  /* 默认只留 WARN 及以上：核心库的 I2C 每帧十几条 VERBOSE 日志会把
   * USB CDC 塞满，既慢又看不清自己的输出。需要细查时串口敲
   * loglevel 5 当场放开，不用重新编译。 */
  esp_log_level_set("*", logLevelEnum());

  /* 板载 LED：先熄灭，再由 loop 闪 3 秒 */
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
  contrastLoad();          /* 先读回上次的亮度，再盖掉初始化里的默认值 */
  if (gOledOk) contrastApply();
  logf("[屏幕] %s @0x%02X 亮度 %d%% (0x%02X)\r\n", gOledOk ? "OK" : "失败",
       gOledAddr, gBright, brightToReg(gBright));

  fontMount();          /* 字库从 font 分区 mmap，失败的话屏幕会显示方块 */

  /* 时区必须在任何 RTC 读写之前载入，否则手机下发的时间会差几个小时 */
  gTzHour = btCfgGetTz();
  logf("[配置] 时区 UTC%+d\r\n", gTzHour);

  uint8_t st = 0xFF;
  gRtcOk = dsReadRaw(0x0F, &st, 1);
  if (gRtcOk) {
    logf("[时钟] DS3231 在线 0x%02X\r\n", st);
    if (st & 0x80) {
      RtcTime t = {0};
      int y = 0, mo = 1, d = 1, hh = 0, mi = 0, ss = 0;
      if (parseBuildDate(&y, &mo, &d, &hh, &mi, &ss)) {
        t.year = y; t.month = mo; t.day = d; t.hour = hh; t.minute = mi; t.second = ss;
        dsWriteTimeRaw(t);
        logf("[时钟] OSF 置位，已用编译时间初始化\r\n");
      }
    }
  } else {
    logf("[时钟] DS3231 无应答\r\n");
  }
  rtcTick();

  gFsOk = LittleFS.begin(true, "/littlefs", 10, "spiffs");
  logf("[存储] %s %u KB\r\n", gFsOk ? "OK" : "失败", gFsOk ? (unsigned)(LittleFS.totalBytes() / 1024) : 0u);
  if (gFsOk) {
    ttBegin();
    logf("[课表] %d 条，本周%s\r\n", ttCount(), ttIsOddWeek() ? "单周" : "双周");
    rdInit();
  }

  gApp = APP_HOME;
  gScr = SCR_APP;
  gLastApp = -1;
  gLastActivity = millis();
  logf("[就绪] info 查看详情\r\n\r\n");
}

void loop() {
  uint32_t tLoop = micros();
  static uint32_t lastRtc = 0, lastDraw = 0;
  static bool toastPrev = false;
  static uint8_t homeSec = 255;    /* 主页上一帧画的是哪一秒 */
  static int lastAppDrawn = -1, lastScrDrawn = -1;
  static bool flashWas = false;

  keysPoll();
  if (Serial) cmdPoll(Serial);
  btPoll();
  wifiApPoll();
  webcfgPoll();          /* WebServer 轮询，少调一次就卡住不响应 */

  uint32_t now = millis();

  /* 开机指示：闪 3 秒后熄灭 */
  if (gLedStopAt) {
    if ((int32_t)(now - gLedStopAt) >= 0) {
      digitalWrite(LED_PIN, LED_OFF);
      gLedStopAt = 0;
      logf("[LED] 启动指示结束，熄灭\r\n");
    } else if ((int32_t)(now - gLedToggleAt) >= 0) {
      gLedToggleAt = now + 250;
      gLedPhase = !gLedPhase;
      digitalWrite(LED_PIN, gLedPhase ? LED_ON : LED_OFF);
    }
  }

  if (gContrastDirty && (int32_t)(now - gContrastSaveAt) >= 0) contrastSave();

  /* RTC 只在亮屏时读（1 秒一次，只为让秒数变）；息屏期间一次都不读——
   * 屏幕黑着没人看时间，而计时/课表都以 gNow 为锚点、用 millis 偏移推进，
   * 不依赖轮询频率。唤醒时 screenWake() 会立即补读一次，所以醒来显示的
   * 时间永远是刚读到的，不会用到过期的 gNow。 */
  if (!gScreenOff && now - lastRtc >= 1000) { lastRtc = now; rtcTick(); }

  /* 倒计时归零 */
  if (gTdRun && tdRemain() == 0) {
    gTdRun = false;
    gTdTotal = 0;
    wakeLockRelease(WL_TIMER, "倒计时");
    flashStart();
    wakeUp(WAKE_TIMER_DONE);
    logf("[计时] 倒计时归零，闪屏提示\r\n");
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
      if (gScr == SCR_MENU)    drawMenu();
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
          case APP_SELFTEST:  drawSelfTest(); break;
          case APP_WIFICONF:  drawWifiConf(); break;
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
        logf("[t] %s 屏%s err %u loop %ums\r\n", APP_NAME[gApp], gScreenOff ? "灭" : "亮",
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

