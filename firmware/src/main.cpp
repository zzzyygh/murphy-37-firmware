#include <Arduino.h>
#include <Wire.h>
#include "SD_MMC.h"
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <vector>
#include "sdmmc_cmd.h"
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include "ff.h"
#include "driver/sdmmc_host.h"
#include "esp_vfs_fat.h"
#include <esp_heap_caps.h>
#include "esp_sleep.h"
#include "driver/gpio.h"
#include <lwip/sockets.h>
#include <errno.h>

#include "config.h"
#include "net_read.h"
#include "json_extract.h"
#include "esp_log.h"
#include "epd_ist7163.h"
#include "font.h"
#include "render.h"
#include "ui_bar.h"
#include "ui_list.h"
#include "ui_kb.h"
#include "cache.h"
#include "power.h"
#include "sleep_screen.h"
#include "wifi_setup.h"
#include "sample_text.h"

extern int g_diffMode;
extern int g_samePlane;

#define BL_PIN 48      // 前光: 已由实测确认(blpin 48 点亮)
#define BL_LEDC_CH 6   // LEDC 通道
// ---------------- 状态栏数据源 ----------------
// 电池: 引脚来自逆向资料(freeink-sdk 的 MURPHY_M3 profile: 原厂 analogRead(9))。
// 分压比实测是 1:2(680k/680k, 与原理图一致), 不是它写的 0.33:
// GPIO9 稳定读出 2075mV, ×2 = 4.15V —— 单节锂电的合理值; 按 0.33 反算是 6.29V, 不可能。
// GPIO8 是 EPD BUSY, 千万别再拿去当 ADC。
#define BAT_DIV 0.5f
static int batteryMv() {
  pinMode(9, INPUT);
  int pin = 0;                          // 4 次平均, 免得百分比来回跳
  for (int i = 0; i < 4; i++) { pin += analogReadMilliVolts(9); delay(2); }
  pin /= 4;
  if (pin <= 0 || pin >= 3000) return -1;      // 满量程/无信号 -> 当作读不到
  int mv = (int)(pin / BAT_DIV);
  if (mv < 2500 || mv > 4400) return -1;       // 超出单节锂电合理范围
  return mv;
}
static int readBatteryPct() {
  int mv = batteryMv();
  if (mv < 0) return -1;
  int pct = (mv - 3300) * 100 / (4200 - 3300);
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return pct;
}

// 时间: WiFi 连上后走 NTP
static bool g_ntpTried = false;
static void ensureNtp() {
  if (g_ntpTried) return;
  if (WiFi.status() != WL_CONNECTED) return;
  g_ntpTried = true;
  configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org");
  Serial.println("[ntp] 已发起对时");
}
// 返回 "HH:MM"；未对时时返回空串
static String clockStr() {
  time_t now = time(nullptr);
  if (now < 1700000000) return String();
  struct tm tmv;
  localtime_r(&now, &tmv);
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
  return String(buf);
}

extern int g_touchIntGate;
// legado 服务地址(可运行时设置, 存 NVS; 网段变化不用重烧)
static String g_host = LEGADO_HOST;
static int    g_port = LEGADO_PORT;
static void loadHost();   // 实现在 g_prefs 之后   // 定义在触摸模块里, 串口命令要用
static int g_lightPct = 100;
int epdLightPct() { return g_lightPct; }   // 供 epd 层做刷新期亮度补偿

static int g_lightPct10 = 1000;   // 千分比, 用于 0.1% 级微调

// 前光: LEDC 10 位(1023 级), 用千分比驱动, 这样 0.5% 的差别也调得出来
void applyLightFine(int p10) {
  if (p10 < 0) p10 = 0;
  if (p10 > 1000) p10 = 1000;
  g_lightPct10 = p10;
  g_lightPct = (p10 + 5) / 10;
  ledcWrite(BL_LEDC_CH, (uint32_t)p10 * 1023 / 1000);
}
void applyLight(int pct) { applyLightFine(pct * 10); }
int epdLightPct10() { return g_lightPct10; }

static uint8_t g_fb[EPD_STRIDE * EPD_H];  // 12480 字节单色帧
static FontTables g_ft;        // 正文(按所选字号)
static FontTables g_ftUi;      // 界面(固定 16px, 同一字体)
static String g_book;         // 当前书 bookUrl
static String g_bookTitle;    // 书名(休眠海报用)
static String g_chapter;      // 当前章正文
static std::vector<uint32_t> g_pages;
static int g_chIdx = 0;       // 章节序号(0 起)
static int g_pageIdx = 0;     // 页序号(0 起)
static bool g_haveBook = false;
static bool g_haveText = false;
static bool g_textShown = false;
static int g_turnCount = 0;   // 距上次整屏刷过了几页
static int g_cleanEvery = 15;  // 每 N 页整屏刷一次(0=关); 设置页可改
static bool wifiConnect();  // 前置声明: 命令处理里要用
static Preferences g_prefs;
// 字体/字号(menu 里切, 存 NVS)
static int g_fontIdx = 0;            // 0=汉仪旗黑 1=思源黑体 2=苹方
static const char *kFontNames[] = {"汉仪旗黑", "思源黑体", "苹方", "方舟像素12"};
static const int kSizes[] = {16, 20, 24};
static int g_sizeIdx = 0;            // 指向 kSizes
static int g_wifiIdleMin = 10;           // 空闲多少分钟后关 WiFi; 0 = 常开
static bool g_lightSleepOffForTest = false;   // 供 lsleep 命令测试时跳过 USB 检查
static bool g_ignoreKeyUntilRelease = false;  // 深睡按键唤醒后, 松开之前不产生按键事件
static int g_autoCache = 5;              // 每章读完后自动缓存后续几章; 0 = 关
static int g_sleepMin = 10;
static int g_dlCount = 20;               // 手动下载多少章
static const int kDlOpts[] = {10, 20, 50, 100};              // 空闲多少分钟自动休眠; 0 = 关
static const int kSleepOpts[] = {0, 5, 10, 30};
static const int kIdleOpts[] = {0, 2, 5, 10, 30};
static const int kCacheOpts[] = {0, 3, 5, 10};


static void loadHost() {
  g_prefs.begin("net", true);
  g_host = g_prefs.getString("host", LEGADO_HOST);
  g_port = g_prefs.getInt("port", LEGADO_PORT);
  g_prefs.end();
  Serial.printf("[net] 服务地址 %s:%d\n", g_host.c_str(), g_port);
}
static String g_wifiSsid;
static String g_wifiPass;

// ---------------- 工具 ----------------
static String urlEncode(const String &s) {
  static const char *hex = "0123456789ABCDEF";
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')  // 注意: '%' 必须照常编码(双重编码), 否则服务端还原出的 URI 不匹配
      o += (char)c;
    else {
      o += '%';
      o += hex[c >> 4];
      o += hex[c & 0xF];
    }
  }
  return o;
}

static void logHeap(const char *tag) {
  // 只报总量看不出问题: 连续几十轮取章后堆总量还有 35KB, 但 TCP 建连 1ms 就失败。
  // 建连要一小块连续内存, 碎片化到没有 2KB 连续块时就是这种表现, 所以必须报最大连续块。
  size_t f = ESP.getFreeHeap();
  size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  Serial.printf("[%s] heap=%u max=%u frag=%u%% psram=%u\n", tag, (unsigned)f, (unsigned)big,
                f ? (unsigned)(100 - big * 100 / f) : 0, (unsigned)ESP.getFreePsram());
}

// 还能创建几个 socket: 建连失败有两种完全不同的原因(内存不足 / 槽位用光),
// errno=23(ENFILE) 就是槽位用光 —— 谁没 close 必须靠这个数前后差值抓出来。
static int sockFree() {
  int n = 0;
  for (; n < 200; n++) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) break;
    close(fd);
  }
  return n;
}

// ---- 网络故障现场 ----
// "连不上"有好几种完全不同的原因(堆不够 / 最大连续块不够 / socket 槽位用光 / 服务器拒绝),
// 从外面轮询是抓不到的 —— 必须失败那一刻由设备自己把现场打出来。
static int g_netFailStreak = 0;

// 卡死的时候我不在串口边上, 现场必须落到 flash 里, 重启后用 netlog 读回来。
// 只记故障, 不记正常请求 —— NVS 有擦写寿命, 不能每条都写。
static void diagLog(const char *what, int code) {
  Preferences p;
  if (!p.begin("diag", false)) return;
  int n = p.getInt("n", 0);
  char key[8], v[110];
  snprintf(key, sizeof(key), "e%d", n % 8);
  snprintf(v, sizeof(v), "#%d %lus %s code=%d errno=%d free=%u max=%u sock=%d", n,
           (unsigned long)(millis() / 1000), what, code, errno, (unsigned)ESP.getFreeHeap(),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), sockFree());
  p.putString(key, v);
  p.putInt("n", n + 1);
  p.end();
  Serial.printf("[diag] 落盘: %s\n", v);
}
static void netDiag(const char *why, int code) {
  Serial.printf("[net] 现场 %s: code=%d errno=%d free=%u max=%u socket=%d 连续失败=%d\n", why,
                code, errno, (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), sockFree(),
                g_netFailStreak);
}
// 整机重启能把网络恢复, 说明重建 lwIP 栈就够了 —— 那就别让用户去拔电:
// 连续两次建连失败就地重连 WiFi(走的是同一条重建路径)。
static void netMarkFail(const char *why, int code) {
  netDiag(why, code);
  diagLog(why, code);
  if (++g_netFailStreak < 2) return;
  Serial.printf("[net] 连续 %d 次建连失败, 重连 WiFi 自愈\n", g_netFailStreak);
  WiFi.disconnect();
  delay(300);
  WiFi.reconnect();
  g_netFailStreak = 0;
}
static void netMarkOk() { g_netFailStreak = 0; }

// ---------------- 每本书的阅读进度 ----------------
// 空间很小: 每本 = URL 的 32 位哈希(4) + 章(2) + 页(2) = 8 字节。
// 100 本也就 800 字节, 不再限制 10 本; 满了按"最久没读"循环覆盖。
#define MAX_PROG 100
struct ProgEntry { uint32_t hash; int16_t ch; int16_t pg; };
static ProgEntry g_prog[MAX_PROG];
static int g_progN = 0;

static void progLoad() {
  uint8_t buf[2 + MAX_PROG * 8];
  g_prefs.begin("prog", true);
  size_t n = g_prefs.getBytes("tbl", buf, sizeof(buf));
  g_prefs.end();
  g_progN = 0;
  if (n >= 2) {
    int cnt = buf[0] | (buf[1] << 8);
    if (cnt > MAX_PROG) cnt = MAX_PROG;
    for (int i = 0; i < cnt && (size_t)(2 + i * 8) <= n; i++) {
      memcpy(&g_prog[i].hash, buf + 2 + i * 8, 4);
      memcpy(&g_prog[i].ch, buf + 2 + i * 8 + 4, 2);
      memcpy(&g_prog[i].pg, buf + 2 + i * 8 + 6, 2);
    }
    g_progN = cnt;
  }
  Serial.printf("[prog] 已存 %d 本书的进度(%u 字节)\n", g_progN, (unsigned)n);
}

static void progPersist() {
  uint8_t buf[2 + MAX_PROG * 8];
  buf[0] = (uint8_t)(g_progN & 0xFF);
  buf[1] = (uint8_t)(g_progN >> 8);
  for (int i = 0; i < g_progN; i++) {
    memcpy(buf + 2 + i * 8, &g_prog[i].hash, 4);
    memcpy(buf + 2 + i * 8 + 4, &g_prog[i].ch, 2);
    memcpy(buf + 2 + i * 8 + 6, &g_prog[i].pg, 2);
  }
  g_prefs.begin("prog", false);
  g_prefs.putBytes("tbl", buf, 2 + g_progN * 8);
  g_prefs.end();
}

static bool progGet(const String &url, int *ch, int *pg) {
  if (!url.length()) return false;
  uint32_t h = cacheBookHash(url);
  for (int i = 0; i < g_progN; i++) {
    if (g_prog[i].hash == h) {
      if (ch) *ch = g_prog[i].ch;
      if (pg) *pg = g_prog[i].pg;
      return true;
    }
  }
  return false;
}

static void progSave() {
  if (!g_book.length()) return;
  uint32_t h = cacheBookHash(g_book);
  int idx = -1;
  for (int i = 0; i < g_progN; i++)
    if (g_prog[i].hash == h) idx = i;
  ProgEntry e;
  e.hash = h;
  e.ch = (int16_t)g_chIdx;
  e.pg = (int16_t)g_pageIdx;
  if (idx < 0) {
    if (g_progN < MAX_PROG) g_progN++;
    idx = g_progN - 1;                       // 满了: 顶掉最后一条(最久没读)
  }
  for (int i = idx; i > 0; i--) g_prog[i] = g_prog[i - 1];
  g_prog[0] = e;
  progPersist();
}

// ---------------- 持久化 ----------------
static void saveState() {
  g_prefs.begin("reader", false);
  g_prefs.putString("book", g_book);
  g_prefs.putInt("ch", g_chIdx);
  g_prefs.putInt("pg", g_pageIdx);
  g_prefs.end();
  progSave();                       // 同时按书写一份, 换书回来能接着读
  Serial.printf("[nvs] 保存 ch=%d pg=%d\n", g_chIdx, g_pageIdx);
}

// 字号/行距持久化(菜单里改的, 下次开机沿用)
static void saveFontPrefs() {
  g_prefs.begin("reader", false);
  g_prefs.putInt("ffont", g_fontIdx);
  g_prefs.putInt("fsizeidx", g_sizeIdx);
  g_prefs.putInt("lex", g_lineExtra);
  g_prefs.putInt("clean2", g_cleanEvery);
  g_prefs.putInt("wifiidle", g_wifiIdleMin);
  g_prefs.putInt("autocache", g_autoCache);
  g_prefs.putInt("sleepmin", g_sleepMin);
  g_prefs.putInt("dlcount", g_dlCount);
  g_prefs.end();
  Serial.printf("[nvs] 保存字体 %d 字号 %dpx 行距 %dpx\n", g_fontIdx, kSizes[g_sizeIdx], g_lineExtra);
}

// ---- 多网络凭据: NVS 里存 n / s0..s5 / p0..p5 / cur, 最多 6 个 ----
#define MAX_WIFI 6
static String g_wSsid[MAX_WIFI], g_wPass[MAX_WIFI];
static String g_wHost[MAX_WIFI];      // 每个 WiFi 各自配一个阅读服务地址
static bool g_wForceDirect = false;   // 刚保存/刚选中的网络: 直连它, 不按信号强弱挑别的
static int g_wPort[MAX_WIFI];
static int g_wCount = 0, g_wCur = -1;

static void loadWifi() {
  g_prefs.begin("wifi", true);
  g_wCount = g_prefs.getInt("n", 0);
  if (g_wCount < 0) g_wCount = 0;
  if (g_wCount > MAX_WIFI) g_wCount = MAX_WIFI;
  for (int i = 0; i < g_wCount; i++) {
    g_wSsid[i] = g_prefs.getString(("s" + String(i)).c_str(), "");
    g_wPass[i] = g_prefs.getString(("p" + String(i)).c_str(), "");
    g_wHost[i] = g_prefs.getString(("h" + String(i)).c_str(), "");
    g_wPort[i] = g_prefs.getInt(("pt" + String(i)).c_str(), 0);
  }
  g_wCur = g_prefs.getInt("cur", -1);
  // 兼容旧固件的单条凭据
  if (g_wCount == 0) {
    String s = g_prefs.getString("ssid", "");
    String pw = g_prefs.getString("pass", "");
    if (s.length()) { g_wSsid[0] = s; g_wPass[0] = pw; g_wCount = 1; g_wCur = 0; }
  }
  g_prefs.end();
  if (g_wCur >= g_wCount) g_wCur = g_wCount ? 0 : -1;
  if (g_wCur < 0 && g_wCount) g_wCur = 0;
  g_wifiSsid = g_wCount ? g_wSsid[g_wCur] : String("");
  g_wifiPass = g_wCount ? g_wPass[g_wCur] : String("");
  Serial.printf("[wifi] 已存 %d 个网络, 当前 #%d=%s\n", g_wCount, g_wCur, g_wifiSsid.c_str());
  for (int i = 0; i < g_wCount; i++)
    Serial.printf("[wifi]   #%d %-16s %s%s\n", i, g_wSsid[i].c_str(),
                  g_wHost[i].length() ? (g_wHost[i] + ":" + String(g_wPort[i])).c_str() : "(未配地址)",
                  i == g_wCur ? "  <-当前" : "");
}

// 把当前选中的阅读服务地址记到"当前 WiFi"名下
static void wifiApplyHost(int i);

static void wifiBindHost(const String &host, int port) {
  if (g_wCur < 0 || g_wCur >= g_wCount) return;
  g_wHost[g_wCur] = host;
  g_wPort[g_wCur] = port;
  g_prefs.begin("wifi", false);
  g_prefs.putString(("h" + String(g_wCur)).c_str(), host);
  g_prefs.putInt(("pt" + String(g_wCur)).c_str(), port);
  g_prefs.end();
  Serial.printf("[wifi] 已把 %s:%d 绑定到网络 %s\n", host.c_str(), port, g_wSsid[g_wCur].c_str());
}

static void saveWifi(const String &ssid, const String &pass) {
  if (!ssid.length()) return;
  int idx = -1;
  for (int i = 0; i < g_wCount; i++)
    if (g_wSsid[i] == ssid) idx = i;
  if (idx < 0) {
    if (g_wCount < MAX_WIFI) idx = g_wCount++;
    else {  // 满了: 顶掉列表里最靠前的那个
      idx = 0;
      Serial.printf("[wifi] 列表已满, 顶掉 %s\n", g_wSsid[0].c_str());
    }
  }
  g_wSsid[idx] = ssid;
  g_wPass[idx] = pass;
  g_wCur = idx;
  g_prefs.begin("wifi", false);
  g_prefs.putInt("n", g_wCount);
  for (int i = 0; i < g_wCount; i++) {
    g_prefs.putString(("s" + String(i)).c_str(), g_wSsid[i]);
    g_prefs.putString(("p" + String(i)).c_str(), g_wPass[i]);
    g_prefs.putString(("h" + String(i)).c_str(), g_wHost[i]);
    g_prefs.putInt(("pt" + String(i)).c_str(), g_wPort[i]);
  }
  g_prefs.putInt("cur", g_wCur);
  g_prefs.end();
  g_wifiSsid = ssid;
  g_wifiPass = pass;
  Serial.printf("[wifi] 已保存 #%d ssid=%s (共 %d 个)\n", idx, ssid.c_str(), g_wCount);
}

static void loadState() {
  progLoad();
  g_prefs.begin("reader", true);
  g_book = g_prefs.getString("book", DEFAULT_BOOK_URL);
  g_chIdx = g_prefs.getInt("ch", 0);
  progGet(g_book, &g_chIdx, &g_pageIdx);
  // 开机的阅读位置也要登记进缓存窗口, 否则旧章不会被淘汰
  cacheTouch(cacheBookHash(g_book), g_chIdx);
  g_pageIdx = g_prefs.getInt("pg", 0);
  g_fontIdx = g_prefs.getInt("ffont", 0);          // 出厂默认: 汉仪旗黑
  g_sizeIdx = g_prefs.getInt("fsizeidx", 2);      // 出厂默认: 24px
  g_lineExtra = g_prefs.getInt("lex", 2);         // 出厂默认: 行距 2px
  g_cleanEvery = g_prefs.getInt("clean2", 15);
  g_wifiIdleMin = g_prefs.getInt("wifiidle", 10);
  g_autoCache = g_prefs.getInt("autocache", 5);
  g_sleepMin = g_prefs.getInt("sleepmin", 10);
  g_dlCount = g_prefs.getInt("dlcount", 20);
  g_prefs.end();
  if (g_fontIdx < 0 || g_fontIdx > 3) g_fontIdx = 0;
  if (g_sizeIdx < 0 || g_sizeIdx > 2) g_sizeIdx = 0;
  if (g_lineExtra < 0) g_lineExtra = 0;
  g_haveBook = g_book.length() > 0;
  Serial.printf("[nvs] 载入 book=%s ch=%d pg=%d 字体=%d 字号=%d 行距=%d\n",
                g_book.c_str(), g_chIdx, g_pageIdx, g_fontIdx, kSizes[g_sizeIdx], g_lineExtra);
  loadHost();
}

// ---------------- 取正文 ----------------
// 书架 JSON 可能超过 64KB 被截断, 不做完整解析; 字段值前后允许空格(服务端是 "bookUrl": "..." 形式)
struct BookRef { String name; String url; int32_t durCh = -1; int32_t durPos = 0; String durTitle; };
// 服务端给的"当前章标题", 仅当目录还没解析到这一章时兜底用
static String g_srvTitle;
static int g_srvTitleFor = -1;
// 从 key 处取出其后的整数值(跳过空白、冒号)
static long jsonInt(const String &p, int at) {
  int i = at;
  while (i < (int)p.length() &&
         (p[i] == ' ' || p[i] == ':' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n' || p[i] == '"'))
    i++;
  bool neg = false;
  if (i < (int)p.length() && p[i] == '-') { neg = true; i++; }
  long v = 0;
  while (i < (int)p.length() && p[i] >= '0' && p[i] <= '9') { v = v * 10 + (p[i] - '0'); i++; }
  return neg ? -v : v;
}

// 从 key 处取出其后的字符串值(跳过空白、冒号、引号)
static String jsonStr(const String &p, int at) {
  int i = at;                                        // at 指向 key 结尾引号之后(通常是 ':')
  while (i < (int)p.length() && (p[i] == ' ' || p[i] == ':' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n')) i++;
  if (i >= (int)p.length() || p[i] != '"') return String();
  i++;
  // 值里可能带 \" 转义(legado 的 data: base64 bookUrl 就有), 必须按转义扫描,
  // 否则会截到第一个内层引号, 拼出一个用不了的 URL。
  String out;
  while (i < (int)p.length()) {
    char c = p[i];
    if (c == '\\' && i + 1 < (int)p.length()) { out += p[i + 1]; i += 2; continue; }
    if (c == '"') return out;
    out += c;
    i++;
  }
  return String();                                   // 没找到收尾引号 = 数据被截断
}
static std::vector<BookRef> scanShelf(const String &p, int limit) {
  std::vector<BookRef> out;
  int pos = 0;
  while ((int)out.size() < limit) {
    int b = p.indexOf("\"bookUrl\"", pos);
    if (b < 0) break;
    BookRef r;
    r.url = jsonStr(p, b + 9);
    int nextBook = p.indexOf("\"bookUrl\"", b + 9);
    int nb = p.indexOf("\"name\"", b + 9);
    if (nb >= 0 && (nextBook < 0 || nb < nextBook)) r.name = jsonStr(p, nb + 6);
    if (!r.url.length()) break;
    if (!r.name.length()) r.name = String("(无名)");
    out.push_back(r);
    pos = b + 9;
  }
  return out;
}

// ---------------- 界面状态 / 页面绘制 ----------------
// 四个界面: 阅读 / 菜单 / 书架 / 目录。所有页面都先清帧、再画状态栏、再画内容、最后 present()
enum { SCR_READ = 0, SCR_MENU, SCR_SHELF, SCR_TOC, SCR_SET, SCR_AP, SCR_GUIDE, SCR_KB };
static int g_scr = SCR_READ;
static bool g_forceFull = false;   // 从菜单/列表回阅读时整屏刷一次, 清残影
static int g_menuSel = 0;

// 三种列表的行高(绘制/命中共用)
static const int SHELF_ROW_H = 40;
static const int TOC_ROW_H   = 26;
static const int MENU_ROW_H  = 36;
static const int SET_ROW_H   = 24;   // 设置页项多, 行高压缩

static void memGuard(const char *why);   // 定义在后面(用到 g_tocBlob/g_shelfList)
static std::vector<BookRef> g_shelfList;   // 书架缓存(菜单"书架" / shelf 命令填)
static int g_shelfPage = 0, g_shelfN = 0, g_shelfSel = -1;

// ---- 设置页 / 网络 ----
static int g_setSel = 0, g_setN = 0;
static int g_guideStep = 0;
// 屏幕键盘(设备本地配网/改服务地址用, 不依赖手机)
enum { KB_SSID = 0, KB_PASS, KB_HOST, KB_PORT };
static int g_kbWhat = KB_SSID;
static int g_kbPage = 0;
static bool g_kbFromGuide = false;
static bool g_apFromGuide = false;
static bool g_kbMasked = false;
static char g_kbBuf[64];
static int g_kbLen = 0;
#define KB_MAX (int)sizeof(g_kbBuf) - 1
static bool g_needGuide = false;
static int g_apSel = -1, g_apN = 0;
#define AP_MAX 12
static char g_apSsid[AP_MAX][33];
static int  g_apRssi[AP_MAX];
static bool g_apEnc[AP_MAX];
static int  g_svcState = -1;      // -1 未探测, 0 离线, 1 在线
static bool g_wifiOff = false;
static bool g_wifiAlwaysOn = false;
static int g_lightBeforeSleep = -1;      // 设置: 常开
static uint32_t g_wifiIdleDeadline = 0;  // 超过这个时刻没网络动作就关射频

// 章节标题存成一个 blob, 每项以 '\0' 结尾 -> 偏移即可直接当 C 串用, 省一个 String 对象/章
static String g_tocBlob;
static std::vector<uint32_t> g_tocOff;
static int g_tocPage = 0, g_tocN = 0, g_tocSel = -1;
static bool g_tocEndHint = false;   // 翻过最后一页时给个提示
static String g_curTitle;           // 当前章标题(目录释放后底栏仍要显示)
static int g_curTitleFor = -1;

static bool loadChapter(int idx);
static void showCurrentPage();
static void drawMessage(const char *line1, const char *line2);
static void drawShelf();
static void drawToc();
static void relayout();
static String cleanText(const String &in);
static bool applyFont();
static void wifiEnsure();
static void cacheQueueFrom(int startIdx, int count);
static void cachePrefetchTick();
static void downloadRange(int count);
static void powerEnterSleep();
static void wakeUp();
static void drawMenu(int hl);
static void drawSet();
static void drawGuide();
static void drawKb();
static void kbOpen(int what, const char *initial);
static void kbKey(int x, int y);
static void guideConfirm();
static void guideBack();
static void drawAp();
static void probeService();
static void setAct(int idx);
static void apAct(int idx);
static void menuAct(int idx);
static void showBusy(const char *title, const char *msg);
static void enterReading();
static void confirmSel();
static void goBack();
static void stepScreen(int dir);
static void turnPage(int dir);
static void jumpChapter(int dir);
// 目录懒加载的前向声明(实现在取正文之前)
static void tocPump(int need, uint32_t budgetMs);
static bool tocEnter(int wantPage);
static void tocClose();
static bool g_tocDone;

// 菜单固定 16px 行高、16px 步长, 命中按同一套步长算 -> 改字号不会让菜单点错行
static const char *kMenuItems[] = {"目录", "书架", "下载", "设置", "亮度 -", "亮度 +", "返回"};
static const char *kSetItems[] = {"WiFi", "WiFi 开关", "扫描网络", "手机配网", "阅读服务",
                                  "字体", "字号", "行距", "全刷",
                                  "WiFi 空闲", "自动缓存", "自动休眠", "下载章数", "返回"};
static const int kCleanOpts[] = {0, 10, 15, 20};
#define SET_ITEMS ((int)(sizeof(kSetItems) / sizeof(kSetItems[0])))
#define MENU_ITEMS ((int)(sizeof(kMenuItems) / sizeof(kMenuItems[0])))
static String g_menuMsg = "菜单";   // 顶部标题: 显示上一步执行结果

// ---- 上下两条栏的职责分开: 顶栏 = 系统(时间/电量), 底栏 = 阅读(章/页码) ----
static void uiTopRender() {
  String t = clockStr();
  uiBarDraw(g_ftUi, g_fb, t.c_str(), "", "");

  // 电量只画图标:16px 点阵的数字在这块屏上不好看, 而且电压反推本来就不准。
  // 电量低就补一个感叹号, 起警示作用。
  int pct = readBatteryPct();
  const int iconRight = EPD_W - 8 - 2;          // 留 2px 给正极凸起
  uiBatteryDraw(g_fb, pct, iconRight, UI_BAR_TEXT_Y + 3);   // 与 16px 文字垂直居中对齐(16-10)/2
  // WiFi 状态: 关=不画, 未连=空心柱, 已连=按信号画 1~4 格
  int lvl = -1;
  if (!g_wifiOff) {
    if (WiFi.status() == WL_CONNECTED) {
      int r = WiFi.RSSI();
      lvl = (r > -55) ? 4 : (r > -65) ? 3 : (r > -75) ? 2 : 1;
    } else lvl = 0;
  }
  uiWifiDraw(g_fb, lvl, iconRight - 26 - 6, UI_BAR_TEXT_Y + 2);
  if (pct >= 0 && pct <= 15) drawText(g_ftUi, g_fb, iconRight - 20 - 6, UI_BAR_TEXT_Y, "!");
}

// 底栏: left=章/区间, mid=居中(一般不用), right=页码
static void uiFooterRender(const char *left, const char *right) {
  uiFooterDraw(g_ftUi, g_fb, left ? left : "", nullptr, right ? right : "");
}

// 把 g_fb 送到面板: 差分快刷优先, 失败回落全刷
static bool g_wakeNoClean = false;   // 刚唤醒: 跳过深清, 只整刷一次

static void present(bool noDeepForce = false) {
  int bits = 0;
  for (int i = 0; i < EPD_STRIDE * EPD_H; i++) bits += __builtin_popcount(g_fb[i]);
  // 键盘页: 每次改一个字就整屏刷会卡一下, 体验很割裂 —— 这里禁用全刷和周期深清
  const bool kbMode = (g_scr == SCR_KB);
  bool wantFull = !kbMode && (g_forceFull || (g_cleanEvery > 0 && g_turnCount >= g_cleanEvery));
  Serial.printf("[show] 黑像素=%d%s\n", bits, wantFull ? " (整屏刷)" : "");
  if (!wantFull && g_partialMode && epdDisplayPartial(g_fb)) {
    g_turnCount++;
  } else {
    // 目录页翻页不要"黑→白"深清, 会一直在闪; 中间的"请稍候"画面更不该深清 ——
    // 它下一秒就被正文覆盖, 深清纯属白等(实测每次取章多花 1.5 秒, 用户以为卡住了)
    const bool noDeep = (g_scr == SCR_TOC) || noDeepForce;
    if (g_cleanEvery > 0 && !g_wakeNoClean && !noDeep) {   // 周期性清残影: 黑/白各刷一遍再画内容
      Serial.println("[show] 深清: 黑 -> 白 -> 内容");
      epdClear(EPD_BLACK);
      epdClear(EPD_WHITE);
    } else if (g_wakeNoClean) {
      Serial.println("[show] 唤醒: 只整刷一次(不深清)");
      g_wakeNoClean = false;
    }
    epdDisplay(g_fb);
    g_textShown = true;
    g_forceFull = false;
    g_turnCount = 0;          // 整刷过了, 计数归零
  }
}

// 网络取数会卡几秒, 必须先给个"在干活"的画面, 否则用户以为死机了
static void showBusy(const char *title, const char *msg) {
  memset(g_fb, 0, sizeof(g_fb));
  uiTopRender();
  uiBandDraw(g_ftUi, g_fb, title, "请稍候");
  int y = (EPD_H - 16) / 2;
  uiCenterText(g_ftUi, g_fb, y, msg);
  Serial.printf("[busy] %s / %s\n", title, msg);
  present(true);          // 中间态不深清: 马上被覆盖, 深清只是白等
}

static void openShelfIdx(int i) {
  if (i < 0 || i >= (int)g_shelfList.size()) return;
  g_book = g_shelfList[i].url;
  g_bookTitle = g_shelfList[i].name;
  g_haveBook = g_book.length() > 0;
  int savedCh = 0, savedPg = 0;
  bool had = progGet(g_book, &savedCh, &savedPg);
  bool fromServer = false;
  if (!had && g_shelfList[i].durCh >= 0) {
    // 本机第一次打开这本: 用服务端(手机 legado)的进度, 之后以本机为准
    savedCh = g_shelfList[i].durCh;
    savedPg = -1;                      // -1 = 用字符偏移另算页
    fromServer = true;
    g_srvTitle = g_shelfList[i].durTitle;
    g_srvTitleFor = savedCh;
  }
  g_chIdx = (had || fromServer) ? savedCh : 0;
  g_pageIdx = (had && savedPg > 0) ? savedPg : 0;
  Serial.printf("[shelf] 打开 %d: %s (进度 ch=%d pg=%d%s)\n", i, g_shelfList[i].name.c_str(),
                g_chIdx, g_pageIdx, had ? "" : (fromServer ? " 来自服务端" : " 新书"));
  g_scr = SCR_READ; g_forceFull = true;
  if (loadChapter(g_chIdx)) {
    if (fromServer && g_shelfList[i].durPos > 0) {
      // 服务端存的是章内字符偏移, 映射到我们的页(每页起点就是字符偏移)
      int pg = 0;
      for (int k = 0; k < (int)g_pages.size(); k++) {
        if ((int)g_pages[k] <= g_shelfList[i].durPos) pg = k;
        else break;
      }
      g_pageIdx = pg;
      Serial.printf("[prog] 服务端偏移 %d -> 第 %d 页\n", (int)g_shelfList[i].durPos, pg + 1);
    }
    showCurrentPage();
    saveState();
  }
  else drawMessage("取章失败", "检查手机 legado 服务");
}

static void drawShelf() {
  int per = uiListRows(SHELF_ROW_H);
  int total = (int)g_shelfList.size();
  int pages = (total + per - 1) / per;
  if (pages < 1) pages = 1;
  if (g_shelfPage >= pages) g_shelfPage = pages - 1;
  if (g_shelfPage < 0) g_shelfPage = 0;
  int n = total - g_shelfPage * per;
  if (n > per) n = per;
  if (n < 0) n = 0;
  g_shelfN = n;
  static const char *items[16];
  for (int i = 0; i < n; i++) items[i] = g_shelfList[g_shelfPage * per + i].name.c_str();
  String meta = String(g_shelfPage + 1) + "/" + String(pages);
  int local = g_shelfSel - g_shelfPage * per;
  if (g_shelfSel < 0 || local < 0 || local >= n) local = -1;
  memset(g_fb, 0, sizeof(g_fb));
  uiTopRender();
  uiFooterRender("", meta.c_str());
  UiListSpec sp = {"书架", nullptr, items, nullptr, n, SHELF_ROW_H, 30,
                   g_shelfPage * per, local};
  uiListDraw(g_ftUi, g_fb, sp);
  Serial.printf("[shelf] 第 %d/%d 页, 本页 %d 本 (共 %d)\n", g_shelfPage + 1, pages, n, total);
  present();
}

static void drawToc() {
  int per = uiListRows(TOC_ROW_H);
  int need = (g_tocPage + 1) * per + 2;
  // 需要更多章节时先给加载画面, 否则续读的 1~3 秒看着像卡死
  if (!g_tocDone && (int)g_tocOff.size() < need) showBusy("目录", "正在加载更多章节...");
  tocPump(need, 3000);                        // 翻到哪页才读到哪页
  int total = (int)g_tocOff.size();
  if (total == 0) { drawMessage("目录为空", "换一本书试试"); return; }
  int pages = (total + per - 1) / per;
  if (g_tocPage >= pages) g_tocPage = pages - 1;   // 读到头就退到最后一页
  if (g_tocPage < 0) g_tocPage = 0;
  int n = total - g_tocPage * per;
  if (n > per) n = per;
  g_tocN = n;
  static const char *items[24];
  const char *blob = g_tocBlob.c_str();
  for (int i = 0; i < n; i++) items[i] = blob + g_tocOff[g_tocPage * per + i];
  String meta = String(g_tocPage * per + 1) + "-" + String(g_tocPage * per + n);
  int local = g_tocSel - g_tocPage * per;
  if (g_tocSel < 0 || local < 0 || local >= n) local = -1;
  memset(g_fb, 0, sizeof(g_fb));
  uiTopRender();
  uiFooterRender("", meta.c_str());
  UiListSpec sp = {g_tocEndHint ? "目录 · 已到最后一页" : "目录", nullptr, items, nullptr, n,
                   TOC_ROW_H, 30, g_tocPage * per, local};
  uiListDraw(g_ftUi, g_fb, sp);
  Serial.printf("[toc] 第 %d/%d 页, 本页 %d 章, 已读 %d 章%s\n",
                g_tocPage + 1, pages, n, total, g_tocDone ? " (已到末尾)" : "");
  present();
}

// 读完 HTTP 响应体(兼容 chunked: getString 在流式响应下可能读到 0)
// cap: 最多读多少字节后停止。书架 JSON 实测 611KB, 整份读进 String 会打爆堆,
// 取前 cap 字节已足够拿到几十本书(条目在响应里按顺序出现)。
// 实现见 net_read.h: 与主机仿真共用同一份源码, 免得测的是另一份"看起来等价"的代码

// ---------------- 书架 / 目录 取数 ----------------
// 流式解析书架: 609KB 全过一遍, 但内存只留"书名+URL"(233 本约 23KB)
static bool fetchShelf(int limit) {
  memGuard("取书架前");
  wifiEnsure();
  if (WiFi.status() != WL_CONNECTED) { Serial.println("[shelf] WiFi 未连接"); return false; }
  if (!g_host.length()) {
    drawMessage("本网络未设服务地址", "设置 → 阅读服务 里填手机 IP");
    return false;
  }
  showBusy("书架", "正在获取书架...");
  String url = String("http://") + g_host + ":" + String(g_port) + "/getBookshelf";
  Serial.printf("[shelf] GET %s\n", url.c_str());
  HTTPClient http;
  http.setConnectTimeout(2500);
  http.setTimeout(6000);   // 原来 15s: 服务一不理, 界面就冻十几秒
  if (!http.begin(url)) { http.end(); Serial.println("[shelf] begin 失败"); return false; }
  int code = http.GET();
  Serial.printf("[shelf] HTTP %d\n", code);
  if (code == -1) {                       // 连不上: 关掉再试一次(手机端有时瞬时拒绝)
    http.end();
    delay(300);
    if (!http.begin(url)) { http.end(); return false; }
    code = http.GET();
    Serial.printf("[shelf] 重试 HTTP %d\n", code);
  }
  if (code != 200) {
    http.end();
    netMarkFail("书架", code);
    drawMessage("书架加载失败", (String("HTTP ") + code + " 检查阅读服务地址").c_str());
    return false;
  }

  WiFiClient *st = http.getStreamPtr();
  String win;
  win.reserve(4096);
  g_shelfList.clear();
  const int shelfCap = (ESP.getFreeHeap() < 55000) ? 8 : limit;   // 方案二: 紧张时只留第一页
  if (shelfCap != limit)
    Serial.printf("[shelf] 内存偏低(%u), 只保留前 %d 本\n", (unsigned)ESP.getFreeHeap(), shelfCap);
  uint32_t t0 = millis(), hardEnd = t0 + 20000;
  int total = 0;
  while ((int32_t)(hardEnd - millis()) > 0 && (int)g_shelfList.size() < shelfCap) {
    int avail = st->available();
    if (avail > 0) {
      char buf[512];
      size_t n = st->read((uint8_t *)buf, avail > (int)sizeof(buf) ? sizeof(buf) : (size_t)avail);
      win.concat(buf, n);
      total += n;
      // 抽 "bookUrl" 与其后的 "name"
      for (;;) {
        int b = win.indexOf("\"bookUrl\"");
        if (b < 0) { if (win.length() > 600) win.remove(0, win.length() - 600); break; }
        int nb = win.indexOf("\"name\"", b);
        int nextB = win.indexOf("\"bookUrl\"", b + 9);
        if (nb < 0 || (nextB >= 0 && nb > nextB)) { win.remove(0, b); break; }  // name 还没到
        String u = jsonStr(win, b + 9);
        String nm = jsonStr(win, nb + 6);
        if (!u.length() || !nm.length()) { win.remove(0, b); break; }           // 值没收全
        BookRef r;
        r.url = u;
        r.name = nm;
        // 服务端进度字段在这本书的对象里, 且排在 name 之前
        int dt = win.indexOf("\"durChapterTitle\"", b);
        if (dt >= 0 && (nextB < 0 || dt < nextB)) r.durTitle = jsonStr(win, dt + 17);
        int di = win.indexOf("\"durChapterIndex\"", b);
        int dp = win.indexOf("\"durChapterPos\"", b);
        if (di >= 0 && (nextB < 0 || di < nextB)) r.durCh = (int32_t)jsonInt(win, di + 17);
        if (dp >= 0 && (nextB < 0 || dp < nextB)) r.durPos = (int32_t)jsonInt(win, dp + 15);
        g_shelfList.push_back(r);
        win.remove(0, nb + 6 + nm.length() + 1);
        if ((int)g_shelfList.size() >= limit) break;
      }
    } else if (!st->connected()) break;
    else delay(0);
  }
  http.end();
  netMarkOk();
  Serial.printf("[shelf] 流式读完 %d 字节, 共 %d 本, 用 %lums\n",
                total, (int)g_shelfList.size(), (unsigned long)(millis() - t0));
  return !g_shelfList.empty();
}

// 目录懒加载: 章节列表很大(64KB+, 上千章), 一次读完既慢又占内存。
// 这里保持一个未读完的 HTTP 流, 只读到"当前页够用"为止; 翻页时再续读。
static bool g_tocOpen = false;     // 流还开着
static String g_tocWin;            // 还没解析完的尾部(上限 8KB)
static HTTPClient g_tocHttp;
static WiFiClient g_tocClient;   // 外部 client: 生命周期自己管, 不交给 HTTPClient 内部 new/delete

static void tocClose() {
  uint32_t before = ESP.getFreeHeap();
  if (g_tocOpen) { g_tocHttp.end(); g_tocClient.stop(); g_tocOpen = false; }
  g_tocDone = true;
  g_tocWin = "";
  // 745 章的目录缓存约 40KB, 离开目录必须还回去, 否则取书架/取章会因堆不足失败
  if (g_tocBlob.length() > 4096) {
    Serial.printf("[toc] 释放目录缓存 %u 字节\n", (unsigned)g_tocBlob.length());
    g_tocBlob = String();
    g_tocOff.clear();
    std::vector<uint32_t>().swap(g_tocOff);
  }
  // 收了多少必须打出来: "以为还回去"和"真的还回去"是两件事, 对不上就说明还有别的地方在占
  int32_t got = (int32_t)ESP.getFreeHeap() - (int32_t)before;
  if ((int32_t)before != (int32_t)ESP.getFreeHeap())
    Serial.printf("[toc] 关闭: %u -> %u (%+ld)\n", (unsigned)before,
                  (unsigned)ESP.getFreeHeap(), (long)got);
  Serial.printf("[sock] 目录流关闭后剩余 %d\n", sockFree());
}

static bool tocOpenStream();
static void tocPump(int need, uint32_t budgetMs);
static bool g_tocWanted = false;   // 需要在后台把目录补到当前章

// 取某一章的标题(从目录缓存里读); 目录还没加载到这一章就返回空
static String chapterTitleOf(int idx) {
  if (idx < 0 || idx >= (int)g_tocOff.size() || g_tocBlob.length() == 0) return String();
  const char *p = g_tocBlob.c_str() + g_tocOff[idx];
  return String(p);
}

// 章节名常常自带"第N章", 而列表左边已经有序号了, 去掉重复前缀更干净
static String stripChapterNo(const String &t) {
  if (!t.startsWith("第")) return t;
  int i = 3;                              // "第" = 3 字节
  int d0 = i;
  while (i < (int)t.length() && t[i] >= '0' && t[i] <= '9') i++;
  if (i == d0) return t;                  // "第一次..." 这种不是编号
  String cls = t.substring(i, i + 3);
  if (cls != "章" && cls != "节" && cls != "回" && cls != "话") return t;
  String rest = t.substring(i + 3);
  while (rest.length() && (rest.startsWith(" ") || rest.startsWith("　") ||
                           rest.startsWith(":") || rest.startsWith("：")))
    rest = rest.substring(rest.startsWith("　") ? 3 : (rest.startsWith("：") ? 3 : 1));
  return rest.length() >= 3 ? rest : t;    // 全是编号就别去掉了
}

// 从窗口里抽出 "title" 值追加到 blob; 返回本次新增章数
static int tocExtract() {
  int added = 0;
  for (;;) {
    int b = g_tocWin.indexOf("\"title\"");
    if (b < 0) {
      if (g_tocWin.length() > 512) g_tocWin.remove(0, g_tocWin.length() - 512);
      break;
    }
    int q = b + 7;
    while (q < (int)g_tocWin.length() &&
           (g_tocWin[q] == ' ' || g_tocWin[q] == ':' || g_tocWin[q] == '\t')) q++;
    if (q >= (int)g_tocWin.length()) { g_tocWin.remove(0, b); break; }   // 等更多数据
    if (g_tocWin[q] != '"') { g_tocWin.remove(0, q + 1); continue; }    // 不是字符串值
    // 找收尾引号(跳过 \" 转义); 没找到说明值还没收全
    int i = q + 1, closeAt = -1;
    while (i < (int)g_tocWin.length()) {
      char c = g_tocWin[i];
      if (c == '\\') { i += 2; continue; }
      if (c == '"') { closeAt = i; break; }
      i++;
    }
    if (closeAt < 0) { g_tocWin.remove(0, b); break; }
    String t = jsonStr(g_tocWin, b + 7);
    String one;
    for (size_t k = 0; k < t.length(); k++) {
      char c = t[k];
      one += (c == '\n' || c == '\r') ? ' ' : c;
    }
    if (!one.length()) one = String("(无标题)");
    one = stripChapterNo(one);
    g_tocOff.push_back(g_tocBlob.length());
    g_tocBlob += one.c_str();
    g_tocBlob += '\0';
    g_tocWin.remove(0, closeAt + 1);
    added++;
  }
  return added;
}

// 打开章节列表流(只发请求, 不读正文)
static bool tocOpenStream() {
  if (g_tocOpen) return true;
  if (!g_haveBook) { Serial.println("[toc] 还没有书, 用 book <序号> 选一本"); return false; }
  if (WiFi.status() != WL_CONNECTED) { Serial.println("[toc] WiFi 未连接"); return false; }
  memGuard("取目录前");
  if (!g_host.length()) {
    Serial.println("[toc] 本网络还没有设置阅读服务地址");
    return false;
  }
  String url = String("http://") + g_host + ":" + String(g_port) +
               "/getChapterList?url=" + urlEncode(g_book);
  Serial.printf("[toc] GET %s\n", url.c_str());
  g_tocHttp.setConnectTimeout(2500);
  g_tocHttp.setTimeout(6000);
  // 同上: begin 失败也必须 end(), 不然每次目录拉取失败都漏一个 socket
  g_tocClient.stop();          // 上一次的残留连接先关掉, 别复用
  if (!g_tocHttp.begin(g_tocClient, url)) {
    g_tocHttp.end();
    Serial.println("[toc] begin 失败");
    return false;
  }
  int code = g_tocHttp.GET();
  Serial.printf("[toc] HTTP %d\n", code);
  if (code != 200) {
    g_tocHttp.end();
    diagLog("目录流打开失败", code);
    // 同一个原因: 手机端常把刚建的连接重置掉, 换一条新连接立刻就好
    if (code == -1 || code == -4 || code == -5 || code == -11) {
      delay(300);
      g_tocClient.stop();
      if (g_tocHttp.begin(g_tocClient, url)) {
        code = g_tocHttp.GET();
        Serial.printf("[toc] 重试 HTTP %d\n", code);
        if (code == 200) {
          g_tocOpen = true;
          g_tocDone = false;
          return true;
        }
      }
      g_tocHttp.end();
    }
    return false;
  }
  g_tocOpen = true;
  g_tocDone = false;
  Serial.printf("[sock] 目录流打开后剩余 %d\n", sockFree());
  return true;
}

// 续读, 直到已解析的章数 >= need 或超时/读到头
static void tocPump(int need, uint32_t budgetMs) {
  if (!g_tocOpen) return;
  if (g_tocDone || (int)g_tocOff.size() >= need) return;
  WiFiClient *st = g_tocHttp.getStreamPtr();
  uint32_t t0 = millis();
  uint32_t last = millis();
  while ((int)g_tocOff.size() < need && millis() - t0 < budgetMs) {
    int avail = st->available();
    if (avail > 0) {
      // 批量读+concat: 原来逐字节 += , 每 8KB 窗口要 realloc 十几次, 是堆碎片的主要来源之一
      char rbuf[1024];
      int take = avail > (int)sizeof(rbuf) ? (int)sizeof(rbuf) : avail;
      int n = st->read((uint8_t *)rbuf, take);
      if (n > 0) g_tocWin.concat(rbuf, n);
      last = millis();
      tocExtract();
      if (g_tocWin.length() > 8192) g_tocWin.remove(0, g_tocWin.length() - 4096);
    } else if (!st->connected()) {
      g_tocDone = true;
      Serial.printf("[toc] 流结束, 共 %u 章\n", (unsigned)g_tocOff.size());
      break;
    } else if (millis() - last > 4000) {
      g_tocDone = true;               // 4s 没新数据, 当作结束
      break;
    } else {
      delay(2);
    }
  }
  if ((int)g_tocOff.size() < need && millis() - t0 >= budgetMs) return;   // 本页先这样, 下次再读
}


static bool tocEnter(int wantPage) {
  int per = uiListRows(TOC_ROW_H);
  int need = (wantPage + 1) * per + 2;
  // 之前那一次可能中途断了(流被关掉/超时), 只解析到几十章就标记完成;
  // 用户现在明确要目录, 章数不够就重开一次流, 否则会一直卡在旧的那一小段
  if (!g_tocOpen || (g_tocDone && (int)g_tocOff.size() < need)) {
    if (g_tocDone && g_tocOff.size())
      Serial.printf("[toc] 上次只到 %u 章, 重开目录流\n", (unsigned)g_tocOff.size());
    tocClose();
    g_tocBlob = "";
    g_tocOff.clear();
    g_tocPage = 0;
    if (!tocOpenStream()) return false;
    g_tocDone = false;                    // tocClose 会置 true, 这里要恢复
  }
  tocPump(need, 6000);
  Serial.printf("[toc] 当前 %u 章 (需要 %d), done=%d\n", (unsigned)g_tocOff.size(), need,
                (int)g_tocDone);
  return !g_tocOff.empty();
}

// ---- 内存兜底 ----
// ESP32 连上 WiFi 本身要吃掉约 54KB(驱动+lwIP), 剩下的大头是目录缓存/书架/JSON 峰值。
// 低于阈值就先把"可重建"的缓存释放掉, 别等到 malloc 失败(表现就是连不上/解析失败)。
#define MEM_LOW 45000
static void memGuard(const char *why) {
  uint32_t h = ESP.getFreeHeap();
  if (h >= MEM_LOW) return;
  Serial.printf("[mem] %s: 空闲 %u 低于 %d, 释放缓存\n", why, (unsigned)h, MEM_LOW);
  if (g_tocBlob.length() > 1024) {
    g_tocBlob = String();
    g_tocOff.clear();
    std::vector<uint32_t>().swap(g_tocOff);
  }
  if (g_shelfList.capacity() > 8) {
    g_shelfList.clear();
    g_shelfList.shrink_to_fit();
  }
  Serial.printf("[mem] 释放后 %u\n", (unsigned)ESP.getFreeHeap());
}

// ---- 后台任务取 HTTP ----
// 新章节要等 legado 回源抓取, 可能几秒; 阻塞式 GET 会把 loop 完全占住, 触摸采样也停,
// 表现就是"点按没反应, 几秒后才动"。放到另一个核的 FreeRTOS 任务里跑, 主循环继续轮询输入。
static volatile bool g_ftRunning = false;
static volatile uint32_t g_ftStartMs = 0;
static int g_ftCode = 0;
static String g_ftUrl, g_ftBody;

static String g_ftText;      // 章节正文(流式解析直接写这里)
static String g_ftErr;       // 失败原因

static void fetchTask(void *arg) {
  // 用外部 client: HTTPClient 自己 new 的 WiFiClient 在 end() 里删不干净,
  // 每章漏 ~1.7KB(正好是一个接收缓冲的大小), 几十章就把堆吃掉一半。
  // 这里 client 在栈上, 生命周期由我们控制, 每轮都显式 stop()。
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(2500);
  http.setTimeout(8000);
  int code = 0;
  g_ftErr = "";                 // 别把上一轮的失败原因留在日志里(上次 -1 却打印 NoMemory)
  for (int attempt = 0; attempt < 2; attempt++) {
    // begin 失败时 HTTPClient 内部已经 new 了 WiFiClient 却不 delete,
    // 必须自己 end() 收掉 —— 否则手机端每重置一次连接就泄漏一个 socket,
    // 用一阵子后 lwip_socket 返回 ENFILE(23), 所有请求全失败, 只能重启。
    if (!http.begin(client, g_ftUrl)) { http.end(); client.stop(); code = -1; break; }
    code = http.GET();
    if (code == 200) {
      // 别直接从 getStream() 反序列化: 那是原始 socket, 没有长度边界。
      // 响应被截断或服务器 keep-alive 时不 EOF, 解析器就一直读下去 ——
      // 实测任务卡死不返回, g_ftRunning 永远 true, 之后每次取章都报"上次任务未结束",
      // 界面彻底没数据, 只能拔电。改成先按硬超时(最多 12s)读进缓冲, 再在内存里解析。
      // 直接写进复用的 g_ftBody: 每章新分配/释放一块 8KB 会把堆切碎
      readAllBodyCore(g_ftBody, http.getStreamPtr(), 48 * 1024,
                      []() -> uint32_t { return millis(); }, []() { delay(1); }, 8000, 12000,
                      http.getSize());
      // 不再用 ArduinoJson: 解析 11KB 的 JSON 需要一块 >=11KB 连续内存,
      // 长跑之后堆里最大只有 8KB 的洞, 于是每章都 NoMemory。见 json_extract.h。
      if (!g_ftBody.length()) {
        g_ftErr = "空响应/读取超时";
        code = -2;
      } else {
        bool isOk = false;
        g_ftText = "";                 // 只清长度, 容量复用
        g_ftErr = "";
        int jr = jeParseChapter(g_ftBody.c_str(), (int)g_ftBody.length(), &isOk, g_ftText, g_ftErr);
        if (!isOk) {
          code = -3;
          g_ftErr = String("服务端: ") + (g_ftErr.length() ? g_ftErr : String("返回失败"));
        } else if (jr == JE_NO_DATA) {
          code = -4;
          g_ftErr = "data 不是文本(可能是图片章节)";
        } else {
          g_ftErr = "";
        }
      }
      g_ftBody = "";                // 只清长度, 容量留给下一章(别写 String())
      http.end();
      client.stop();
      break;
    }
    http.end();
    client.stop();
    // 可重试: -1 连接被拒 / -4 没连上 / -5 连接被重置(ECONNRESET, 实测很常见) /
    // -11 读超时。这些多半是手机端或 AP 把连接掐了, 换一条新连接通常就通。
    // 只有"服务端明确回了错误码"和"JSON 错误"才不该重试。
    const bool canRetry = (code == -1 || code == -4 || code == -5 || code == -11);
    if (!canRetry) break;
    Serial.printf("[net] 连接异常(%d), 重试一次\n", code);
    diagLog("取章连接异常重试", code);
    delay(300);
  }
  g_ftCode = code;
  g_ftRunning = false;          // 最后置标志
  vTaskDelete(nullptr);
}

// 等任务完成期间持续采样输入, 界面不会假死
static bool httpGetAsync(const String &url, String *body, int *code) {
  memGuard("取数前");
  // 上一次的任务如果还卡着, 绝不能再叠一个新的(以前就是这么把堆吃光的)。
  // 这段必须在 g_ftRunning = true 之前: 放到后面就永远在判定"自己还没结束"。
  if (g_ftRunning && g_ftStartMs && millis() - g_ftStartMs > 40000) {
    // 超过 40s 还没结束 = 任务已经死了(栈溢出/异常), 标志位不会自己归位。
    // 不清掉就永久卡在"上次任务未结束", 只能重启设备。
    Serial.println("[net] 上次任务 40s 未结束, 判定僵死并清标志");
    diagLog("任务僵死强制清除", 0);
    g_ftRunning = false;
  }
  if (g_ftRunning) {
    uint32_t w = millis();
    while (g_ftRunning && millis() - w < 3000) {
      if (g_epdPump) g_epdPump();
      delay(5);
    }
    if (g_ftRunning) {
      Serial.println("[net] 上一次取数还在跑, 放弃本次(不叠任务)");
      diagLog("上次任务未结束", -1);
      return false;
    }
  }
  g_ftUrl = url;
  g_ftBody = "";                       // 只清内容, 保留容量(下面按需 reserve)
  g_ftBody.reserve(12288);
  g_ftCode = 0;
  g_ftStartMs = millis();
  g_ftRunning = true;
  // 16KB 栈: 8KB 装不下"读缓冲 + 手工解析"这条路, 栈一溢出任务就悄悄没了,
  // g_ftRunning 永远停在 true, 之后每次取章都报"上次任务未结束"(实测就是这样全线失败)。
  // 12KB: 8KB 装不下"读缓冲 + 手工解析"这条路(栈溢出后任务悄悄消失),
  // 16KB 又要不到连续块(实测 max 只有 16372, 差 12 字节起不来) —— 取中间值。
  if (xTaskCreatePinnedToCore(fetchTask, "fetch", 12288, nullptr, 1, nullptr, 0) != pdPASS) {
    g_ftRunning = false;
    // 别静默失败: 以前这里只打印一行, 界面显示"取章超时", 完全误导。
    g_ftErr = "任务创建失败(内存不足)";
    Serial.printf("[net] 起不了取数任务 heap=%u max=%u\n", (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    diagLog("取数任务创建失败", -1);
    return false;
  }
  uint32_t t0 = millis();
  // 必须等任务自己结束: HTTP 自身有 8s 超时兜底。中途放弃会让任务飘在后台,
  // 下一次再起一个新任务 -> 任务越堆越多, 堆内存被吃光(实测只剩 22KB, 整机连不上网)。
  // 但"永远等"就是死锁: 实测出现过主循环卡在这里, 串口和按键全无响应, 只能拔电。
  // 所以给一个上限, 到点就放弃这一次并留下现场, 界面照常能响应。
  while (g_ftRunning) {
    if (g_epdPump) g_epdPump();        // 关键: 等待期间触摸/按键照常入队
    delay(5);
    if (millis() - t0 > 25000) {
      Serial.println("[net] 取数任务 25s 仍未结束, 放弃等待(任务还在后台)");
      diagLog("取数25s未结束", 0);
      return false;
    }
  }
  *code = g_ftCode;
  // 直接让调用方用这块复用缓冲, 不再整份复制一份(少一次 10KB 分配)
  if (body) body->clear();
  Serial.printf("[net] 后台取数完成 %d 用时 %lums", g_ftCode, (unsigned long)(millis() - t0));
  Serial.println();
  return true;
}

static bool fetchChapter(int idx) {
  uint32_t bh = cacheBookHash(g_book);
  if (const char *hit = cacheGet(bh, (uint16_t)idx)) {
    g_chapter = String(hit);
    Serial.printf("[cache] 第 %d 章命中缓存 (%u 字节)\n", idx + 1, (unsigned)g_chapter.length());
    return true;
  }
  wifiEnsure();
  if (!g_haveBook) {
    Serial.println("[net] 还没有书, 用 open <bookUrl> 设置");
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[net] WiFi 未连接");
    return false;
  }
  if (!g_host.length()) {
    Serial.println("[net] 本网络还没有设置阅读服务地址");
    return false;
  }
  String url = String("http://") + g_host + ":" + String(g_port) + "/getBookContent?url=" +
               urlEncode(g_book) + "&index=" + String(idx);
  Serial.printf("[net] GET %s\n", url.c_str());
  uint32_t t0 = millis();
  int code = 0;
  if (!httpGetAsync(url, nullptr, &code)) {
    Serial.println("[net] 取数失败/超时");
    drawMessage("取章超时", "信号弱或服务端无响应");
    return false;
  }
  Serial.printf("[net] HTTP %d 用时 %lums\n", code, (unsigned long)(millis() - t0));
  if (code < 0 || code != 200) {
    Serial.printf("[net] 失败: %d %s\n", code, g_ftErr.c_str());
    netMarkFail("取章", code);
    drawMessage(code == -1 || code == 0 ? "取章超时" : "取章失败",
                g_ftErr.length() ? g_ftErr.c_str() : "检查阅读服务地址");
    return false;
  }
  netMarkOk();
  Serial.printf("[sock] 取章完成时剩余 %d\n", sockFree());
  uint32_t rawLen = g_ftText.length();
  g_chapter = cleanText(g_ftText);
  // 别写 g_ftText = String(): 那会把整块 8KB 还回堆, 下一章再新要一块,
  // 反复几十章之后堆就碎成一片(实测最大连续块 59K -> 36K, 随后 json 报 NoMemory)。
  // 赋空串只把长度清 0, 容量留着给下一章直接用。
  g_ftText = "";
  Serial.printf("[json] 正文 %u 字节(清洗后 %u)\n", (unsigned)rawLen,
                (unsigned)g_chapter.length());
  return true;      // 空章交给 loadChapter 跳过, 这里不算失败
}

// 章节正文常混着 HTML(some 书源返回 <img>/<p> 片段), 直接排出来是一堆尖括号, 先洗掉
static String cleanText(const String &in) {
  String out;
  out.reserve(in.length());
  for (int i = 0; i < (int)in.length(); i++) {
    char c = in[i];
    if (c == '<') {                       // 跳过整个标签
      int e = in.indexOf('>', i);
      if (e < 0) break;
      i = e;
      continue;
    }
    if (c == '&') {
      if (in.startsWith("&nbsp;", i)) { out += ' '; i += 5; continue; }
      if (in.startsWith("&amp;", i)) { out += '&'; i += 4; continue; }
      if (in.startsWith("&lt;", i)) { out += '<'; i += 3; continue; }
      if (in.startsWith("&gt;", i)) { out += '>'; i += 3; continue; }
      if (in.startsWith("&quot;", i)) { out += '"'; i += 5; continue; }
      if (in.startsWith("&#39;", i)) { out += '\''; i += 4; continue; }
    }
    out += c;
  }
  // 连续空行压成一个
  String clean;
  clean.reserve(out.length());
  int nl = 0;
  for (int i = 0; i < (int)out.length(); i++) {
    char c = out[i];
    if (c == '\n') {
      if (++nl > 2) continue;
    } else if (c != ' ' && c != '\r' && c != '\t') {
      nl = 0;
    }
    clean += c;
  }
  return clean;
}

// ---------------- 显示 ----------------
static bool loadChapter(int idx);

static void showCurrentPage() {
  if (!g_haveText) {
    // 之前取章失败过; 这里补一次, 否则按键会静默无反应
    Serial.println("[show] 没有正文, 重新取章");
    if (!loadChapter(g_chIdx)) {
      Serial.println("[show] 仍然取不到正文");
      return;
    }
  }
  int total = g_pages.size();
  if (total == 0) return;
  if (g_pageIdx < 0) g_pageIdx = 0;
  if (g_pageIdx >= total) g_pageIdx = total - 1;
  drawPage(g_ft, g_chapter, g_pages[g_pageIdx], g_fb);
  String prog = String(g_pageIdx + 1) + "/" + String(total);
  uiTopRender();
  // 底栏左边: "第59章 章节名"; 章节名从目录里取, 去掉重复的"第N章"前缀
  // 底栏三段: 左=章号, 中=章节名(自动居中), 右=页码
  String num = String(g_chIdx + 1);
  String name = (g_curTitleFor == g_chIdx) ? g_curTitle : stripChapterNo(chapterTitleOf(g_chIdx));
  if (!name.length() && g_srvTitleFor == g_chIdx) name = stripChapterNo(g_srvTitle);
  const int gap = 8, sideGap = 10;          // sideGap: 标题与左右两段的间隔
  int leftW = textWidth(g_ftUi, num.c_str());
  int rightW = textWidth(g_ftUi, prog.c_str());
  int avail = EPD_W - gap - leftW - sideGap - rightW - sideGap - gap;
  if (avail < 20) avail = 20;               // 太窄就只留数字和页码
  if (textWidth(g_ftUi, name.c_str()) > avail) {
    String cut;
    for (size_t i = 0; i < name.length();) {
      int len = ((uint8_t)name[i] < 0x80) ? 1 : 3;
      String cand = cut + name.substring(i, i + len);
      if (textWidth(g_ftUi, (cand + "…").c_str()) > avail) break;
      cut = cand;
      i += len;
    }
    name = cut.length() ? cut + "…" : String();
  }
  // 先画左右两段, 再把标题居中放在两者之间的空白里(而不是整屏居中)
  uiFooterDraw(g_ftUi, g_fb, num.c_str(), nullptr, prog.c_str());
  if (name.length()) {
    int lw = textWidth(g_ftUi, num.c_str());
    int rw = textWidth(g_ftUi, prog.c_str());
    int lo = gap + lw + sideGap;
    int hi = EPD_W - gap - rw - sideGap;
    int tw = textWidth(g_ftUi, name.c_str());
    int tx = lo + (hi - lo - tw) / 2;
    if (tx < lo) tx = lo;
    drawText(g_ftUi, g_fb, tx, UI_FOOTER_TOP, name.c_str());
  }
  Serial.printf("[show] 第 %d 章 第 %d/%d 页\n", g_chIdx + 1, g_pageIdx + 1, total);
  present();
}

static bool loadChapter(int idx) {
  if (idx < 0) idx = 0;
  showBusy("正文", "正在获取章节...");
  // 有些书用"卷"做章节条目且正文为空(editor 生成的 0 字节章节),
  // 遇到就往后跳过, 有界重试, 避免卡在空章上反复失败。
  for (int skip = 0; skip < 6; skip++, idx++) {
    if (!fetchChapter(idx)) return false;
    if (g_chapter.length() > 10) break;
    Serial.printf("[net] 章节 %d 正文为空(%u 字节), 跳到下一章\n", idx, (unsigned)g_chapter.length());
  }
  g_chIdx = idx;
  {                                       // 记下这一章的标题(目录稍后可能被释放)
    String t = stripChapterNo(chapterTitleOf(idx));
    if (t.length()) { g_curTitle = t; g_curTitleFor = idx; }
    else if (g_curTitleFor != idx) { g_curTitle = ""; g_curTitleFor = -1; }
  }
  cacheTouch(cacheBookHash(g_book), idx);   // 更新"当前读到哪一章"的缓存窗口
  // 底栏要显示章节名: 目录里还没有这一章就顺带拉一次(最多 1.5 秒, 这时本来也在等网络)
  if ((int)g_tocOff.size() <= idx) {
    // 这次是为"补个章名"自己开的流, 用完必须关掉。之前没关: 章名一直往 g_tocBlob 里堆,
    // 每翻 60 章多吃约 4KB, 读到几百章就把 76KB 吃成 35KB, 之后 TCP 建连 1ms 就失败。
    // 从目录页进来的流不算自己开的, 留给 goBack() 去关(那里还要靠 g_tocBlob 画列表)。
    bool selfOpened = !g_tocOpen;
    if (selfOpened) {
      g_tocBlob = "";
      g_tocOff.clear();
      g_tocDone = false;
      tocOpenStream();
    }
    uint32_t tt = millis();
    tocPump(idx + 1, 6000);      // 618 章的书要解析到第 526 条, 1.5s 不够
    Serial.printf("[toc] 章节名准备: 已解析 %u 章(需要 %d), 用 %lu ms\n",
                  (unsigned)g_tocOff.size(), idx + 1, (unsigned long)(millis() - tt));
    if ((int)g_tocOff.size() > idx) {           // 拉到了就把章名接过来, 别等 blob 被释放
      String t = stripChapterNo(chapterTitleOf(idx));
      if (t.length()) { g_curTitle = t; g_curTitleFor = idx; }
    }
    if (selfOpened) tocClose();
  }
  int n = layoutPages(g_ft, g_chapter, &g_pages);
  Serial.printf("[layout] %d 页 (每页 %d 行, 字高 %d 行距 %d)\n", n, pageRows(), pageCharH(), g_lineExtra);
  g_haveText = n > 0;
  if (g_haveText && g_autoCache > 0) cacheQueueFrom(idx + 1, g_autoCache);
  return g_haveText;
}

static void drawMessage(const char *line1, const char *line2 = nullptr) {
  // 只要屏幕上出现"失败/超时"就给记一笔: 用户报"取章失败"时, 不管走的是哪条路径,
  // netlog 里都能对上当时的原因, 不用再猜。之前只在取章/书架两处记账,
  // 结果屏幕显示失败了 netlog 还是空的。
  if (line1 && (strstr(line1, "失败") || strstr(line1, "超时") || strstr(line1, "连不上"))) {
    Preferences dp;
    if (dp.begin("diag", false)) {
      int n = dp.getInt("n", 0);
      char key[8], v[110];
      snprintf(key, sizeof(key), "e%d", n % 8);
      snprintf(v, sizeof(v), "#%d %lus 屏幕[%s] code=%d err=%s free=%u max=%u", n,
               (unsigned long)(millis() / 1000), line1, g_ftCode, g_ftErr.c_str(),
               (unsigned)ESP.getFreeHeap(),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      dp.putString(key, v);
      dp.putInt("n", n + 1);
      dp.end();
      Serial.printf("[diag] 落盘: %s\n", v);
    }
  }
  String t = String(line1) + (line2 ? String("\n") + line2 : String());
  drawPage(g_ft, t, 0, g_fb);
  uiTopRender();
  present();
}

// ---------------- 翻页 ----------------
static void nextPage() {
  if (!g_haveText) return;
  if (g_pageIdx + 1 < (int)g_pages.size()) {
    g_pageIdx++;
    showCurrentPage();
    saveState();
  } else {
    Serial.println("[nav] 本章最后一页, 进入下一章");
    if (loadChapter(g_chIdx + 1)) {
      g_pageIdx = 0;
      showCurrentPage();
      saveState();
    } else {
      diagLog("跨章取下一章失败", g_ftCode);
      drawMessage("本章已是最后一页", "下一章拉取失败, 检查手机服务");
    }
  }
}

static void prevPage() {
  if (!g_haveText) return;
  if (g_pageIdx > 0) {
    g_pageIdx--;
    showCurrentPage();
    saveState();
  } else if (g_chIdx > 0) {
    Serial.println("[nav] 回到上一章最后一页");
    if (loadChapter(g_chIdx - 1)) {
      g_pageIdx = (int)g_pages.size() - 1;
      showCurrentPage();
      saveState();
    }
  }
}

// ---------------- 串口命令 ----------------
static void saveLight(int pct) {
  g_prefs.begin("reader", false);
  g_prefs.putInt("light", pct);
  g_prefs.end();
}

static void setLight(int pct) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  int level = pct > 0 ? HIGH : LOW;
  g_lightPct = pct;
  Serial.printf("[light] 准备设置 GPIO30/31 -> %d\n", level);
  pinMode(30, OUTPUT);
  Serial.println("[light] pinMode(30) ok");
  digitalWrite(30, level);
  Serial.println("[light] write(30) ok");
  pinMode(31, OUTPUT);
  Serial.println("[light] pinMode(31) ok");
  digitalWrite(31, level);
  Serial.println("[light] write(31) ok");
}

static void scanPins() {
  // 把所有候选脚设成上拉输入, 被外部拉低的立刻能看出来(面板空闲时 BUSY 为低)
  const uint8_t cand[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
                          21, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48};
  Serial.println("[pins] 上拉扫描: 输出为 0 的引脚(被外部拉低)");
  String zeros;
  for (uint8_t pin : cand) {
    pinMode(pin, INPUT_PULLUP);
    delay(3);
    int v = digitalRead(pin);
    if (v == 0) {
      zeros += String(pin) + " ";
      Serial.printf("[pins] GPIO%-2u = 0\n", pin);
    }
    pinMode(pin, INPUT);  // 扫描完立刻放开, 别干扰
  }
  if (!zeros.length()) Serial.println("[pins] 没有任何引脚被拉低");
  else Serial.printf("[pins] 汇总: %s\n", zeros.c_str());
  // 恢复 EPD 引脚为原用途
  pinMode(PIN_EPD_CS, OUTPUT); digitalWrite(PIN_EPD_CS, HIGH);
  pinMode(PIN_EPD_DC, OUTPUT); digitalWrite(PIN_EPD_DC, HIGH);
  pinMode(PIN_EPD_RST, OUTPUT); digitalWrite(PIN_EPD_RST, HIGH);
  pinMode(PIN_EPD_BUSY, INPUT_PULLUP);
  pinMode(PIN_KEY_LOCK, INPUT_PULLUP);
  pinMode(PIN_KEY1, INPUT_PULLUP);
  pinMode(PIN_KEY2, INPUT_PULLUP);
}

// SD 挂载(实测唯一能过识别阶段的参数组合): 4-bit + 400kHz + 内部上拉。
// 板子上没有 SD 电源控制脚 —— 同一次上电只能 init 一次, 第二次 CMD0 无响应(0x108)。
// 注意: sdmmc_csd_t.capacity 单位是「扇区数」, 不是字节数。
sdmmc_card_t *g_sdCard = nullptr;
// 全局唯一挂载入口: 成功一次就复用, 不再重复 init(重复 init 会 0x108)
bool sdEnsure() {
  if (g_sdCard) return true;
  // 依次试 (1-bit, 1-bit, 4-bit, 4-bit): 判定 CMD8/SDHC 探测失败是不是 4 条数据线造成的。
  // 判据: 读到 < 4M 扇区 = 卡在 SDSC 兼容模式给的假容量(真卡 30,538,752 扇区)。
  static const int widths[4] = {1, 1, 4, 4};
  for (int attempt = 1; attempt <= 4; attempt++) {
    int width = widths[attempt - 1];
    SD_MMC.end();
    delay(400 * attempt);  // 卡可能需要更长的恢复时间才能回到 idle
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = (width == 1) ? SDMMC_HOST_FLAG_1BIT : SDMMC_HOST_FLAG_4BIT;
    host.max_freq_khz = 20000;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = (gpio_num_t)16; slot.cmd = (gpio_num_t)17;
    slot.d0 = (gpio_num_t)15; slot.d1 = (gpio_num_t)14;
    slot.d2 = (gpio_num_t)21; slot.d3 = (gpio_num_t)18;
    slot.width = width;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_vfs_fat_mount_config_t mc = {};
    mc.format_if_mount_failed = false;
    mc.max_files = 4;
    mc.allocation_unit_size = 16 * 1024;
    sdmmc_card_t *card = nullptr;
    esp_err_t e = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mc, &card);
    Serial.printf("[sd] 第%d次(%d-bit) mount = 0x%x (%s)\n", attempt, width, e,
                  esp_err_to_name(e));
    if (e != ESP_OK) continue;
    int cap = card->csd.capacity;
    Serial.printf("[sd] 容量 %d 扇区 x %d 字节 = %llu MB (csd_ver=%d)\n", cap,
                  card->csd.sector_size,
                  (unsigned long long)cap * card->csd.sector_size / (1024ULL * 1024ULL),
                  card->csd.csd_ver);
    // 这张卡对 SD 主机只给出 2GB 视图(CSD 与 MBR 自洽), 先用起来;
    // 能不能写由 cache 的写入往返自检决定, 不在这里拦。
    g_sdCard = card;
    return true;
  }
  Serial.println("[sd] 4 种配置都没拿到真容量; 若已成功挂过, 只有整机断电重上电才能再来一次");
  return false;
}

// 后台缓存压力测试的状态(handleCommand 也要用, 所以放前面)
static bool g_simRun = false;
static int g_simN = 300, g_simBook = 0, g_simCh = 0;
static uint32_t g_simLast = 0, g_simTickMax = 0;

static void help() {
  Serial.println("命令: wifi <ssid> <password> | shelf | toc | book <序号> | open <bookUrl> | "
                 "idx <章节号> | page <页号> | next | prev | light <0-100> | "
                 "fsize <1|2> | lex <0-12> | bar | status | redraw | help");
}

static void handleCommand(String line) {
  line.trim();
  if (!line.length()) return;
  int sp = line.indexOf(' ');
  String c = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? "" : line.substring(sp + 1);
  arg.trim();
  Serial.printf("[cmd] %s %s\n", c.c_str(), arg.c_str());
  powerActivity();     // 有人在敲命令就算有人在用: 否则调试/压测跑到一半设备睡了, 串口静默无响应
  if (c == "host") {
    int col = arg.indexOf(':');
    String h = col < 0 ? arg : arg.substring(0, col);
    int pt = col < 0 ? g_port : arg.substring(col + 1).toInt();
    if (h.length() == 0) { Serial.printf("[host] 当前 %s:%d\n", g_host.c_str(), g_port); }
    else {
      g_host = h; g_port = pt > 0 ? pt : LEGADO_PORT;
      g_prefs.begin("net", false);
      g_prefs.putString("host", g_host);
      g_prefs.putInt("port", g_port);
      g_prefs.end();
      wifiBindHost(g_host, g_port);
      Serial.printf("[host] 已保存 %s:%d\n", g_host.c_str(), g_port);
    }
  } else if (c == "cachesim") {
    // 只登记任务, 真正干活在 loop 里分片做 —— 这样前台翻页/按键不受影响
    int n = arg.toInt();
    if (n <= 0) n = 300;
    if (g_simRun) {
      Serial.println("[sim] 已有任务在跑");
    } else {
      g_simN = n;
      g_simBook = 0;
      g_simCh = 0;
      g_simRun = true;
      g_simLast = 0;
      g_simTickMax = 0;
      Serial.printf("[sim] 后台开始: 3 本书 × %d 章(每章 9KB), 期间可正常翻页\n", n);
    }
  } else if (c == "cacheclear") {
    cacheClear();
    int recs = 0, bytes = 0;
    cacheStats(&recs, &bytes);
  } else if (c == "cachetest") {
    // 自检: 走当前后端(SD 文件 / flash 分区)写 3 条再读回比对
    uint32_t h = 0xDEADBEEFu;
    uint16_t base = (uint16_t)(millis() & 0x3FFF);
    char body[400];
    for (int k = 0; k < 3; k++) {
      int n = snprintf(body, sizeof(body), "%0*d", 300 + k * 50, k);
      bool w = cachePut(h, (uint16_t)(base + k), body, n);
      const char *got = cacheGet(h, (uint16_t)(base + k));
      int firstDiff = -1;
      for (int i = 0; got && i < n; i++)
        if (got[i] != body[i]) { firstDiff = i; break; }
      Serial.printf("[cachetest] ch%d 写 %d 字节=%d 读回%s 一致=%d", base + k, n, w,
                    got ? "成功" : "失败", (got && firstDiff < 0));
      if (firstDiff >= 0)
        Serial.printf(" 首个差异@%d 期望0x%02x 实得0x%02x", firstDiff, (uint8_t)body[firstDiff],
                      (uint8_t)got[firstDiff]);
      Serial.println();
    }
    int recs = 0, bytes = 0;
    cacheStats(&recs, &bytes);
  } else if (c == "sdinfo") {    // 判定「1906MB」是 CSD 解析错、还是卡被当成 SDSC 用、还是容量本身就这么大
    sdmmc_card_t *card = sdEnsure() ? g_sdCard : nullptr;
    if (!card) return;
    Serial.printf("[sd] ocr=0x%08x rca=0x%04x max_freq=%u kHz is_mem=%u is_mmc=%u is_sdio=%u\n",
                  card->ocr, card->rca, card->max_freq_khz, (unsigned)card->is_mem,
                  (unsigned)card->is_mmc, (unsigned)card->is_sdio);
    Serial.printf("[sd] csd_ver=%d capacity=%d sector_size=%d read_block_len=%d "
                  "ccc=0x%x tr_speed=%d\n",
                  card->csd.csd_ver, card->csd.capacity, card->csd.sector_size,
                  card->csd.read_block_len, card->csd.card_command_class, card->csd.tr_speed);
    Serial.printf("[sd] scr.sd_spec=%d bus_width=0x%x\n", card->scr.sd_spec, card->scr.bus_width);
    Serial.printf("[sd] cid: name=[%.8s] mfg_id=0x%x oem=[%.2s] serial=0x%08x rev=0x%x date=0x%x\n",
                  card->cid.name, (unsigned)card->cid.mfg_id,
                  (const char *)&card->raw_cid[0] /*oem 在 raw_cid 里*/, (unsigned)card->cid.serial,
                  (unsigned)card->cid.revision, (unsigned)card->cid.date);
    // 分区表第一个扇区: 判断 FAT 看到的容量(和 CSD 对不上就说明分区表在谎报)
    static uint8_t sec[1024] __attribute__((aligned(4)));
    esp_err_t r = sdmmc_read_sectors(card, sec, 0, 2);
    Serial.printf("[sd] 读扇区0 = 0x%x (%s), 前16字节:", r, esp_err_to_name(r));
    for (int i = 0; i < 16; i++) Serial.printf(" %02x", sec[i]);
    Serial.println();
    if (r == ESP_OK) {
      auto u16 = [&](int o) { return (unsigned)(sec[o] | (sec[o + 1] << 8)); };
      auto u32 = [&](int o) { return (unsigned long)(u16(o) | (u16(o + 2) << 16)); };
      Serial.printf("[sd] BPB bps=%u spc=%u rsvd=%u nfats=%u tot16=%u tot32=%lu fatsz32=%lu\n",
                    u16(11), u16(13), u16(14), u16(16), u16(19), u32(32), u32(36));
    }
    // FAT 层自己认为有多大 —— 卡谎报容量时,BPB 会写 16GB 而硬件只有 2GB
    for (const char *drv : {"0:", "1:"}) {
      FATFS *fs = nullptr;
      DWORD nclst = 0;
      FRESULT fr = f_getfree(drv, &nclst, &fs);
      if (fr == FR_OK && fs) {
        unsigned long long mb =
            (unsigned long long)(fs->n_fatent - 2) * fs->csize * 512 / (1024ULL * 1024ULL);
        unsigned long long fmb = (unsigned long long)nclst * fs->csize * 512 / (1024ULL * 1024ULL);
        Serial.printf("[sd] FAT(%s) 卷 %llu MB 空闲 %llu MB (csize=%u)\n", drv, mb, fmb,
                      (unsigned)fs->csize);
        break;
      }
      Serial.printf("[sd] f_getfree(%s) = %d\n", drv, (int)fr);
    }
    // 读速实测: 512KB 顺序读
    {
      FILE *f = fopen("/sdcard/uupd.bin", "rb");
      if (f) {
        static uint8_t buf[16384];
        size_t total = 0;
        unsigned long t0 = millis();
        while (total < 512 * 1024) {
          size_t n = fread(buf, 1, sizeof(buf), f);
          if (!n) break;
          total += n;
        }
        unsigned long dt = millis() - t0;
        Serial.printf("[sd] 读 %u KB 用了 %lu ms = %lu KB/s\n", (unsigned)(total / 1024), dt,
                      dt ? (unsigned long)(total / 1024 * 1000 / dt) : 0);
        // 同一段再读一遍逐字节比对: 读通路有错的话这里一定露
        static uint8_t buf2[16384];
        fseek(f, 0, SEEK_SET);
        int diff = 0, checked = 0;
        while (checked < (int)total) {
          size_t n1 = fread(buf, 1, sizeof(buf), f);
          fseek(f, 0, SEEK_SET);
          fseek(f, (long)checked, SEEK_SET);
          size_t n2 = fread(buf2, 1, sizeof(buf), f);
          if (n1 != n2) { Serial.printf("[sd] 两次读长度不同 %u vs %u\n", (unsigned)n1, (unsigned)n2); break; }
          for (size_t i = 0; i < n1; i++)
            if (buf[i] != buf2[i]) diff++;
          checked += n1;
          if (!n1) break;
        }
        Serial.printf("[sd] 同一段读两遍: 比对 %d 字节, 不一致 %d 字节\n", checked, diff);
        fclose(f);
      }
    }
    // 目录树(2 层, 最多 40 项): 用来核对「设备里这张卡」和「Mac 上那张卡」是不是同一张
    {
      struct Walk {
        static int go(const char *path, int depth, int *budget) {
          int n = 0;
          DIR *d = opendir(path);
          if (!d) return 0;
          struct dirent *de;
          while ((de = readdir(d)) && (*budget) > 0) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char full[256];
            snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
            struct stat st;
            bool isdir = false;
            unsigned long sz = 0;
            if (stat(full, &st) == 0) { isdir = S_ISDIR(st.st_mode); sz = (unsigned long)st.st_size; }
            Serial.printf("[tree] %*s%s%s %lu\n", depth * 2, "", de->d_name, isdir ? "/" : "", sz);
            (*budget)--; n++;
            if (isdir && depth < 1) n += go(full, depth + 1, budget);
          }
          closedir(d);
          return n;
        }
      };
      int budget = 40;
      int total = Walk::go("/sdcard", 0, &budget);
      Serial.printf("[tree] 共列出 %d 项\n", total);
    }
    // 超出报告容量的地方真读一次: 能读到 = 卡实际更大, 是 CSD 解析/容量上报的问题
    for (int gb = 2; gb <= 16; gb += (gb < 8 ? 2 : 4)) {
      uint32_t sn = (uint32_t)gb * 2097152UL;  // 1GB = 2M 扇区(512B)
      esp_err_t e2 = sdmmc_read_sectors(card, sec, sn, 1);
      Serial.printf("[sd] 试读 %2d GB (扇区 %lu) => 0x%x (%s)\n", gb, (unsigned long)sn, e2,
                    esp_err_to_name(e2));
    }
  } else if (c == "sdmount") {
    sdmmc_card_t *card = sdEnsure() ? g_sdCard : nullptr;
    if (card) {
      DIR *d = opendir("/sdcard");
      struct dirent *de; int n = 0;
      while (d && (de = readdir(d)) && n < 12) { Serial.printf("[sd]  %s\n", de->d_name); n++; }
      if (d) closedir(d);
      Serial.printf("[sd] 根目录 %d 项\n", n);
    }
  } else if (c == "sdtry") {
    SD_MMC.end();
    delay(100);
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = SDMMC_HOST_FLAG_4BIT;
    // IDF 内部先按 400kHz 探测, 成功后自己切到 max_freq —— 之前写成 400 等于把全程限在探测速度
    host.max_freq_khz = 20000;  // 20MHz 读速 ~900KB/s; 偶发 CRC 错靠重试兜
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = (gpio_num_t)16; slot.cmd = (gpio_num_t)17; slot.d0 = (gpio_num_t)15;
    slot.d1 = (gpio_num_t)14; slot.d2 = (gpio_num_t)21; slot.d3 = (gpio_num_t)18;
    slot.width = 4;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_err_t e1 = sdmmc_host_init();
    esp_err_t e2 = sdmmc_host_init_slot(SDMMC_HOST_SLOT_1, &slot);
    sdmmc_card_t *card = (sdmmc_card_t *)malloc(sizeof(sdmmc_card_t));
    esp_err_t e3 = sdmmc_card_init(&host, card);
    Serial.printf("[sdtry] host=0x%x slot=0x%x card=0x%x (%s)\n", e1, e2, e3, esp_err_to_name(e3));
    free(card);
    sdmmc_host_deinit();
  } else if (c == "sdcmd") {
    // 手动走一遍 SD 初始化握手, 把每一步的原始返回码/响应打出来
    SD_MMC.end();
    delay(200);
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = SDMMC_HOST_FLAG_4BIT;
    host.max_freq_khz = 400;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = (gpio_num_t)16; slot.cmd = (gpio_num_t)17;
    slot.d0 = (gpio_num_t)15; slot.d1 = (gpio_num_t)14;
    slot.d2 = (gpio_num_t)21; slot.d3 = (gpio_num_t)18;
    slot.width = 4;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    Serial.printf("[sdcmd] host_init=%d\n", (int)sdmmc_host_init());
    Serial.printf("[sdcmd] init_slot=%d\n", (int)sdmmc_host_init_slot(SDMMC_HOST_SLOT_1, &slot));
    auto go = [&](uint8_t op, uint32_t arg, uint32_t flags, const char *name) {
      sdmmc_command_t cmd = {};
      cmd.opcode = op; cmd.arg = arg; cmd.flags = flags; cmd.timeout_ms = 300;
      esp_err_t e = host.do_transaction(host.slot, &cmd);
      Serial.printf("[sdcmd] %s op=%u arg=0x%08x -> e=0x%x(%s) r0=0x%08x\n", name, op,
                    (unsigned)arg, e, esp_err_to_name(e), (unsigned)cmd.response[0]);
      return e;
    };
    go(0, 0, SCF_CMD_AC | SCF_RSP_R1, "CMD0");
    go(8, 0x1AA, SCF_CMD_AC | SCF_RSP_R7, "CMD8");
    // 轮询 ACMD41 直到 bit31(power-up done) 置位, 最多 2 秒
    uint32_t ocr = 0;
    for (int i = 0; i < 40; i++) {
      go(55, 0, SCF_CMD_AC | SCF_RSP_R1, "CMD55");
      sdmmc_command_t c = {};
      c.opcode = 41; c.arg = 0x40FF8000u;
      c.flags = SCF_CMD_AC | SCF_RSP_R3; c.timeout_ms = 300;
      esp_err_t e = host.do_transaction(host.slot, &c);
      ocr = c.response[0];
      if (i % 8 == 0 || (ocr & 0x80000000u))
        Serial.printf("[sdcmd] ACMD41 #%d e=0x%x ocr=0x%08x busy=%d ccs=%d\n", i, e,
                      (unsigned)ocr, (ocr >> 31) & 1, (ocr >> 30) & 1);
      if (ocr & 0x80000000u) break;
      delay(50);
    }
    // 上电完成之后再多看几次: 有些卡在 busy 清掉之后才把 CCS 拉起来
    for (int i = 0; i < 8; i++) {
      go(55, 0, SCF_CMD_AC | SCF_RSP_R1, "CMD55");
      sdmmc_command_t c = {};
      c.opcode = 41; c.arg = 0x40FF8000u;
      c.flags = SCF_CMD_AC | SCF_RSP_R3; c.timeout_ms = 300;
      host.do_transaction(host.slot, &c);
      if (i == 0 || (c.response[0] & 0x40000000u))
        Serial.printf("[sdcmd] 复查 ACMD41 #%d ocr=0x%08x ccs=%d\n", i, (unsigned)c.response[0],
                      (int)((c.response[0] >> 30) & 1));
      if (c.response[0] & 0x40000000u) { ocr = c.response[0]; break; }
      delay(30);
    }
    go(58, 0, SCF_CMD_AC | SCF_RSP_R3, "CMD58(上电后)");
    Serial.printf("[sdcmd] 结论: ocr=0x%08x 上电完成=%d 高容量(CCS)=%d\n", (unsigned)ocr,
                  (int)((ocr >> 31) & 1), (int)((ocr >> 30) & 1));
    // CMD2 是 136bit 的 R2 应答, 没有数据阶段
    {
      sdmmc_command_t c = {};
      c.opcode = 2; c.flags = SCF_CMD_AC | SCF_RSP_R2; c.timeout_ms = 500;
      esp_err_t e = host.do_transaction(host.slot, &c);
      Serial.printf("[sdcmd] CMD2 e=0x%x resp: %08x %08x %08x %08x\n", e,
                    (unsigned)c.response[0], (unsigned)c.response[1], (unsigned)c.response[2],
                    (unsigned)c.response[3]);
    }
    sdmmc_command_t c3 = {};
    c3.opcode = 3; c3.flags = SCF_CMD_AC | SCF_RSP_R6; c3.timeout_ms = 300;
    esp_err_t e3 = host.do_transaction(host.slot, &c3);
    uint32_t rca = c3.response[0] & 0xFFFF0000u;
    Serial.printf("[sdcmd] CMD3 e=0x%x rca=0x%08x\n", e3, (unsigned)rca);
    go(7, rca, SCF_CMD_AC | SCF_RSP_R1B, "CMD7(选卡)");
    go(16, 512, SCF_CMD_AC | SCF_RSP_R1, "CMD16(块=512)");
    // 读扇区: arg=0 两种解释都是 0; 再读一个远端地址看是不是 16GB 卡
    for (unsigned long arg : {0UL, 30000000UL, 20000000UL}) {
      static uint8_t blk[512] __attribute__((aligned(4)));
      memset(blk, 0xAA, sizeof(blk));   // 预填 0xAA: 全 0 就说明根本没传输
      sdmmc_command_t c = {};
      c.opcode = 17; c.arg = arg;
      c.flags = SCF_CMD_ADTC | SCF_CMD_READ | SCF_RSP_R1;
      c.datalen = 512; c.blklen = 512; c.data = blk; c.timeout_ms = 500;
      esp_err_t e = host.do_transaction(host.slot, &c);
      Serial.printf("[sdcmd] CMD17 arg=%lu e=0x%x:", arg, e);
      for (int i = 0; i < 16; i++) Serial.printf(" %02x", blk[i]);
      // MBR 分区表: 偏移 446 起 4 条 16 字节
      for (int pi = 0; pi < 4; pi++) {
        int o = 446 + pi * 16;
        unsigned long n = blk[o + 12] | (blk[o + 13] << 8) | (blk[o + 14] << 16) |
                          ((unsigned long)blk[o + 15] << 24);
        if (blk[o + 4]) Serial.printf(" [P%d type=%02x LBA=%lu n=%lu]", pi + 1, blk[o + 4],
                                      (unsigned long)(blk[o + 8] | (blk[o + 9] << 8) |
                                                      (blk[o + 10] << 16)), n);
      }
      Serial.printf(" | 分区1: type=%02x startLBA=%lu sectors=%lu", blk[446 + 4],
                    (unsigned long)(blk[446 + 8] | (blk[446 + 9] << 8) |
                                    (blk[446 + 10] << 16)),
                    (unsigned long)(blk[446 + 12] | (blk[446 + 13] << 8) |
                                    (blk[446 + 14] << 16) | ((unsigned long)blk[446 + 15] << 24)));
      Serial.println();
    }
    sdmmc_host_deinit();
  } else if (c == "sdbs") {
    // 证物原样 dump: 原始 CID / 原始 CSD / 扇区 0 / 扇区 8192(macOS 格式化分区常从这里开始)
    if (!sdEnsure()) { Serial.println("[sdbs] 未挂载"); return; }
    sdmmc_card_t *card = g_sdCard;
    Serial.printf("[sdbs] raw CID: %08x %08x %08x %08x\n", (unsigned)card->raw_cid[0],
                  (unsigned)card->raw_cid[1], (unsigned)card->raw_cid[2],
                  (unsigned)card->raw_cid[3]);
    Serial.printf("[sdbs] decoded: name=[%.8s] mfg=0x%x oem=%08x serial=0x%x date=0x%x\n",
                  card->cid.name, (unsigned)card->cid.mfg_id,
                  (unsigned)(card->raw_cid[0] >> 8), (unsigned)card->cid.serial,
                  (unsigned)card->cid.date);
    // 再单独发一次 CMD27(SEND_CSD) 取原始 128bit, 看驱动解出来的对不对
    {
      uint32_t csd_raw[4] = {0, 0, 0, 0};
      sdmmc_command_t cmd = {};
      cmd.opcode = 27; cmd.flags = SCF_CMD_ADTC | SCF_CMD_READ | SCF_RSP_R1;
      cmd.blklen = 16; cmd.datalen = 16;
      cmd.data = csd_raw;
      cmd.timeout_ms = 200;
      esp_err_t e = -1;
      if (card->host.do_transaction) e = card->host.do_transaction(card->host.slot, &cmd);
      Serial.printf("[sdbs] CMD27 原始 CSD (%d): %08x %08x %08x %08x\n", (int)e,
                    (unsigned)csd_raw[0], (unsigned)csd_raw[1], (unsigned)csd_raw[2],
                    (unsigned)csd_raw[3]);
    }
    static uint8_t bs[512] __attribute__((aligned(4)));
    for (int sec : {0, 8192, 2048}) {
      esp_err_t e = sdmmc_read_sectors(card, bs, sec, 1);
      Serial.printf("[sdbs] 扇区 %d 读=%d:", sec, (int)e);
      for (int i = 0; i < 32; i++) Serial.printf(" %02x", bs[i]);
      Serial.println();
    }
  } else if (c == "sdhex") {
    // sdhex <路径> <偏移> <长度>: 用 POSIX fd 读, 验证"读到的内容是真的"
    int sp1 = arg.indexOf(' ');
    int sp2 = sp1 > 0 ? arg.indexOf(' ', sp1 + 1) : -1;
    String path = sp1 > 0 ? arg.substring(0, sp1) : arg;
    long off = sp1 > 0 ? arg.substring(sp1 + 1, sp2 > 0 ? sp2 : arg.length()).toInt() : 0;
    int len = sp2 > 0 ? arg.substring(sp2 + 1).toInt() : 64;
    if (!sdEnsure()) { Serial.println("[sdhex] 未挂载"); return; }
    int fd = open(path.c_str(), O_RDONLY);
    Serial.printf("[sdhex] open(%s) = %d (errno=%d)\n", path.c_str(), fd, errno);
    if (fd < 0) return;
    lseek(fd, off, SEEK_SET);
    static uint8_t hb[256];
    if (len > 256) len = 256;
    int n = read(fd, hb, len);
    close(fd);
    Serial.printf("[sdhex] 读 %d 字节:\n", n);
    for (int i = 0; i < n; i++) {
      Serial.printf("%02x ", hb[i]);
      if ((i & 15) == 15) Serial.println();
    }
    Serial.println();
  } else if (c == "sdio") {
    // SD 文件 I/O 自检: 顺序追加 3 段 -> 关闭重开 -> 全量读回比对
    if (!sdEnsure()) { Serial.println("[sdio] 未挂载"); return; }
    ::remove("/sdcard/t.bin");
    { FILE *c = fopen("/sdcard/t.bin", "wb"); if (c) fclose(c); }   // VFS 的 O_CREAT 不可用
    int fd = open("/sdcard/t.bin", O_RDWR);
    Serial.printf("[sdio] open = %d (errno=%d)\n", fd, errno);
    if (fd < 0) return;
    static uint8_t src[1000], back[1000];
    for (int i = 0; i < 1000; i++) src[i] = (uint8_t)(i * 7 + 3);
    for (int k = 0; k < 3; k++) {
      off_t pos = lseek(fd, 0, SEEK_END);
      int n = write(fd, src + k * 300, 300);
      Serial.printf("[sdio] 段%d 从 %ld 写 %d 字节, fsync=%d\n", k, (long)pos, n, (int)fsync(fd));
    }
    off_t sz = lseek(fd, 0, SEEK_END);
    Serial.printf("[sdio] 写完文件大小 = %ld (期望 900)\n", (long)sz);
    close(fd);
    FILE *f = fopen("/sdcard/t.bin", "rb");
    Serial.printf("[sdio] 重开 fopen = %p (errno=%d)\n", (void *)f, errno);
    size_t got = f ? fread(back, 1, 900, f) : 0;
    if (f) fclose(f);
    DIR *dd = opendir("/sdcard");
    struct dirent *de;
    int nn = 0;
    while (dd && (de = readdir(dd))) { Serial.printf("[sdio] 目录项: %s\n", de->d_name); nn++; }
    if (dd) closedir(dd);
    Serial.printf("[sdio] 目录 %d 项\n", nn);
    int diff = 0, firstDiff = -1;
    for (int i = 0; i < (int)got; i++)
      if (back[i] != src[i]) { diff++; if (firstDiff < 0) firstDiff = i; }
    Serial.printf("[sdio] 重开读回 %u 字节, 不一致 %d, 首个差异@%d\n", (unsigned)got, diff, firstDiff);
  } else if (c == "sdtest") {
    Serial.println("[sd] 直接尝试 4-bit SDMMC(不驱动 GPIO9: 那是电池 ADC)");
    SD_MMC.end();
    SD_MMC.setPins(16, 17, 15, 14, 21, 18);   // CLK, CMD, D0, D1, D2, D3
    bool ok = SD_MMC.begin("/sdcard", false, false, 10000);
    if (!ok) {
      Serial.println("[sd] 4-bit 失败, 试 1-bit");
      SD_MMC.end(); delay(50);
      SD_MMC.setPins(16, 17, 15);
      ok = SD_MMC.begin("/sdcard", true, false, 10000);
    }
    if (ok) {
      Serial.printf("[sd] 成功 type=%d 容量=%lluMB\n",
                    (int)SD_MMC.cardType(),
                    (unsigned long long)(SD_MMC.cardSize() / (1024ULL * 1024ULL)));
      File root = SD_MMC.open("/");
      int n = 0;
      for (File f = root.openNextFile(); f && n < 8; f = root.openNextFile(), n++)
        Serial.printf("[sd]   %s %s %u\n", f.isDirectory() ? "D" : "F", f.name(), (unsigned)f.size());
    } else {
      Serial.println("[sd] 失败(4-bit 与 1-bit 都不行)");
    }
  } else if (c == "hex") {
    // hex <路径> <偏移> <长度>: 看文件头, 判断打包格式
    int sp1 = arg.indexOf(' ');
    int sp2 = sp1 > 0 ? arg.indexOf(' ', sp1 + 1) : -1;
    String path = sp1 > 0 ? arg.substring(0, sp1) : arg;
    long off = sp1 > 0 ? arg.substring(sp1 + 1, sp2 > 0 ? sp2 : arg.length()).toInt() : 0;
    int len = sp2 > 0 ? arg.substring(sp2 + 1).toInt() : 64;
    if (!SD_MMC.cardSize()) { Serial.println("[hex] 未挂载, 先跑 sdtest"); return; }
    File f = SD_MMC.open(path.c_str());
    if (!f) { Serial.println("[hex] 打不开"); return; }
    f.seek(off);
    uint8_t buf[256];
    if (len > 256) len = 256;
    int n = f.read(buf, len);
    Serial.printf("[hex] %s +%ld, %d 字节\n", path.c_str(), off, n);
    for (int i = 0; i < n; i++) {
      Serial.printf("%02x", buf[i]);
      if ((i & 15) == 15) Serial.printf("  |");
      if ((i & 31) == 31) Serial.println();
    }
    Serial.println();
  } else if (c == "ls" || c == "lsr") {
    if (!SD_MMC.cardSize()) {
      Serial.println("[ls] 未挂载, 先跑 sdtest");
      return;
    }
    String path = arg.length() ? arg : String("/");
    Serial.printf("[ls] %s\n", path.c_str());
    File d = SD_MMC.open(path);
    if (!d) { Serial.println("[ls] 打不开"); return; }
    int n = 0;
    for (File f = d.openNextFile(); f; f = d.openNextFile()) {
      Serial.printf("[ls] %s %-28s %u\n", f.isDirectory() ? "D" : "F", f.name(), (unsigned)f.size());
      if (++n >= 60) { Serial.println("[ls] ..."); break; }
    }
    Serial.printf("[ls] 共 %d 项\n", n);
  } else if (c == "wscan") {
    Serial.println("[wscan] 扫描 2.4G ...");
    WiFi.mode(WIFI_STA); WiFi.disconnect();
    int n = WiFi.scanNetworks();
    Serial.printf("[wscan] 发现 %d 个\n", n);
    for (int i = 0; i < n; i++)
      Serial.printf("[wscan] %-24s ch=%2d rssi=%4d %s\n", WiFi.SSID(i).c_str(),
                    WiFi.channel(i), WiFi.RSSI(i), WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "开放" : "加密");
    WiFi.scanDelete();
  } else if (c == "wifi") {
    int sp2 = arg.indexOf(' ');
    if (sp2 < 0) {
      Serial.printf("当前 ssid=%s\n用法: wifi <ssid> <password>\n",
                    g_wifiSsid.length() ? g_wifiSsid.c_str() : "(未设置)");
      return;
    }
    saveWifi(arg.substring(0, sp2), arg.substring(sp2 + 1));
    g_wForceDirect = true;      // 用户明确指定了这个网络, 就连它 (别按信号挑别的)
    WiFi.disconnect(true);
    delay(300);
    wifiConnect();
  } else if (c == "help") {
    help();
  } else if (c == "shelf") {
    if (!fetchShelf(30)) { Serial.println("[shelf] 取书架失败"); return; }
    for (int i = 0; i < (int)g_shelfList.size(); i++)
      Serial.printf("[shelf] %2d  %s\n", i, g_shelfList[i].name.c_str());
    g_scr = SCR_SHELF; g_shelfPage = 0; g_shelfSel = -1;
    drawShelf();
  } else if (c == "toc") {
    int per = uiListRows(TOC_ROW_H);
    int want = arg.length() ? arg.toInt() / per : g_chIdx / per;
    if (!tocEnter(want)) { Serial.println("[toc] 取目录失败"); return; }
    g_scr = SCR_TOC;
    g_tocPage = want; g_tocSel = -1;
    drawToc();
  } else if (c == "book") {
    int want = arg.toInt();
    if (g_shelfList.empty() && !fetchShelf(30)) { Serial.println("[book] 取书架失败"); return; }
    if (want < 0 || want >= (int)g_shelfList.size()) {
      Serial.printf("[book] 序号 %d 超出范围 (共 %d 本)\n", want, (int)g_shelfList.size());
      return;
    }
    openShelfIdx(want);
  } else if (c == "open") {
    if (!arg.length()) { Serial.println("用法: open <bookUrl>"); return; }
    g_book = arg;
    g_haveBook = true;
    g_chIdx = 0;
    g_pageIdx = 0;
    if (loadChapter(0)) { showCurrentPage(); saveState(); }
  } else if (c == "idx") {
    if (loadChapter(arg.toInt())) { g_pageIdx = 0; showCurrentPage(); saveState(); }
  } else if (c == "page") {
    g_pageIdx = arg.toInt() - 1;
    showCurrentPage();
    saveState();
  } else if (c == "next") {
    nextPage();
  } else if (c == "prev") {
    prevPage();
  } else if (c == "status") {
    Serial.printf("书: %s\n章节: %d 页: %d/%d\nWiFi: %s ip=%s\n",
                  g_book.c_str(), g_chIdx, g_pageIdx + 1, (int)g_pages.size(),
                  WiFi.status() == WL_CONNECTED ? "已连接" : "未连接",
                  WiFi.localIP().toString().c_str());
    logHeap("status");
  } else if (c == "light") {
    int v = arg.length() ? arg.toInt() : 100;
    applyLight(v);
    saveLight(v);
    Serial.printf("[light] GPIO%d 亮度 = %d%% (占空比 %d/255)\n", BL_PIN, g_lightPct, g_lightPct * 255 / 100);
  } else if (c == "dump") {
    // 把当前帧缓冲按 hex 打出来, 用于在电脑上还原成图片核对排版
    Serial.printf("DUMP %d %d\n", EPD_STRIDE, EPD_H);
    const uint8_t *fb = g_fb;
    for (int y = 0; y < EPD_H; y++) {
      for (int x = 0; x < EPD_STRIDE; x++) Serial.printf("%02x", fb[y * EPD_STRIDE + x]);
      Serial.println();
    }
    Serial.println("ENDDUMP");
  } else if (c == "bat") {
    pinMode(9, INPUT); delay(30);
    int raw = analogRead(9), mv = analogReadMilliVolts(9);
    Serial.printf("[bat] GPIO9 raw=%d pin=%dmV -> Vbat=%.2fV (%d%%)\n",
                  raw, mv, mv / 1000.0f / BAT_DIV, readBatteryPct());
  } else if (c == "key") {
    int i = arg.toInt();
    Serial.printf("[key] 模拟短按 %d\n", i);
    if (i == 0) confirmSel(); else stepScreen(i == 2 ? 1 : -1);
  } else if (c == "sleep") {
    powerEnterSleep();
  } else if (c == "klong") {
    int i = arg.toInt();
    Serial.printf("[key] 模拟长按 %d\n", i);
    if (i == 0) goBack(); else turnPage(i == 2 ? 1 : -1);
  } else if (c == "busy") {
    showBusy(arg.length() ? arg.c_str() : "目录", "正在获取章节列表...");
  } else if (c == "pgchars") {
    // 打印当前页的字符与字宽, 用来定位"宽度为 0/异常"的字
    if (!g_haveText || g_pageIdx >= (int)g_pages.size()) { Serial.println("[pg] 没有正文"); return; }
    uint32_t i = g_pages[g_pageIdx];
    int col = 0;
    Serial.printf("[pg] 从偏移 %u 开始\n", (unsigned)i);
    while (i < g_chapter.length() && col < 220) {
      uint32_t cp = 0; int adv = 1;
      {
        uint8_t c0 = (uint8_t)g_chapter[i];
        if (c0 < 0x80) { cp = c0; adv = 1; }
        else if ((c0 & 0xE0) == 0xC0) { cp = ((c0 & 0x1F) << 6) | ((uint8_t)g_chapter[i + 1] & 0x3F); adv = 2; }
        else if ((c0 & 0xF0) == 0xE0) { cp = ((c0 & 0x0F) << 12) | (((uint8_t)g_chapter[i + 1] & 0x3F) << 6) | ((uint8_t)g_chapter[i + 2] & 0x3F); adv = 3; }
        else { cp = 0xFFFD; adv = 4; }
      }
      if (adv <= 0) break;
      int w = 0;
      const uint8_t *g = fontGlyph(g_ft, cp, &w);
      Serial.printf("%s[U+%04X w=%d%s]", col % 9 == 8 ? "\n" : " ", (unsigned)cp, w,
                    g ? "" : " 缺字");
      i += adv; col++;
    }
    Serial.println();
  } else if (c == "glyph") {
    uint32_t cp = strtoul(arg.c_str(), nullptr, 16);
    int w = 0;
    const uint8_t *g = fontGlyph(g_ftUi, cp, &w);
    Serial.printf("[glyph] U+%04X w=%d px=%d asciiW=%d ptr=%p\n",
                  cp, w, g_ftUi.px, g_ftUi.asciiW, g);
    if (g) {
      int st = (w + 7) / 8;
      for (int r = 0; r < g_ftUi.px; r++) {
        for (int b = 0; b < st; b++) Serial.printf("%02x ", g[r * st + b]);
        Serial.println();
      }
    }
  } else if (c == "bar") {
    Serial.printf("[bar] 时间=%s 电量=%d%% (%dmV) 前光=%d%%\n",
                  clockStr().c_str(), readBatteryPct(), batteryMv(), g_lightPct);
  } else if (c == "fsize") {
    int v = arg.length() ? arg.toInt() : kSizes[g_sizeIdx];
    int best = 0;
    for (int i = 0; i < 3; i++) if (abs(kSizes[i] - v) < abs(kSizes[best] - v)) best = i;
    g_sizeIdx = best;
    applyFont(); saveFontPrefs(); relayout(); showCurrentPage();
    Serial.printf("[fsize] 字号 %dpx, %d 行/页\n", kSizes[g_sizeIdx], pageRows());
  } else if (c == "lex") {
    int v = arg.length() ? arg.toInt() : g_lineExtra;
    if (v < 0) v = 0;
    if (v > 12) v = 12;
    g_lineExtra = v;
    saveFontPrefs();
    relayout();
    showCurrentPage();
    Serial.printf("[lex] 行距 %dpx, 行高 %d, %d 行/页\n", g_lineExtra, pageLineH(), pageRows());
  } else if (c == "font" || c == "size") {
    // font <0-2> | size <16|20|24>  —— 调试用
    if (c == "font") { int v = arg.toInt(); if (v < 0) v = 0; if (v > 3) v = 3; g_fontIdx = v; }
    else { int v = arg.toInt(), best = 0;
           for (int i = 0; i < 3; i++) if (abs(kSizes[i] - v) < abs(kSizes[best] - v)) best = i;
           g_sizeIdx = best; }
    applyFont(); saveFontPrefs(); relayout(); showCurrentPage();
    Serial.printf("[ui] 字体=%s 字号=%dpx\n", kFontNames[g_fontIdx], kSizes[g_sizeIdx]);
  } else if (c == "guide") {
    g_prefs.begin("reader", false);
    g_prefs.putBool("guided", false);
    g_prefs.end();
    g_needGuide = true;
    g_guideStep = 0;
    g_scr = SCR_GUIDE;
    drawGuide();
    Serial.println("[guide] 已回到引导第一步");
  } else if (c == "menu") {
    g_scr = SCR_MENU; g_menuMsg = "菜单"; drawMenu(-1);
  } else if (c == "pins") {
    scanPins();
  } else if (c == "blon") {
    ledcDetachPin(BL_PIN);
    pinMode(BL_PIN, OUTPUT);
    digitalWrite(BL_PIN, HIGH);      // 恒定高电平, 不走 PWM
    Serial.println("[blon] GPIO48 恒定高电平(非 PWM)");
  } else if (c == "bloff") {
    ledcDetachPin(BL_PIN);
    pinMode(BL_PIN, OUTPUT);
    digitalWrite(BL_PIN, LOW);
    Serial.println("[bloff] GPIO48 拉低");
  } else if (c == "blfreq") {
    int f = arg.length() ? arg.toInt() : 1000;
    ledcSetup(BL_LEDC_CH, f, 10);       // 10 位分辨率, 占空比 0..1023
    ledcAttachPin(BL_PIN, BL_LEDC_CH);
    ledcWrite(BL_LEDC_CH, 512);
    Serial.printf("[blfreq] GPIO%d PWM = %dHz, 10bit, 占空比 50%%\n", BL_PIN, f);
  } else if (c == "blraw") {
    int d = arg.length() ? arg.toInt() : 512;
    ledcWrite(BL_LEDC_CH, d);
    Serial.printf("[blraw] 占空比 = %d / 1023\n", d);
  } else if (c == "blink") {
    int pin = arg.length() ? arg.toInt() : 48;
    Serial.printf("[blink] GPIO%d 闪五下\n", pin);
    Serial.flush();
    ledcSetup(5, 5000, 8);
    ledcAttachPin(pin, 5);
    for (int k = 0; k < 5; k++) {
      ledcWrite(5, 128);
      delay(500);
      ledcWrite(5, 0);
      delay(500);
    }
    ledcDetachPin(pin);
    Serial.println("[blink] 结束");
    Serial.flush();
  } else if (c == "bltest") {
    const uint8_t pins[] = {14, 15, 16, 17, 18};
    int n = 0;
    for (uint8_t pin : pins) {
      n++;
      Serial.printf("[bltest] 第 %d 个: GPIO%d 闪三下\n", n, pin);
      Serial.flush();
      ledcSetup(4, 5000, 8);
      ledcAttachPin(pin, 4);
      for (int k = 0; k < 3; k++) {
        ledcWrite(4, 128);
        delay(600);
        ledcWrite(4, 0);
        delay(400);
      }
      ledcDetachPin(pin);
      pinMode(pin, INPUT);
      delay(1500);
    }
    Serial.println("[bltest] 结束, 请报告第几个亮了");
    Serial.flush();
  } else if (c == "blpin") {
    int pin = arg.toInt();
    Serial.printf("[blpin] 拉高 GPIO%d 3 秒, 看前光是否亮起\n", pin);
    Serial.flush();
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
    delay(3000);
    digitalWrite(pin, LOW);
    pinMode(pin, INPUT);
  } else if (c == "pwmpin") {
    // pwmpin <gpio> <duty0-255>: 用 LEDC 低占空比试脚, 不先 pinMode(避免重复配置)
    int pin = arg.toInt();
    int duty = arg.indexOf(' ') >= 0 ? arg.substring(arg.indexOf(' ') + 1).toInt() : 13;
    if (duty < 0) duty = 0;
    if (duty > 255) duty = 255;
    Serial.printf("[pwmpin] GPIO%d 占空比 %d/255, 3 秒\n", pin, duty);
    Serial.flush();
    ledcSetup(7, 5000, 8);
    ledcAttachPin(pin, 7);
    ledcWrite(7, duty);
    Serial.println("[pwmpin] 已输出");
    Serial.flush();
    delay(3000);
    ledcWrite(7, 0);
    ledcDetachPin(pin);
    pinMode(pin, INPUT);
    Serial.println("[pwmpin] 结束");
  } else if (c == "bl30") {
    Serial.println("[bl30] 拉高 GPIO30 两秒(期间不访问 flash)");
    Serial.flush();
    pinMode(30, OUTPUT);
    digitalWrite(30, HIGH);
    delay(2000);
    digitalWrite(30, LOW);
  } else if (c == "blsweep") {
    const uint8_t pins[] = {31, 21, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 14, 15, 16, 17, 18, 30};
    Serial.println("[blsweep] 开始逐个拉高 1.2 秒, 注意看哪一下前光亮");
    for (uint8_t pin : pins) {
      Serial.printf("[blsweep] 现在试 GPIO%d\n", pin);
      Serial.flush();
      pinMode(pin, OUTPUT);
      digitalWrite(pin, HIGH);
      delay(1200);
      digitalWrite(pin, LOW);
      pinMode(pin, INPUT);
      delay(200);
    }
    Serial.println("[blsweep] 结束");
  } else if (c == "i2c") {
    pinMode(45, OUTPUT);      // TOUCH_PWR
    digitalWrite(45, HIGH);
    delay(100);
    Wire.begin(12, 13);       // SDA=12 SCL=13
    Wire.setClock(100000);
    int n = 0;
    for (uint8_t a = 0x08; a < 0x78; a++) {
      Wire.beginTransmission(a);
      if (Wire.endTransmission() == 0) {
        Serial.printf("[i2c] 发现设备 0x%02X\n", a);
        n++;
      }
    }
    Serial.printf("[i2c] 扫描完成, 共 %d 个设备\n", n);
  } else if (c == "bl") {
    int v = arg.toInt();
    Serial.printf("[bl] GPIO31 = %d\n", v);
    Serial.flush();
    pinMode(31, OUTPUT);
    digitalWrite(31, v ? HIGH : LOW);
    Serial.printf("[bl] 已设置 GPIO31=%d, 现在看屏幕是否变亮\n", v);
    Serial.flush();
  } else if (c == "lightpin") {
    int pin = arg.toInt();
    Serial.printf("[light] 试 GPIO%d\n", pin);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
    Serial.printf("[light] GPIO%d 已拉高\n", pin);
  } else if (c == "demo") {
    g_chapter = String(SAMPLE_TEXT);
    int n = layoutPages(g_ft, g_chapter, &g_pages);
    g_haveText = n > 0;
    g_pageIdx = 0;
    Serial.printf("[demo] 载入内置正文 %u 字节, %d 页\n", (unsigned)g_chapter.length(), n);
    showCurrentPage();
  } else if (c == "part") {
    epdSetPartial(arg.toInt());
    Serial.printf("[part] 局部刷新 %s\n", arg.toInt() ? "开" : "关(整屏)");
  } else if (c == "same") {
    epdSetSamePlane(arg.toInt());
    Serial.printf("[same] 两平面同帧 = %d\n", arg.toInt() ? 1 : 0);
  } else if (c == "swap") {
    epdSetSwap(arg.toInt());
    Serial.printf("[swap] 平面交换 = %d\n", arg.toInt() ? 1 : 0);
  } else if (c == "strong") {
    epdSetPartialStrong(arg.toInt());
    Serial.printf("[strong] 局部刷新用%s波形\n", arg.toInt() ? "全长" : "短脉冲");
  } else if (c == "winunit") {
    epdSetWinUnit(arg.toInt());
    Serial.printf("[winunit] 窗口 X 单位 = %s\n", arg.toInt() ? "字节" : "像素");
  } else if (c == "wtest2") {
    // wtest2 <x0> <w> <y0> <h>
    int v[4] = {0, 120, 100, 64};
    int pos = 0, idx = 0;
    while (idx < 4 && pos < (int)arg.length()) {
      int sp = arg.indexOf(' ', pos);
      if (sp < 0) sp = arg.length();
      v[idx++] = arg.substring(pos, sp).toInt();
      pos = sp + 1;
    }
    epdWindowTest2(v[0], v[1], v[2], v[3]);
  } else if (c == "wintest") {
    epdWindowTest(arg.toInt() ? arg.toInt() : 8);
  } else if (c == "oldplane") {
    epdSetSendOld(arg.toInt());
    Serial.printf("[oldplane] 发旧图平面 = %d\n", arg.toInt() ? 1 : 0);
  } else if (c == "prpt") {
    epdSetPartialRepeat(arg.toInt());
    Serial.printf("[prpt] 局部刷新轮数 = %d\n", arg.toInt());
  } else if (c == "winfull") {
    epdSetWinFull(arg.toInt());
    Serial.printf("[winfull] 窗口 = %s\n", arg.toInt() ? "整屏" : "自动");
  } else if (c == "win") {
    epdSetWinOrder(arg.toInt());
    Serial.printf("[win] 窗口字节序 = %d\n", arg.toInt() ? 1 : 0);
  } else if (c == "diff") {
    epdSetDiff(arg.toInt());
    Serial.printf("[diff] %s\n", arg.toInt() ? "差分快刷(可能错位)" : "每页全刷(稳)");
  } else if (c == "gpio") {
    int sp2 = arg.indexOf(' ');
    int pin = sp2 < 0 ? arg.toInt() : arg.substring(0, sp2).toInt();
    int val = sp2 < 0 ? 1 : arg.substring(sp2 + 1).toInt();
    pinMode(pin, OUTPUT);
    digitalWrite(pin, val);
    Serial.printf("[gpio] GPIO%d = %d\n", pin, val);
  } else if (c == "mode") {
    epdSetMode(arg.toInt());
    Serial.printf("[mode] %s\n", arg.toInt() == 0 ? "单平面2bpp(旧)" : "双平面1bpp(原厂)");
    epdClear(EPD_WHITE);
    showCurrentPage();
  } else if (c == "spd") {
    int khz = arg.length() ? arg.toInt() : 1000;
    epdSetSpeed(khz * 1000);
    epdClear(EPD_WHITE);
    showCurrentPage();
  } else if (c == "clean") {
    Serial.println("[clean] 全黑 -> 全白 -> 内容");
    epdClear(EPD_BLACK);
    epdClear(EPD_WHITE);
    showCurrentPage();
    Serial.println("[clean] 完成");
  } else if (c == "kb") {
    kbOpen(arg == "host" ? KB_HOST : KB_SSID, arg == "host" ? (g_host + ":" + String(g_port)).c_str() : "");
  } else if (c == "lsleep") {
    // 测试深睡+唤醒链路: 跳过 USB 检查, 并且 5 秒后定时自动醒(否则插着 USB 没法按键)
    g_lightSleepOffForTest = true;
    esp_sleep_enable_timer_wakeup(5ULL * 1000000ULL);
    powerEnterSleep();
  } else if (c == "netlog") {
    // 卡死/连不上时我不在串口边上, 这里读的是设备自己落盘的最后 8 条现场
    Preferences p;
    if (!p.begin("diag", true)) { Serial.println("[diag] 打不开"); return; }
    int n = p.getInt("n", 0);
    int cnt = n < 8 ? n : 8;
    Serial.printf("[diag] 共记录 %d 条, 显示最近 %d 条\n", n, cnt);
    for (int i = n - cnt; i < n; i++) {
      char key[8];
      snprintf(key, sizeof(key), "e%d", i % 8);
      Serial.printf("[diag] %s\n", p.getString(key, "(空)").c_str());
    }
    p.end();
  } else if (c == "netlogclear") {
    Preferences p;
    if (!p.begin("diag", false)) return;
    p.clear();
    p.end();
    Serial.println("[diag] 已清空");
  } else if (c == "heapinfo") {
    // 分块明细: 只报总量分不清"泄漏"和"碎片", 这里能看到块数与最大块
    heap_caps_print_heap_info(MALLOC_CAP_8BIT);
    logHeap("heapinfo");
  } else if (c == "socks") {
    // 能创建几个 socket = lwIP 还剩几个 netconn 槽位。这个数和堆总量分开看,
    // 才能分清"建连失败"是 socket 被占满还是碎片导致分配不出结构。
    int n = 0;
    for (; n < 200; n++) {
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd < 0) break;
      close(fd);
    }
    Serial.printf("[sock] 可建 %d 个 (errno=%d) ", n, errno);
    logHeap("sock");
  } else if (c == "tcp") {
    // tcp <ip:port>: 直接测一次 TCP 连接, 打印耗时/错误
    int col = arg.indexOf(':');
    String h = col < 0 ? arg : arg.substring(0, col);
    int pt = col < 0 ? 1122 : arg.substring(col + 1).toInt();
    WiFiClient c;
    uint32_t t0 = millis();
    errno = 0;
    bool ok = c.connect(h.c_str(), pt, 3000);
    int e = errno;
    Serial.printf("[tcp] %s:%d -> %s 用时 %lu ms errno=%d\n", h.c_str(), pt, ok ? "通" : "失败",
                  (unsigned long)(millis() - t0), e);
    if (ok) c.stop();
  } else if (c == "wc") {
    g_wForceDirect = true;          // 用已保存的密码直连当前网络(跳过退避)
    Serial.println(wifiConnect() ? "[wifi] 已连上" : "[wifi] 连不上");
    wifiApplyHost(g_wCur);
  } else if (c == "wifilist") {
    for (int i = 0; i < g_wCount; i++)
      Serial.printf("[wifi] #%d %-16s %s%s\n", i, g_wSsid[i].c_str(),
                    g_wHost[i].length() ? (g_wHost[i] + ":" + String(g_wPort[i])).c_str()
                                        : "(未配地址)",
                    i == g_wCur ? " <-当前" : "");
  } else if (c == "progclear") {
    g_progN = 0;
    progPersist();
    Serial.println("[prog] 已清空进度表");
  } else if (c == "proglist") {
    Serial.printf("[prog] %d 本\n", g_progN);
    for (int i = 0; i < g_progN; i++)
      Serial.printf("[prog]  #%d hash=0x%08x ch=%d pg=%d\n", i, (unsigned)g_prog[i].hash,
                    g_prog[i].ch, g_prog[i].pg);
  } else if (c == "blcomp") {
    if (arg.length()) {
      int p10 = (int)(arg.toFloat() * 10 + 0.5f);
      if (p10 < 0) p10 = 0;
      if (p10 > 600) p10 = 600;
      g_blComp10 = p10;
      g_blComp = p10 / 10;
      g_prefs.begin("reader", false);
      g_prefs.putInt("blcomp10", p10);
      g_prefs.end();
    }
    Serial.printf("[blcomp] 刷新期前光补偿 = %d.%d%%\n", g_blComp10 / 10, g_blComp10 % 10);
  } else if (c == "bshape") {
    int sp = arg.indexOf(' ');
    if (sp > 0) {
      g_blPeakK10 = arg.substring(0, sp).toInt();
      g_blPeakMs = arg.substring(sp + 1).toInt();
      g_prefs.begin("reader", false);
      g_prefs.putInt("blk10", g_blPeakK10);
      g_prefs.putInt("blms", g_blPeakMs);
      g_prefs.end();
    }
    Serial.printf("[bshape] 前段 %.1fx 持续 %d ms (基准 %d.%d%%)\n", g_blPeakK10 / 10.0,
                  g_blPeakMs, g_blComp10 / 10, g_blComp10 % 10);
  } else if (c == "pwr") {
    int sp2 = arg.indexOf(' ');
    int a = sp2 < 0 ? g_vdh : (int)strtol(arg.substring(0, sp2).c_str(), nullptr, 0);
    int b = sp2 < 0 ? g_vdl : (int)strtol(arg.substring(sp2 + 1).c_str(), nullptr, 0);
    epdSetPwr(a, b);
  } else if (c == "psr2") {
    epdSetPsr2((int)strtol(arg.c_str(), nullptr, 0));
  } else if (c == "vd") {
    epdSetVdcs(arg.toInt());
  } else if (c == "tscan" || c == "tscan1") {
    // CH442E 的 EN# 接 TOUCH_PWR(GPIO45): 低电平才把触摸总线接到主 I2C
    int lvl = (c == "tscan") ? LOW : HIGH;
    pinMode(45, OUTPUT); digitalWrite(45, lvl);
    delay(300);
    Wire.begin(13, 12, 100000);          // SDA=13 SCL=12
    Serial.printf("[tscan] TOUCH_PWR=%s, 扫描 0x08..0x77\n", lvl == LOW ? "LOW(接通)" : "HIGH");
    int n = 0;
    for (int a = 0x08; a < 0x78; a++) {
      Wire.beginTransmission(a);
      if (Wire.endTransmission() == 0) { Serial.printf("[tscan] 应答 0x%02X\n", a); n++; }
    }
    Serial.printf("[tscan] 共 %d 个设备\n", n);
    Wire.end();
  } else if (c == "tgate") {
    g_touchIntGate = arg.toInt() ? 1 : 0;
    Serial.printf("[tgate] INT 门控 = %s\n", g_touchIntGate ? "开" : "关");
  } else if (c == "tmon") {
    // tmon <秒>: 连续读触摸并打印解析出的 x/y (FT6x36 寄存器映射)
    int sec = arg.toInt() > 0 ? arg.toInt() : 10;
    if (sec > 60) sec = 60;
    pinMode(45, OUTPUT); digitalWrite(45, LOW);
    delay(200);
    Wire.begin(13, 12, 100000);
    Serial.printf("[tmon] 监视 %d 秒, 请依次触摸 左上/右上/左下/右下\n", sec);
    uint32_t t0 = millis();
    int lastN = -1, lastX = -1, lastY = -1;
    while (millis() - t0 < (uint32_t)sec * 1000) {
      Wire.beginTransmission(0x2E); Wire.write((uint8_t)0);
      if (Wire.endTransmission(false) == 0 && Wire.requestFrom((uint8_t)0x2E, (uint8_t)8) == 8) {
        uint8_t b[8];
        for (int i = 0; i < 8; i++) b[i] = Wire.read();
        int n = b[2] & 0x0F;
        int x = ((b[3] & 0x0F) << 8) | b[4];
        int y = ((b[5] & 0x0F) << 8) | b[6];
        if (n != lastN || (n > 0 && (abs(x - lastX) > 2 || abs(y - lastY) > 2))) {
          Serial.printf("[touch] n=%d x=%d y=%d  raw=%02X %02X %02X %02X\n", n, x, y, b[3], b[4], b[5], b[6]);
          lastN = n; lastX = x; lastY = y;
        }
      }
      delay(30);
    }
    Serial.println("[tmon] 结束");
    Wire.end();
  } else if (c == "tread") {
    // tread <addr> <reg> <n>
    int v[3] = {0x2E, 0, 8}, pos = 0, idx = 0;
    while (idx < 3 && pos < (int)arg.length()) {
      int sp = arg.indexOf(' ', pos);
      if (sp < 0) sp = arg.length();
      v[idx++] = (int)strtol(arg.substring(pos, sp).c_str(), nullptr, 0);
      pos = sp + 1;
    }
    pinMode(45, OUTPUT); digitalWrite(45, LOW);
    delay(200);
    Wire.begin(13, 12, 100000);
    Wire.beginTransmission(v[0]); Wire.write(v[1]);
    uint8_t err = Wire.endTransmission(false);
    int got = Wire.requestFrom((uint8_t)v[0], (uint8_t)v[2]);
    Serial.printf("[tread] 0x%02X reg 0x%02X err=%u got=%d:", v[0], v[1], err, got);
    while (Wire.available()) Serial.printf(" %02X", Wire.read());
    Serial.println();
    Wire.end();
  } else if (c == "tse") {
    epdSetTse(arg.toInt());
  } else if (c == "cal") {
    // cal <白slot0> <白slot1> <黑slot0> <黑slot1>   帧数 0-15, 0=该slot空转
    int v[5] = {7, 7, 7, 7, 1}, pos = 0, idx = 0;
    while (idx < 5 && pos < (int)arg.length()) {
      int sp = arg.indexOf(' ', pos);
      if (sp < 0) sp = arg.length();
      int x = arg.substring(pos, sp).toInt();
      v[idx++] = x < 0 ? 0 : (x > 15 ? 15 : x);
      pos = sp + 1;
    }
    g_calW[0] = v[0]; g_calW[1] = v[1];
    g_calB[0] = v[2]; g_calB[1] = v[3];
    g_calD = v[4] < 0 ? 0 : (v[4] > 15 ? 15 : v[4]);
    epdBuildLut();
    epdSetLut(1);
  } else if (c == "lut") {
    epdSetLut(arg.toInt());
    Serial.printf("[lut] 切到第 %d 组, 重新绘制\n", arg.toInt() == 2 ? 2 : 1);
    epdClear(EPD_WHITE);
    showCurrentPage();
  } else if (c == "fill") {
    int v = arg.length() ? arg.toInt() : 0;
    Serial.printf("[fill] 整屏发送 2bpp 值 %d (0=黑 1=白 2=黄 3=红)\n", v);
    epdClear((uint8_t)v);
  } else if (c == "probe") {
    epdProbe();
  } else if (c == "redraw") {
    showCurrentPage();
  } else if (c == "test") {
    Serial.println("[test] 四色测试: 全屏上白下黑");
    memset(g_fb, 0, sizeof(g_fb));
    for (int y = EPD_H / 2; y < EPD_H; y++)
      for (int x = 0; x < EPD_STRIDE; x++) g_fb[y * EPD_STRIDE + x] = 0xFF;
    epdDisplay(g_fb);
  } else {
    Serial.println("未知命令, 输入 help");
  }
}

static String g_serialBuf;

static void pollSerial() {
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\r') continue;
    if (ch == '\n') {
      handleCommand(g_serialBuf);
      g_serialBuf = "";
    } else if (g_serialBuf.length() < 512) {
      g_serialBuf += ch;
    }
  }
}

// ---------------- 按键 ----------------
struct Btn {
  uint8_t pin;
  bool last;
  uint32_t tPress;
  bool longFired;
};
static Btn g_btns[3] = {{PIN_KEY_LOCK, true, 0, false}, {PIN_KEY1, true, 0, false},
                        {PIN_KEY2, true, 0, false}};

// ---- 输入事件队列 ----
// 刷新一次要 230ms, 这期间 loop 不跑轮询; 于是把"采样"和"执行"拆开:
// 刷新等待里只采样并入队, 刷新结束再统一执行 —— 快速连点就不会丢。
struct TapEv { int16_t x, y, dx, dy; uint16_t dur; };
struct KeyEv { uint8_t idx; uint8_t kind; };   // kind: 0=短按 1=长按
static TapEv g_tapQ[6]; static volatile int g_tapN = 0;
static KeyEv g_keyQ[8]; static volatile int g_keyN = 0;

static void pushTap(int x, int y, int dx, int dy, uint32_t dur) {
  if (g_tapN >= 6) return;                      // 队列满就丢最新的
  g_tapQ[g_tapN++] = {(int16_t)x, (int16_t)y, (int16_t)dx, (int16_t)dy, (uint16_t)dur};
}
static void pushKey(int idx, int kind) {
  if (g_keyN >= 8) return;
  g_keyQ[g_keyN++] = {(uint8_t)idx, (uint8_t)kind};
}

static void pollTouch();
static void pollButtons();

// 刷新等待里只用这个: 采样入队, 绝不触发界面动作(否则会在刷新中途重入 EPD)
static void inputSample() {
  pollButtons();
  pollTouch();
}

static void pollButtons() {
  uint32_t now = millis();
  // 深睡是"按键唤醒 = 重新开机": 用户手指还压在那颗键上, 不处理的话会被当成一次正常按键,
  // 醒来顺手翻一页。这里一直吞掉, 直到三个键都松开为止。
  if (g_ignoreKeyUntilRelease) {
    bool anyLow = false;
    for (int i = 0; i < 3; i++) {
      bool v = digitalRead(g_btns[i].pin);
      g_btns[i].last = v;
      if (v == LOW) anyLow = true;
    }
    if (!anyLow) g_ignoreKeyUntilRelease = false;
    return;
  }
  for (int i = 0; i < 3; i++) {
    bool v = digitalRead(g_btns[i].pin);
    if (v != g_btns[i].last) {
      if (v == LOW) {
        if (powerIsAsleep()) { wakeUp(); g_btns[i].last = v; continue; }
        powerActivity();
        g_btns[i].tPress = now;
        g_btns[i].longFired = false;
        Serial.printf("[key] %d 按下\n", i);
      } else {
        if (powerIsAsleep()) { g_btns[i].last = v; continue; }   // 睡眠中松手不动作
        if (!g_btns[i].longFired) pushKey(i, 0);                 // 短按入队
        g_btns[i].last = v;
        continue;
      }
    }
    if (v == LOW && !g_btns[i].longFired && now - g_btns[i].tPress > 550) {
      g_btns[i].longFired = true;
      pushKey(i, 1);                                             // 长按入队
    }
    g_btns[i].last = v;
  }
}

// 按键事件执行(从队列里取, 刷新期间按下的也不会丢)
static void handleKey(int i, int kind) {
  if (kind == 0) {
    Serial.printf("[key] %d 短按\n", i);
    if (i == 0) confirmSel();          // 第三个键: 短按 = 确认
    else stepScreen(i == 2 ? +1 : -1);
    return;
  }
  Serial.printf("[key] %d 长按\n", i);
  if (i == 0) goBack();                        // 第三个键: 长按 = 返回
  else if (i == 1) powerEnterSleep();          // 长按上翻键: 息屏
  else if (g_scr == SCR_READ) jumpChapter(+1); // 正文页: 下一章
  else turnPage(+1);                           // 书架/目录: 整屏翻
}

// ---------------- 启动 ----------------
static bool wifiTryOne(const String &ssid, const String &pass, int timeoutMs) {
  if (!ssid.length()) return false;
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());
  Serial.printf("[wifi] 尝试 %s", ssid.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < (uint32_t)timeoutMs) {
    if (g_epdPump) g_epdPump();     // 别让联网把触摸采样也停了
    delay(200);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    // 关掉射频省电(modem sleep): 让射频周期性休眠会让 AP/手机把连接判成空闲并重置。
    // 实测同一台 Mac 连同一服务 20/20 成功, 设备却频繁 ECONNRESET(-5/errno=104),
    // 关掉省电是这一类"连接莫名其妙的被掐"的首选解法。代价是功耗略增。
    WiFi.setSleep(false);
    Serial.printf("[wifi] 成功 ssid=%s ip=%s rssi=%d\n", ssid.c_str(),
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return true;
  }
  Serial.printf("[wifi] %s 连不上\n", ssid.c_str());
  WiFi.disconnect(true);
  delay(100);
  return false;
}

// 失败退避: 5 / 10 / 20 分钟, 上限 30 分钟; 成功一次清零。
// 目的: 附近没有已存网络时不要反复开射频去试, 那是纯耗电。
static uint32_t g_wifiRetryAt = 0;
static int g_wifiFail = 0;

static bool wifiBackingOff() {
  return g_wifiRetryAt && (int32_t)(millis() - g_wifiRetryAt) < 0;
}

static void wifiNoteFail() {
  g_wifiFail++;
  int mins = 5;
  for (int i = 1; i < g_wifiFail && mins < 30; i++) mins *= 2;
  if (mins > 30) mins = 30;
  g_wifiRetryAt = millis() + (uint32_t)mins * 60000UL;
  Serial.printf("[wifi] 连续第 %d 次失败, %d 分钟内不再开射频\n", g_wifiFail, mins);
}

// 后台异步联网: WiFi.begin 立刻返回, 状态在 loop 里轮询 —— 和画屏真正并行
static bool g_wifiConnecting = false;
static uint32_t g_wifiConnStart = 0;
static int g_wifiConnIdx = -1;

static void wifiBeginAsync(int i) {
  if (g_wifiConnecting || i < 0 || i >= g_wCount) return;
  if (!g_wSsid[i].length()) return;
  if (wifiBackingOff()) return;
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false);
  WiFi.begin(g_wSsid[i].c_str(), g_wPass[i].c_str());
  g_wifiConnecting = true;
  g_wifiConnStart = millis();
  g_wifiConnIdx = i;
  g_wifiOff = false;
  Serial.printf("[wifi] 后台开始连接 %s\n", g_wSsid[i].c_str());
}

static void wifiAsyncTick() {
  if (!g_wifiConnecting) return;
  if (WiFi.status() == WL_CONNECTED) {
    g_wifiConnecting = false;
    Serial.printf("[wifi] 后台已连上 ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(),
                  WiFi.RSSI());
    WiFi.setSleep(false);
    wifiApplyHost(g_wifiConnIdx);
    g_wifiFail = 0;
    g_wifiRetryAt = 0;
    ensureNtp();
    return;
  }
  if (millis() - g_wifiConnStart > 15000) {
    g_wifiConnecting = false;
    Serial.println("[wifi] 后台连接超时");
    WiFi.disconnect(true);
    wifiNoteFail();
  }
}

static void wifiApplyHost(int i) {
  if (i < 0 || i >= g_wCount) return;
  if (g_wHost[i].length()) {
    g_host = g_wHost[i];
    g_port = g_wPort[i] > 0 ? g_wPort[i] : LEGADO_PORT;
    Serial.printf("[wifi] 本网络阅读服务 %s:%d\n", g_host.c_str(), g_port);
  } else {
    g_host = "";                       // 还没配过: 别拿上一个网络的地址去连
    g_port = LEGADO_PORT;
    Serial.printf("[wifi] 本网络还没配阅读服务地址 (ssid=%s)\n", g_wSsid[i].c_str());
  }
}

static bool wifiConnect() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (g_wForceDirect && g_wCur >= 0 && g_wCur < g_wCount) {
    g_wForceDirect = false;
    int i = g_wCur;
    Serial.printf("[wifi] 直连刚选的 %s\n", g_wSsid[i].c_str());
    if (wifiTryOne(g_wSsid[i], g_wPass[i], 10000)) {
      g_wifiFail = 0;
      g_wifiRetryAt = 0;
      wifiApplyHost(i);
      ensureNtp();
      return true;
    }
    Serial.printf("[wifi] %s 连不上\n", g_wSsid[i].c_str());
    wifiNoteFail();
    return false;
  }
  if (g_wCount == 0) {
    Serial.println("[wifi] 没有凭据, 请用: wifi <ssid> <password> 或在设置里扫描选网");
    return false;
  }
  if (wifiBackingOff()) {
    Serial.printf("[wifi] 退避中, 还有 %lu 秒\n",
                  (unsigned long)((g_wifiRetryAt - millis()) / 1000));
    return false;
  }

  // 先扫一遍(约 1~3 秒), 只连"确实在附近"的那个 —— 比逐个硬连(每个 8 秒)省得多
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true);
  delay(60);
  int n = WiFi.scanNetworks();
  int best = -1, bestScore = -1000;
  for (int k = 0; k < g_wCount; k++) {
    for (int i = 0; i < n; i++) {
      if (WiFi.SSID(i) == g_wSsid[k]) {
        int rssi = WiFi.RSSI(i);
        int score = rssi + (k == g_wCur ? 10 : 0);   // 上次成功的略优先
        Serial.printf("[wifi]   可见 %s rssi=%d%s\n", g_wSsid[k].c_str(), rssi,
                      k == g_wCur ? " (当前)" : "");
        if (score > bestScore) { bestScore = score; best = k; }
        break;
      }
    }
  }
  WiFi.scanDelete();
  if (best < 0) {
    Serial.printf("[wifi] 扫描到 %d 个网络, 但已存的 %d 个都不在附近, 不连\n", n, g_wCount);
    WiFi.mode(WIFI_OFF);
    wifiNoteFail();
    return false;
  }

  if (!wifiTryOne(g_wSsid[best], g_wPass[best], 8000)) {
    WiFi.mode(WIFI_OFF);
    wifiNoteFail();
    return false;
  }
  if (best != g_wCur) {
    Serial.printf("[wifi] 切到 #%d %s, 记为当前\n", best, g_wSsid[best].c_str());
    saveWifi(g_wSsid[best], g_wPass[best]);
  }
  // 阅读服务地址是"每个网络一份": 连上哪个网络就用它自己的地址
  wifiApplyHost(best);
  g_wifiFail = 0;
  g_wifiRetryAt = 0;
  ensureNtp();
  return true;
}

static bool touchInit();   // 定义在 loop 之前, setup 里先调用
extern int g_tsX0, g_tsX1, g_tsY0, g_tsY1;

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== 墨水屏追更固件 v0.1 ===");
  pinMode(PIN_KEY_LOCK, INPUT_PULLUP);
  pinMode(PIN_KEY1, INPUT_PULLUP);
  pinMode(PIN_KEY2, INPUT_PULLUP);

  loadState();                       // 先读出字体/字号设置
  g_epdPump = inputSample;   // 刷新等待期间保持输入采样, 避免连点被吞
  cacheInit();
  powerInit((uint32_t)g_sleepMin * 60000UL);
  if (!applyFont()) {
    Serial.println("[boot] 致命: 字库分区缺失/损坏");
    Serial.println("[boot] 请写入字库: esptool write-flash 0x610000 font.bin");
    epdClear(EPD_BLACK);  // 黑屏提示, 不进入渲染路径
    while (true) {
      delay(2000);
      Serial.println("[boot] 等待字库分区... (需要重新烧录并复位)");
    }
  }
  // 原厂全程拉高 GPIO10(疑似电源保持轨), 我们照做
  pinMode(10, OUTPUT);
  digitalWrite(10, HIGH);
  Serial.printf("[mem] 启动初 heap=%u\n", (unsigned)ESP.getFreeHeap());
  epdBuildLut();
  epdInit();
  Serial.println("[boot] A 屏初始化完成");
  g_prefs.begin("reader", true);
  g_lightPct = g_prefs.getInt("light", 100);
  g_blComp10 = g_prefs.getInt("blcomp10", g_blComp10);      // 0.1% 级持久化
  g_blPeakK10 = g_prefs.getInt("blk10", g_blPeakK10);       // 两段式参数也要持久化
  g_blPeakMs = g_prefs.getInt("blms", g_blPeakMs);
  g_prefs.end();
  // 前光常亮: GPIO48 由 LEDC 通道 6 驱动
  ledcSetup(BL_LEDC_CH, 5000, 10);   // 10 位: 前光 0.1% 可调
  ledcAttachPin(BL_PIN, BL_LEDC_CH);
  applyLight(g_lightPct);
  Serial.printf("[boot] B 前光 GPIO%d = %d%%\n", BL_PIN, g_lightPct);
  touchInit();
  Serial.printf("[touch] 标定 x%d..%d y%d..%d\n", g_tsX0, g_tsX1, g_tsY0, g_tsY1);
  Serial.printf("[mem] 屏+触摸后 heap=%u\n", (unsigned)ESP.getFreeHeap());
  loadWifi();
  Serial.printf("[mem] 凭据+进度后 heap=%u\n", (unsigned)ESP.getFreeHeap());
  Serial.println("[boot] D wifi 凭据读完");
  Serial.println("[boot] E 阅读状态已读(见上)");
  {   // 是从深睡被按键叫醒的, 还是普通上电: 两种情况都回到上次位置, 但日志要能分清
    esp_sleep_wakeup_cause_t wc = esp_sleep_get_wakeup_cause();
    if (wc == ESP_SLEEP_WAKEUP_EXT1) {
      uint64_t mask = esp_sleep_get_ext1_wakeup_status();
      Serial.printf("[power] 深睡唤醒, 按键 mask=0x%llx\n", (unsigned long long)mask);
      g_ignoreKeyUntilRelease = true;   // 别让唤醒那一下变成翻页
    } else if (wc != ESP_SLEEP_WAKEUP_UNDEFINED) {
      Serial.printf("[power] 唤醒原因=%d (非按键)\n", (int)wc);
    }
  }
  {
    // 三块大缓冲必须趁堆还干净的时候一次要到手(此时约 190KB 空闲)。
    // 否则等到读了几十章堆已经碎了再去增长, 只能拿到 8KB 左右的洞 ——
    // 而一份章节 JSON 就要 8.3KB 以上, 于是 ArduinoJson 报 NoMemory,
    // 表现为"翻着翻着每一章都取不出来"。预分配之后这些块永不重分配。
    g_ftBody.reserve(16384);
    g_ftText.reserve(16384);
    g_chapter.reserve(16384);
    Serial.printf("[mem] 预分配正文缓冲: heap=%u max=%u\n", (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  }
  {   // 上次是怎么死的: 卡死/断网时人会直接拔电, 这里把落盘的现场回放一遍
    Preferences dp;
    if (dp.begin("diag", true)) {
      int dn = dp.getInt("n", 0);
      int dc = dn < 8 ? dn : 8;
      if (dc) Serial.printf("[boot] G 上次故障现场 %d 条:\n", dn);
      for (int i = dn - dc; i < dn; i++) {
        char key[8];
        snprintf(key, sizeof(key), "e%d", i % 8);
        Serial.printf("[boot]    %s\n", dp.getString(key, "?").c_str());
      }
      dp.end();
    }
  }
  if (g_wifiSsid.length()) {          // 开机自动连(静默), 连上立刻对时
    Serial.println("[boot] F 开机自动连 WiFi");
    Serial.printf("[mem] 联网前 heap=%u\n", (unsigned)ESP.getFreeHeap());
    wifiEnsure();
    Serial.printf("[mem] 联网后 heap=%u\n", (unsigned)ESP.getFreeHeap());
  } else {
    Serial.println("[boot] F 没有 WiFi 凭据, 等用户在引导里配网");
  }

  g_prefs.begin("reader", true);
  g_needGuide = !g_prefs.getBool("guided", false);
  g_prefs.end();
  if (g_needGuide) {
    Serial.println("[boot] 首次开机, 进入引导");
    g_scr = SCR_GUIDE; g_guideStep = 0;
    drawGuide();
  } else if (g_haveBook) {
    if (loadChapter(g_chIdx)) showCurrentPage();
  } else {
    drawMessage("尚未指定书籍", "串口执行: open <bookUrl>");
  }
  help();
  logHeap("boot");
}

// ---------------- 触摸(FT6x36 @0x2E, 经 CH442E, EN#=GPIO45 低有效) ----------------
// 标定: 实测触摸极值 x 6..237, y 2..399 -> 映射到 240x416
int g_tsX0 = 6, g_tsX1 = 237, g_tsY0 = 2, g_tsY1 = 399;
int g_touchIntGate = 0;      // 默认关: GPIO44 下降沿中断在本板未生效(疑似与 U0RXD 冲突), 开启会漏掉点击
static bool g_touchReady = false;
static bool g_touchDown = false;
static int  g_touchX = 0, g_touchY = 0;
static int  g_tStartX = 0, g_tDx = 0;
static int  g_tStartY = 0, g_tDy = 0;

static uint32_t g_touchT = 0, g_touchLastPoll = 0;
static int  g_intLast = -1;
volatile bool g_touchIrq = false;   // INT 下降沿置位(中断捕获, 避免轮询漏掉短脉冲)
static void IRAM_ATTR touchIsr() { g_touchIrq = true; }


static bool touchInit() {
  pinMode(45, OUTPUT); digitalWrite(45, LOW);   // 供电 + EN# 选中触摸总线
  pinMode(44, INPUT_PULLUP);                    // TOUCH_INT
  attachInterrupt(digitalPinToInterrupt(44), touchIsr, FALLING);
  delay(120);
  Wire.begin(13, 12, 100000);                   // SDA=13 SCL=12
  Wire.beginTransmission(0x2E);
  g_touchReady = (Wire.endTransmission() == 0);
  Serial.printf("[touch] 初始化 %s (0x2E), INT(GPIO44)=%d\n",
                g_touchReady ? "成功" : "失败", digitalRead(44));
  return g_touchReady;
}

static inline int touchMap(int v, int lo, int hi, int n) {
  if (hi <= lo) return 0;
  int r = (v - lo) * n / (hi - lo);
  return r < 0 ? 0 : (r > n - 1 ? n - 1 : r);
}

// hl: 要高亮的行(0=标题, 1..5=菜单项), -1 不高亮
static void drawMenu(int hl) {
  static char valBuf[MENU_ITEMS][12];
  static const char *vals[MENU_ITEMS];
  for (int i = 0; i < MENU_ITEMS; i++) vals[i] = "";
  snprintf(valBuf[4], sizeof(valBuf[4]), "%d 档", g_lightPct / 10);   // 不用百分号: 16px 点阵下 % 糊成一团
  snprintf(valBuf[5], sizeof(valBuf[5]), "%d 档", g_lightPct / 10);
  vals[4] = valBuf[4];
  vals[5] = valBuf[5];

  memset(g_fb, 0, sizeof(g_fb));
  uiTopRender();
  uiFooterRender("", nullptr);
  UiListSpec sp = {g_menuMsg.c_str(), nullptr, kMenuItems, vals, MENU_ITEMS,
                   MENU_ROW_H, 0, 0, hl};
  uiListDraw(g_ftUi, g_fb, sp);
  present();
}

// 休眠: 画海报 + 关前光 + 断射频
static void powerEnterSleep();

// ---------------- WiFi: 按需联网 ----------------
// 一直挂着 WiFi 是待机耗电的主因(20~40mA)。改成"用之前打开, 45 秒没动作就关"。
static void wifiEnsure() {
  // 退避期内直接返回, 连射频都不开(否则待机电流会一直挂着)
  if (WiFi.status() != WL_CONNECTED && wifiBackingOff()) return;
  // 后台已经在连: 等它(最多 8 秒), 不要另起一次扫描
  if (g_wifiConnecting && WiFi.status() != WL_CONNECTED) {
    uint32_t t0 = millis();
    while (g_wifiConnecting && millis() - t0 < 8000) {
      if (g_epdPump) g_epdPump();
      delay(50);
      wifiAsyncTick();
    }
  }
  if (g_wifiOff) { g_wifiOff = false; WiFi.mode(WIFI_STA); }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[wifi] 按需打开");
    wifiConnect();
  }
  WiFi.setSleep(false);        // 传输期关省电, 否则每个数据块之间都要等 DTIM
  ensureNtp();                 // 联上网就对时(默认东八区, ntp.aliyun.com)
  g_wifiIdleDeadline = g_wifiIdleMin > 0 ? millis() + (uint32_t)g_wifiIdleMin * 60000UL : 0;
}

static void wifiIdleTick() {
  if (g_wifiAlwaysOn || g_wifiIdleDeadline == 0) return;
  if ((int32_t)(millis() - g_wifiIdleDeadline) < 0) return;
  if (WiFi.status() != WL_CONNECTED && !g_wifiOff) {
    WiFi.mode(WIFI_OFF);                  // 没连上也要把射频关掉
    g_wifiOff = true;
    g_wifiIdleDeadline = 0;
    Serial.println("[wifi] 空闲, 射频已关");
    return;
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  g_wifiOff = true;
  g_wifiIdleDeadline = 0;
  Serial.printf("[wifi] 空闲 %d 分钟, 射频已关\n", g_wifiIdleMin);
}

// ---------------- 章节缓存 ----------------
static int g_cacheNextIdx = -1, g_cacheLeft = 0;   // 预取队列(章号, 剩余)

static void cacheQueueFrom(int startIdx, int count) {
  if (count <= 0) return;
  g_cacheNextIdx = startIdx;
  g_cacheLeft = count;
  Serial.printf("[cache] 预取排入: 从第 %d 章起 %d 章\n", startIdx + 1, count);
}

// loop 里慢慢喂: 一次一章, 免得卡住交互
// 后台补目录: 只为"底栏要显示章节名"服务, 每轮最多 300ms, 用户一动手就停
static void tocIdleTick() {
  if (!g_tocWanted || powerIsAsleep()) return;
  if (powerIdleMs() < 3000) return;
  static uint32_t last = 0;
  if (millis() - last < 800) return;
  last = millis();
  if (!g_tocOpen || g_tocHttp.getStreamPtr() == nullptr) {
    tocClose();                       // 上一次的流可能已断, 重开
    g_tocBlob = "";
    g_tocOff.clear();
    g_tocDone = false;
    if (!tocOpenStream()) {
      Serial.println("[toc] 后台: 打不开目录流");
      return;
    }
    Serial.printf("[toc] 后台: 开始拉目录(需要 %d 章)\n", g_chIdx + 1);
  }
  if (g_tocDone) {
    Serial.printf("[toc] 后台: 流已结束, 只解析到 %u 章\n", (unsigned)g_tocOff.size());
    g_tocWanted = false;
    return;
  }
  tocPump(g_chIdx + 1, 300);
  Serial.printf("[toc] 后台: 已解析 %u/%d\n", (unsigned)g_tocOff.size(), g_chIdx + 1);
  if ((int)g_tocOff.size() > g_chIdx) {
    g_tocWanted = false;
    {
      String t = stripChapterNo(chapterTitleOf(g_chIdx));
      if (t.length()) { g_curTitle = t; g_curTitleFor = g_chIdx; }
    }
    tocClose();                       // 只需要这一章的标题, 拿到就把整份目录还回堆
    Serial.printf("[toc] 后台补齐到第 %d 章(共 %u 章)\n", g_chIdx + 1, (unsigned)g_tocOff.size());
    // 目录到位后只重画底栏, 用局部刷
    if (g_scr == SCR_READ && g_haveText) showCurrentPage();
  }
}

static void cachePrefetchTick() {
  if (g_cacheLeft <= 0 || g_cacheNextIdx < 0 || powerIsAsleep()) return;
  static uint32_t last = 0;
  if (millis() - last < 1500) return;
  // 关键: 预取是一次同步 HTTP(200~600ms), 会把 loop 卡住。刚才那一下如果撞上翻页,
  // 用户就会感觉"点了没反应"。所以只在**用户已经停手 5 秒**之后才偷偷补缓存。
  if (powerIdleMs() < 5000) return;
  last = millis();
  uint32_t h = cacheBookHash(g_book);
  if (cacheGet(h, (uint16_t)g_cacheNextIdx)) { g_cacheNextIdx++; g_cacheLeft--; return; }
  String keep = g_chapter;                       // 别把正在看的那章覆盖掉
  bool ok = fetchChapter(g_cacheNextIdx);
  g_chapter = keep;
  if (!ok) {
    diagLog("预取失败", g_ftCode);
    g_cacheLeft = 0;
    return;
  }
  if (cachePut(h, (uint16_t)g_cacheNextIdx, g_chapter.c_str(), g_chapter.length()))
    Serial.printf("[cache] 已缓存第 %d 章 %u 字节\n", g_cacheNextIdx + 1, (unsigned)g_chapter.length());
  g_cacheNextIdx++;
  g_cacheLeft--;
}

// 手动下载: 从当前章往后 count 章, 带进度页
static void downloadRange(int count) {
  if (!g_haveBook) { drawMessage("还没有打开的书", nullptr); return; }
  uint32_t h = cacheBookHash(g_book);
  String keep = g_chapter;
  int done = 0;
  for (int i = 0; i < count; i++) {
    int idx = g_chIdx + i;
    if (cacheGet(h, idx)) { done++; continue; }
    if (i % 3 == 0) showBusy("下载", (String(done) + "/" + String(count) + " 章").c_str());
    if (!fetchChapter(idx)) break;
    if (cachePut(h, idx, g_chapter.c_str(), g_chapter.length())) done++;
    Serial.printf("[dl] %d/%d 第 %d 章 %u 字节\n", done, count, idx + 1, (unsigned)g_chapter.length());
  }
  g_chapter = keep;
  int recs = 0, bytes = 0;
  cacheStats(&recs, &bytes);
  drawMessage("下载完成", (String(done) + " 章 / 缓存共 " + String(recs) + " 章").c_str());
}

// ---------------- 休眠/唤醒 ----------------
// 省电的关键: 主控真的停一下。
// 只关屏/关灯/断射频的话主控还在 240MHz 空转(实测约 30mA, 一天掉 700mAh+)。
//
// 用 deep sleep, 唤醒源只保留三个实体键(GPIO0/1/2 都是 RTC 引脚, 能用 ext1 唤醒)。
// 触摸唤醒是故意不要的: 一是容易误触, 二是触摸 INT 在 GPIO44 —— 那不是 RTC 引脚,
// 想留着它就只能退到 light sleep(1mA 级), 砍掉之后能进 deep sleep(0.1mA 级), 省 5 倍。
// 代价: 唤醒等于重新开机, 约 1.5 秒后回到上次阅读的位置。
static void enterDeepSleep() {
  esp_sleep_enable_ext1_wakeup(BIT64(PIN_KEY_LOCK) | BIT64(PIN_KEY1) | BIT64(PIN_KEY2),
                               ESP_EXT1_WAKEUP_ANY_LOW);
  Serial.println("[power] 进深睡, 按任意键唤醒");
  Serial.flush();
  delay(50);
  esp_deep_sleep_start();                  // 不返回
}

static void powerEnterSleep() {
  if (powerIsAsleep()) return;
  Serial.println("[power] 进入休眠");
  powerMarkAsleep();
  g_forceFull = true;
  String prog = g_pages.empty() ? String() : String(g_pageIdx + 1) + "/" + String((int)g_pages.size());
  sleepScreenDraw(g_ftUi, g_fb, g_bookTitle.c_str(),
                  (String("第") + String(g_chIdx + 1) + "章").c_str(),
                  prog.c_str(), readBatteryPct());
  epdDisplay(g_fb);                       // 海报一定整屏刷
  g_forceFull = false;
  g_lightBeforeSleep = g_lightPct;
  saveState();                   // 深睡=断电重启, 睡前必须把进度落到 NVS
  ledcWrite(BL_LEDC_CH, 0);      // 只关灯, 不改用户设定的亮度
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  g_wifiOff = true;
  g_wifiIdleDeadline = 0;
  // 插着 USB 不能睡: light sleep 会让 USB 挂起, 串口断掉(调试/下载时很难受)
  if (!g_lightSleepOffForTest && HWCDC::isConnected()) {
    Serial.println("[power] USB 在位, 不进深睡");
    return;
  }
  enterDeepSleep();
}

static void wakeUp() {
  if (!powerIsAsleep()) return;
  Serial.println("[power] 唤醒");
  powerWake();
  applyLight(g_lightBeforeSleep > 0 ? g_lightBeforeSleep : 100);
  g_lightBeforeSleep = -1;
  // 先画屏(约 330ms), 联网只发起不等待 —— 两件事并行
  g_wakeNoClean = true;      // 唤醒只整刷一次, 不做"黑→白→内容"深清
  g_forceFull = true;
  enterReading();
  wifiBeginAsync(g_wCur);
}

// ---------------- 网络状态 ----------------
static void probeService() {
  wifiEnsure();
  if (WiFi.status() != WL_CONNECTED) { g_svcState = 0; return; }
  WiFiClient c;
  uint32_t t0 = millis();
  bool ok = c.connect(g_host.c_str(), g_port, 1500);
  if (ok) c.stop();
  g_svcState = ok ? 1 : 0;
  Serial.printf("[svc] 阅读服务 %s (TCP %lums)\n", ok ? "在线" : "离线",
                (unsigned long)(millis() - t0));
}

static void scanAps() {
  g_apN = 0;
  g_apSel = -1;
  if (g_wifiOff) { WiFi.mode(WIFI_STA); g_wifiOff = false; }
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n && g_apN < AP_MAX; i++) {
    String ssid = WiFi.SSID(i);
    if (!ssid.length()) continue;
    snprintf(g_apSsid[g_apN], sizeof(g_apSsid[g_apN]), "%s", ssid.c_str());
    g_apRssi[g_apN] = WiFi.RSSI(i);
    g_apEnc[g_apN] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
    g_apN++;
  }
  WiFi.scanDelete();
  Serial.printf("[wifi] 扫描到 %d 个\n", g_apN);
}

// 连接已扫描到的第 i 个网络: 密码沿用 NVS 里保存的(同 SSID 才有效)
static void connectAp(int i) {
  if (i < 0 || i >= g_apN) return;
  String ssid = g_apSsid[i];
  Serial.printf("[wifi] 尝试连接 %s (加密=%d)\n", ssid.c_str(), g_apEnc[i]);
  if (g_apEnc[i]) {
    if (ssid != g_wifiSsid) {           // 没存过这个 SSID 的密码
      Serial.println("[wifi] 该网络没保存过密码, 用串口: wifi <ssid> <password>");
      g_svcState = 0;
      return;
    }
  }
  WiFi.disconnect(true);
  delay(200);
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), g_apEnc[i] ? g_wifiPass.c_str() : "");
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 12000) delay(200);
  if (WiFi.status() == WL_CONNECTED) {
    WiFi.setSleep(false);        // 同上: 关省电, 避免连接被 AP 重置
    g_wifiSsid = ssid;
    saveWifi(ssid, g_wifiPass);
    Serial.printf("[wifi] 已连接 ip=%s\n", WiFi.localIP().toString().c_str());
    ensureNtp();
    probeService();
  } else {
    Serial.println("[wifi] 连接失败");
  }
}

// ---------------- 屏幕键盘 ----------------
static const char *kbTitle() {
  switch (g_kbWhat) {
    case KB_SSID: return "WiFi 名称";
    case KB_PASS: return "WiFi 密码";
    case KB_HOST: return "服务地址";
    default: return "服务端口";
  }
}

static void drawKb() {
  KbLayout kb;
  kb.title = kbTitle();
  kb.hint = (g_kbWhat == KB_PASS) ? "区分大小写"
            : (g_kbWhat == KB_HOST) ? "例 192.168.31.150"
                                    : nullptr;
  kb.text = g_kbBuf;
  kb.textLen = g_kbLen;
  kb.page = g_kbPage;
  kb.masked = g_kbMasked;
  kbDraw(g_ftUi, g_fb, kb);
  present();
}

static void kbOpen(int what, const char *initial) {
  g_kbWhat = what;
  g_kbPage = (what == KB_HOST || what == KB_PORT) ? 2 : 0;
  g_kbMasked = false;                      // 明文显示, 便于确认有没有输错
  g_kbLen = 0;
  if (initial) {
    for (const char *p = initial; *p && g_kbLen < KB_MAX; p++) g_kbBuf[g_kbLen++] = *p;
    g_kbBuf[g_kbLen] = 0;
  } else g_kbBuf[0] = 0;
  g_scr = SCR_KB;
  Serial.printf("[kb] 打开: %s\n", kbTitle());
  drawKb();
}

// 键盘完成: 按用途落到具体动作
static void kbDone() {
  g_kbBuf[g_kbLen] = 0;
  Serial.printf("[kb] 完成: %s = %s\n", kbTitle(),
                g_kbMasked ? "(已隐藏)" : g_kbBuf);
  if (!g_kbLen) { g_scr = SCR_SET; drawSet(); return; }
  switch (g_kbWhat) {
    case KB_SSID:
      g_wifiSsid = String(g_kbBuf);
      saveWifi(g_wifiSsid, g_wifiPass);
      kbOpen(KB_PASS, "");                    // 接着输密码
      break;
    case KB_PASS:
      saveWifi(g_wifiSsid, String(g_kbBuf));
      g_wForceDirect = true;
      showBusy("WiFi", "正在连接...");
      wifiConnect();
      if (WiFi.status() == WL_CONNECTED)
        drawMessage("WiFi 已连接", WiFi.localIP().toString().c_str());
      else
        drawMessage("连接失败", "检查密码或信号, 按确认重输");
      if (g_kbFromGuide) { g_kbFromGuide = false; g_guideStep = 2; g_scr = SCR_GUIDE; drawGuide(); }
      else { g_scr = SCR_SET; drawSet(); }
      break;
    case KB_HOST: {
      String v = String(g_kbBuf);
      int c = v.indexOf(':');
      if (c > 0) { g_host = v.substring(0, c); int p = v.substring(c + 1).toInt(); if (p > 0) g_port = p; }
      else g_host = v;
      wifiBindHost(g_host, g_port);
      g_prefs.begin("net", false);
      g_prefs.putString("host", g_host);
      g_prefs.putInt("port", g_port);
      g_prefs.end();
      Serial.printf("[net] 服务地址改为 %s:%d\n", g_host.c_str(), g_port);
      probeService();
      if (g_kbFromGuide) {
        g_kbFromGuide = false;
        probeService();
        drawMessage(g_svcState == 1 ? "服务已连通" : "连不上服务",
                    g_svcState == 1 ? "可以开始看书了" : "确认手机与设备同一 WiFi");
        g_prefs.begin("reader", false); g_prefs.putBool("guided", true); g_prefs.end();
        g_needGuide = false;
        delay(1200);
        g_scr = SCR_MENU; g_menuSel = 1; drawMenu(g_menuSel);
      } else { g_scr = SCR_SET; drawSet(); }
      break;
    }
    default: {
      int p = atoi(g_kbBuf);
      if (p > 0 && p < 65536) {
        g_port = p;
        g_prefs.begin("net", false); g_prefs.putInt("port", g_port); g_prefs.end();
      }
      g_scr = SCR_SET; drawSet();
      break;
    }
  }
}

static void kbKey(int x, int y) {
  char ch = kbCharAt(x, y, g_kbPage);
  if (ch) {
    if (g_kbLen < KB_MAX) { g_kbBuf[g_kbLen++] = ch; g_kbBuf[g_kbLen] = 0; }
    drawKb();
    return;
  }
  switch (kbHit(x, y)) {
    case KB_DEL: if (g_kbLen > 0) { g_kbLen--; g_kbBuf[g_kbLen] = 0; } drawKb(); break;
    case KB_SPACE: if (g_kbLen < KB_MAX) { g_kbBuf[g_kbLen++] = ' '; g_kbBuf[g_kbLen] = 0; } drawKb(); break;
    case KB_PAGE: g_kbPage = (g_kbPage + 1) % 3; drawKb(); break;
    case KB_OK: kbDone(); break;
    case KB_CANCEL: g_scr = SCR_SET; drawSet(); break;
    default: break;
  }
}

// ---------------- 首次开机引导 ----------------
static void drawGuide() {
  memset(g_fb, 0, sizeof(g_fb));
  uiTopRender();
  uiFooterRender("", nullptr);
  switch (g_guideStep) {
    case 0: {
      static const char *it[] = {"① 短按 上一页", "① 长按 锁屏",
                                 "② 短按 下一页", "② 长按 下一章",
                                 "③ 短按 确认", "③ 长按 返回"};
      UiListSpec sp0 = {"按键说明", "1/4", it, nullptr, 6, 40, 0, 0, -1};
      uiListDraw(g_ftUi, g_fb, sp0);
      uiFooterRender("按确认键继续", nullptr);
      break;
    }
    case 1: {
      String st = (WiFi.status() == WL_CONNECTED)
                      ? String("已连接 ") + WiFi.localIP().toString()
                      : String("未连接");
      static char line[48];
      snprintf(line, sizeof(line), "%s", st.c_str());
      static const char *it[] = {line, "确认键 = 扫描 WiFi", "长按返回 = 跳过"};
      UiListSpec sp = {"连接 WiFi", "2/4", it, nullptr, 3, 40, 0, 0, -1};
      uiListDraw(g_ftUi, g_fb, sp);
      break;
    }
    case 2: {
      static const char *it[] = {"手机打开 legado(阅读)",
                                 "我的 - 其他设置 - 阅读服务",
                                 "启动后记下 IP:端口"};
      UiListSpec sp = {"开启阅读服务", "3/4", it, nullptr, 3, 40, 0, 0, -1};
      uiListDraw(g_ftUi, g_fb, sp);
      break;
    }
    default: {
      static char h[48];
      snprintf(h, sizeof(h), "%s:%d", g_host.c_str(), g_port);
      static const char *it[] = {h, "确认键 = 输入地址", "长按返回 = 完成"};
      UiListSpec sp = {"填写地址", "4/4", it, nullptr, 3, 40, 0, 0, -1};
      uiListDraw(g_ftUi, g_fb, sp);
      break;
    }
  }
  present();
}

static void guideConfirm() {
  if (g_guideStep == 0) { g_guideStep = 1; drawGuide(); return; }
  if (g_guideStep == 2) { g_guideStep = 3; g_kbFromGuide = true; kbOpen(KB_HOST, (g_host + ":" + String(g_port)).c_str()); return; }
  if (g_guideStep == 1) {                    // 先扫出来选, 免得手输 SSID 打错
    g_apFromGuide = true;
    scanAps();
    g_scr = SCR_AP; g_apSel = (g_apN > 0) ? 0 : -1;
    drawAp();
    return;
  }
  g_kbFromGuide = false;
  g_prefs.begin("reader", false);          // 完成: 记下来, 下次不再走引导
  g_prefs.putBool("guided", true);
  g_prefs.end();
  g_needGuide = false;
  if (g_haveBook) enterReading();
  else { g_scr = SCR_MENU; g_menuSel = 1; drawMenu(g_menuSel); }   // 没书就先去书架
}

static void guideBack() {
  if (g_guideStep == 0) { guideConfirm(); return; }   // 第一步没有"返回"
  if (g_guideStep == 1) { g_guideStep = 2; drawGuide(); return; }
  if (g_guideStep == 2) { g_guideStep = 3; drawGuide(); return; }
  guideConfirm();                                     // 第三步的"返回"就是完成
}

static void drawSet() {
  static char v0[40], v1[8], v3[28], v4[16], v5[10], v6[10], v7[12], v8[12], v9[10], v10[10], v11[10];
  char ipbuf[24] = "";
  if (g_wifiOff) snprintf(v0, sizeof(v0), "已关闭");
  else if (WiFi.status() == WL_CONNECTED)
    snprintf(v0, sizeof(v0), "%s", WiFi.localIP().toString().c_str());
  else snprintf(v0, sizeof(v0), "未连接");
  snprintf(v1, sizeof(v1), "%s", g_wifiOff ? "关" : "开");
  snprintf(v3, sizeof(v3), "%s",
           g_svcState == 1 ? "在线" : (g_svcState == 0 ? "离线" : "未测"));
  snprintf(v4, sizeof(v4), "%s", kFontNames[g_fontIdx]);
  snprintf(v5, sizeof(v5), "%d px", g_fontIdx >= 3 ? 12 : kSizes[g_sizeIdx]);
  snprintf(v6, sizeof(v6), "%d px", g_lineExtra);
  if (g_cleanEvery > 0) snprintf(v7, sizeof(v7), "每 %d 页", g_cleanEvery);
  else snprintf(v7, sizeof(v7), "关");
  (void)ipbuf;

  static const char *vals[SET_ITEMS];
  for (int i = 0; i < SET_ITEMS; i++) vals[i] = "";
  if (g_wifiIdleMin > 0) snprintf(v8, sizeof(v8), "%d 分", g_wifiIdleMin);
  else snprintf(v8, sizeof(v8), "常开");
  if (g_autoCache > 0) snprintf(v9, sizeof(v9), "后 %d 章", g_autoCache);
  else snprintf(v9, sizeof(v9), "关");
  vals[0] = v0; vals[1] = v1;                     // 2=扫描 3=配网 无值
  vals[4] = v3; vals[5] = v4; vals[6] = v5; vals[7] = v6;   // 服务/字体/字号/行距
  if (g_sleepMin > 0) snprintf(v10, sizeof(v10), "%d 分", g_sleepMin);
  else snprintf(v10, sizeof(v10), "关");
  vals[8] = v7; vals[9] = v8; vals[10] = v9; vals[11] = v10; // 全刷/空闲/缓存/休眠
  snprintf(v11, sizeof(v11), "%d 章", g_dlCount);
  vals[12] = v11;

  memset(g_fb, 0, sizeof(g_fb));
  uiTopRender();
  uiFooterRender("", nullptr);
  UiListSpec sp = {"设置", nullptr, kSetItems, vals, SET_ITEMS, SET_ROW_H, 0, 0, g_setSel};
  uiListDraw(g_ftUi, g_fb, sp);
  g_setN = SET_ITEMS;
  present();
}

static void drawAp() {
  static char line[AP_MAX][48];
  static const char *items[AP_MAX];
  for (int i = 0; i < g_apN; i++) {
    snprintf(line[i], sizeof(line[i]), "%s%s", g_apSsid[i], g_apEnc[i] ? "" : " (开放)");
    items[i] = line[i];
  }
  String meta = String(g_apN) + " 个";
  memset(g_fb, 0, sizeof(g_fb));
  uiTopRender();
  uiFooterRender(String(g_apRssi[g_apSel < 0 ? 0 : g_apSel]).c_str(), "");
  UiListSpec sp = {"选择网络", meta.c_str(), items, nullptr, g_apN, MENU_ROW_H, 0, 0, g_apSel};
  uiListDraw(g_ftUi, g_fb, sp);
  present();
}

// 按 字体×字号 换上字库: 正文用所选字号, 界面固定 16px(同一字体)
static bool applyFont() {
  int bodyTable = (g_fontIdx >= 3) ? 10                     // 像素字体固定 12px
                                   : 1 + g_fontIdx * 3 + g_sizeIdx;
  int uiTable = 0;                                          // 原厂 16px 点阵
  if (!fontLoad(&g_ft, bodyTable)) return false;
  if (!fontLoad(&g_ftUi, uiTable)) return false;
  g_fontPx = g_ft.px;
  Serial.printf("[font] 正文表 %d (%dpx), 界面表 %d (%dpx)\n",
                bodyTable, g_ft.px, uiTable, g_ftUi.px);
  return true;
}

// 字号/行距改了要重排当前章, 并从本章第 1 页显示
static void relayout() {
  if (!g_haveText) return;
  layoutPages(g_ft, g_chapter, &g_pages);
  g_pageIdx = 0;
  Serial.printf("[layout] 重排: %d 页 (字高 %d 行距 %d, %d 行/页)\n",
                (int)g_pages.size(), pageCharH(), g_lineExtra, pageRows());
}

// 翻页键按当前屏幕分派: 阅读页翻正文, 列表页翻本页列表, 菜单不动
// 短按 = 在当前界面里移一项(菜单项 / 书目 / 章节); 阅读页 = 上一章/下一章
static void stepScreen(int dir) {
  if (g_scr == SCR_GUIDE) {                 // 引导页: 翻页键也当"下一步/返回"
    if (dir > 0) guideConfirm(); else guideBack();
    return;
  }
  if (g_scr == SCR_MENU) {
    int sel = g_menuSel + dir;
    if (sel < 0) sel = 0;
    if (sel >= MENU_ITEMS) sel = MENU_ITEMS - 1;
    g_menuSel = sel;
    drawMenu(sel);
    Serial.printf("[menu] 选中 %d (%s)\n", sel, kMenuItems[sel]);
    return;
  }
  if (g_scr == SCR_SHELF) {
    int per = uiListRows(SHELF_ROW_H);
    int total = (int)g_shelfList.size();
    if (total == 0) return;
    int sel = (g_shelfSel < 0) ? (dir > 0 ? 0 : total - 1) : g_shelfSel + dir;
    if (sel < 0) sel = 0;
    if (sel >= total) sel = total - 1;
    g_shelfSel = sel;
    g_shelfPage = sel / per;              // 选中项跨页就自动翻到那页
    drawShelf();
    Serial.printf("[shelf] 选中 %d: %s\n", sel, g_shelfList[sel].name.c_str());
    return;
  }
  if (g_scr == SCR_SET) {
    int sel = g_setSel + dir;
    if (sel < 0) sel = 0;
    if (sel >= SET_ITEMS) sel = SET_ITEMS - 1;
    g_setSel = sel;
    drawSet();
    return;
  }
  if (g_scr == SCR_AP) {
    int sel = g_apSel + dir;
    if (sel < 0) sel = 0;
    if (sel >= g_apN) sel = g_apN - 1;
    g_apSel = sel;
    drawAp();
    return;
  }
  if (g_scr == SCR_TOC) {
    int per = uiListRows(TOC_ROW_H);
    int total = (int)g_tocOff.size();
    if (total == 0) return;
    int sel = (g_tocSel < 0) ? (dir > 0 ? 0 : total - 1) : g_tocSel + dir;
    if (sel < 0) sel = 0;
    if (sel >= total) {
      if (g_tocDone) { sel = total - 1; }
      else {                              // 还没读到, 先续读再定位
        g_tocSel = sel;
        g_tocPage = sel / per;
        drawToc();
        if (g_tocSel >= (int)g_tocOff.size()) {
          g_tocSel = (int)g_tocOff.size() - 1;
          g_tocPage = g_tocSel / per;
          drawToc();
        }
        Serial.printf("[toc] 选中第 %d 章\n", g_tocSel + 1);
        return;
      }
    }
    g_tocSel = sel;
    g_tocPage = sel / per;
    drawToc();
    Serial.printf("[toc] 选中第 %d 章\n", sel + 1);
    return;
  }
  // 阅读页: 短按 = 翻页
  if (dir > 0) nextPage();
  else prevPage();
}

// 长按 = 整页翻: 阅读页翻正文, 目录/书架翻整屏(并清掉选中)
static void turnPage(int dir) {
  if (g_scr == SCR_SHELF) {
    int per = uiListRows(SHELF_ROW_H);
    int pages = ((int)g_shelfList.size() + per - 1) / per;
    int want = g_shelfPage + dir;
    if (want >= 0 && want < pages) { g_shelfPage = want; g_shelfSel = -1; drawShelf(); }
    return;
  }
  if (g_scr == SCR_TOC) {
    int per = uiListRows(TOC_ROW_H);
    int want = g_tocPage + dir;
    if (want < 0) return;
    int pages = ((int)g_tocOff.size() + per - 1) / per;
    if (want >= pages && !g_tocDone) {
      // 下一页还没读到: 只补这一页需要的内容(不要后台一直拉)
      Serial.printf("[toc] 翻到第 %d 页, 续读\n", want + 1);
      tocEnter(want);
      pages = ((int)g_tocOff.size() + per - 1) / per;
    }
    if (want < pages) {
      g_tocEndHint = false;
      g_tocPage = want; g_tocSel = -1; drawToc();
      return;
    }
    // 真的没有下一页了
    g_tocEndHint = true;
    Serial.println("[toc] 已到最后一页");
    drawToc();
    return;
  }
  if (g_scr != SCR_READ) return;
  if (dir > 0) jumpChapter(+1);      // 长按 = 上一条/下一条 = 上一章/下一章
  else jumpChapter(-1);
}

static void jumpChapter(int dir) {
  int want = g_chIdx + dir;
  if (want < 0) { Serial.println("[nav] 已是第一章"); return; }
  if (loadChapter(want)) { g_pageIdx = 0; saveState(); showCurrentPage(); }
  else drawMessage(dir > 0 ? "下一章加载失败" : "上一章加载失败", "检查手机 legado 服务");
}

// 从别的界面回到阅读: 必须整屏刷一次, 否则菜单/列表的框线会留残影
static void enterReading() {
  g_scr = SCR_READ;
  g_forceFull = true;
  showCurrentPage();
}

// 第三个键短按: 确认当前选中项
static void confirmSel() {
  Serial.printf("[key] 确认 (屏幕 %d)\n", g_scr);
  if (g_scr == SCR_MENU) { menuAct(g_menuSel); return; }
  if (g_scr == SCR_GUIDE) { guideConfirm(); return; }
  if (g_scr == SCR_SET) { setAct(g_setSel); return; }
  if (g_scr == SCR_AP) { apAct(g_apSel); return; }
  if (g_scr == SCR_SHELF) {
    if (g_shelfSel >= 0) openShelfIdx(g_shelfSel);
    else Serial.println("[shelf] 还没有选中项");
    return;
  }
  if (g_scr == SCR_TOC) {
    if (g_tocSel >= 0) {
      Serial.printf("[toc] 打开第 %d 章\n", g_tocSel + 1);
      if (loadChapter(g_tocSel)) { g_pageIdx = 0; saveState(); }
      enterReading();
    } else Serial.println("[toc] 还没有选中章节");
    return;
  }
  // 阅读页: 打开菜单
  g_scr = SCR_MENU; g_menuSel = 0; g_menuMsg = "菜单"; drawMenu(g_menuSel);
}

// 第三个实体键: 返回
static void goBack() {
  Serial.printf("[nav] 返回 (当前屏幕 %d)\n", g_scr);
  if (g_scr == SCR_TOC) tocClose();          // 离开目录就关掉没读完的流
  if (g_scr == SCR_GUIDE) { guideBack(); return; }
  if (g_scr == SCR_AP) {
    if (g_apFromGuide) { g_apFromGuide = false; g_scr = SCR_GUIDE; drawGuide(); return; }
    g_scr = SCR_SET; drawSet(); return;
  }
  if (g_scr == SCR_SET) { g_scr = SCR_MENU; g_menuSel = 3; drawMenu(g_menuSel); return; }
  if (g_scr == SCR_READ) { g_scr = SCR_MENU; g_menuSel = 0; g_menuMsg = "菜单"; drawMenu(g_menuSel); return; }
  enterReading();
}

static void setAct(int idx);
static void apAct(int idx);

static void menuAct(int idx) {
  Serial.printf("[menu] 选择 %d (%s)\n", idx, idx < MENU_ITEMS ? kMenuItems[idx] : "?");
  switch (idx) {
    case 0: {                                 // 目录
      int per = uiListRows(TOC_ROW_H);
      int want = g_chIdx / per;
      if (!tocEnter(want)) { g_menuMsg = "目录拉取失败"; drawMenu(-1); break; }
      g_scr = SCR_TOC;
      g_tocPage = want; g_tocSel = -1;
      drawToc();
      break;
    }
    case 1:                                   // 书架
      if (!fetchShelf(30)) { g_menuMsg = "书架拉取失败"; drawMenu(-1); break; }
      g_scr = SCR_SHELF; g_shelfPage = 0; g_shelfSel = -1;
      drawShelf();
      break;
    case 2:                                   // 下载
      downloadRange(g_dlCount);
      g_menuMsg = "下载完成"; drawMenu(-1);
      break;
    case 3:                                   // 设置
      g_scr = SCR_SET; g_setSel = 0;
      probeService();
      drawSet();
      break;
    case 4: applyLight(g_lightPct <= 10 ? 0 : g_lightPct - 10);
            g_menuMsg = "亮度 " + String(g_lightPct / 10) + " 档"; drawMenu(-1); break;
    case 5: applyLight(g_lightPct >= 90 ? 100 : g_lightPct + 10);
            g_menuMsg = "亮度 " + String(g_lightPct / 10) + " 档"; drawMenu(-1); break;
    default:
      g_menuMsg = "菜单";
      enterReading();
      break;
  }
}

// 设置页: 0 WiFi 1 开关 2 扫描 3 服务 4 字体 5 字号 6 行距 7 返回
static void setAct(int idx) {
  Serial.printf("[set] 选择 %d\n", idx);
  switch (idx) {
    case 0: kbOpen(KB_SSID, g_wifiSsid.c_str()); break;   // 手动输 SSID
    case 1:
      if (g_wifiOff) {
        g_wifiOff = false;
        WiFi.mode(WIFI_STA);
        WiFi.begin(g_wifiSsid.c_str(), g_wifiPass.c_str());
        Serial.println("[wifi] 打开");
      } else {
        g_wifiOff = true;
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
        g_svcState = 0;
        Serial.println("[wifi] 关闭");
      }
      drawSet();
      break;
    case 2: scanAps(); g_scr = SCR_AP; g_apSel = 0; drawAp(); break;
    case 3:                                   // 手机配网
      if (wifiSetupStart()) {
        drawMessage("配网模式", "手机连 MoFei-Setup 后开 192.168.4.1");
      } else {
        drawMessage("配网启动失败", "稍后重试");
      }
      break;
    case 4: {                                          // 阅读服务: 改 host:port
      String cur = g_host + ":" + String(g_port);
      kbOpen(KB_HOST, cur.c_str());
      break;
    }
    case 5: g_fontIdx = (g_fontIdx + 1) % 4;
            if (applyFont()) { saveFontPrefs(); relayout(); }
            drawSet(); break;
    case 6: if (g_fontIdx >= 3) { Serial.println("[set] 像素字体固定 12px"); break; }
            g_sizeIdx = (g_sizeIdx + 1) % 3;
            if (applyFont()) { saveFontPrefs(); relayout(); }
            drawSet(); break;
    case 7: g_lineExtra = (g_lineExtra >= 12) ? 0 : g_lineExtra + 2;
            saveFontPrefs(); relayout(); drawSet(); break;
    case 8: {                                  // 全刷频率
      int n = sizeof(kCleanOpts) / sizeof(kCleanOpts[0]);
      int i = 0;
      for (; i < n; i++) if (kCleanOpts[i] == g_cleanEvery) break;
      g_cleanEvery = kCleanOpts[(i + 1) % n];
      g_turnCount = 0;
      saveFontPrefs();
      Serial.printf("[set] 全刷: %d 页一次(0=关)\n", g_cleanEvery);
      drawSet();
      break;
    }
    case 9: {                                  // WiFi 空闲
      int n = sizeof(kIdleOpts) / sizeof(kIdleOpts[0]);
      int i = 0;
      for (; i < n; i++) if (kIdleOpts[i] == g_wifiIdleMin) break;
      g_wifiIdleMin = kIdleOpts[(i + 1) % n];
      g_wifiAlwaysOn = (g_wifiIdleMin == 0);
      saveFontPrefs();
      Serial.printf("[set] WiFi 空闲: %d 分钟(0=常开)\n", g_wifiIdleMin);
      drawSet();
      break;
    }
    case 10: {                                  // 自动缓存
      int n = sizeof(kCacheOpts) / sizeof(kCacheOpts[0]);
      int i = 0;
      for (; i < n; i++) if (kCacheOpts[i] == g_autoCache) break;
      g_autoCache = kCacheOpts[(i + 1) % n];
      saveFontPrefs();
      Serial.printf("[set] 自动缓存: 后 %d 章\n", g_autoCache);
      drawSet();
      break;
    }
    case 12: {                                 // 下载章数
      int n = sizeof(kDlOpts) / sizeof(kDlOpts[0]);
      int i = 0;
      for (; i < n; i++) if (kDlOpts[i] == g_dlCount) break;
      g_dlCount = kDlOpts[(i + 1) % n];
      saveFontPrefs();
      drawSet();
      break;
    }
    case 11: {                                 // 自动休眠
      int n = sizeof(kSleepOpts) / sizeof(kSleepOpts[0]);
      int i = 0;
      for (; i < n; i++) if (kSleepOpts[i] == g_sleepMin) break;
      g_sleepMin = kSleepOpts[(i + 1) % n];
      powerSetTimeoutMs((uint32_t)g_sleepMin * 60000UL);
      saveFontPrefs();
      Serial.printf("[set] 自动休眠: %d 分钟\n", g_sleepMin);
      drawSet();
      break;
    }
    default: g_scr = SCR_MENU; g_menuSel = 3; drawMenu(g_menuSel); break;
  }
}

static void apAct(int idx) {
  if (idx < 0 || idx >= g_apN) return;
  if (g_apEnc[idx]) {                       // 加密网络: 屏幕上输密码
    g_wifiSsid = String(g_apSsid[idx]);
    Serial.printf("[wifi] 选中 %s, 需要密码\n", g_apSsid[idx]);
    g_kbFromGuide = g_apFromGuide;
    kbOpen(KB_PASS, "");
    return;
  }
  connectAp(idx);
  if (g_apFromGuide) {
    g_apFromGuide = false;
    g_guideStep = 2; g_scr = SCR_GUIDE; drawGuide();
    return;
  }
  g_scr = SCR_SET;
  drawSet();
}

static void pollTouch() {
  if (!g_touchReady) return;
  uint32_t now = millis();
  if (now - g_touchLastPoll < 25) return;
  g_touchLastPoll = now;

  // 省电门控: TOUCH_INT 无信号时跳过 I2C 读(实测有触摸时 INT 为低)
  int intr = digitalRead(44);
  if (intr != g_intLast) {
    Serial.printf("[touch] INT=%d\n", intr);
    g_intLast = intr;
  }
  // 门控: 只在 INT 来过下降沿(或正在按住)时才读 I2C; 每 500ms 兜底读一次
  static uint32_t lastSafety = 0;
  bool safety = (now - lastSafety > 500);
  if (g_touchIntGate && !g_touchIrq && !g_touchDown && !safety) return;
  if (safety) lastSafety = now;
  g_touchIrq = false;

  uint8_t b[8];
  Wire.beginTransmission(0x2E); Wire.write((uint8_t)0);
  if (Wire.endTransmission(false) != 0 || Wire.requestFrom((uint8_t)0x2E, (uint8_t)8) != 8) return;
  for (int i = 0; i < 8; i++) b[i] = Wire.read();
  int n = b[2] & 0x0F;
  int rx = ((b[3] & 0x0F) << 8) | b[4];
  int ry = ((b[5] & 0x0F) << 8) | b[6];
  bool valid = (n >= 1 && n <= 5 && rx < 240 && ry < 416);

  int mx = touchMap(rx, g_tsX0, g_tsX1, EPD_W);
  int my = touchMap(ry, g_tsY0, g_tsY1, EPD_H);

  if (valid && !g_touchDown) {
    if (powerIsAsleep()) { g_touchDown = true; g_touchT = now; g_tStartX = 0; g_tDx = 0; wakeUp(); return; }
    powerActivity();
    g_touchDown = true; g_touchT = now;
    g_tStartX = mx; g_tDx = 0;
    g_tStartY = my; g_tDy = 0;
    g_touchX = mx; g_touchY = my;
  } else if (valid) {
    g_tDx = mx - g_tStartX;          // 累计水平位移
    g_tDy = my - g_tStartY;          // 累计垂直位移
    g_touchX = mx; g_touchY = my;
  } else if (!valid && g_touchDown) {
    g_touchDown = false;
    // 只入队, 真正处理交给 drainInput(): 刷新期间采样到的点按也不会丢
    pushTap(g_touchX, g_touchY, g_tDx, g_tDy, now - g_touchT);
  }
}

static void handleTap(int x, int y, int dx, int dy, uint32_t dur) {
    Serial.printf("[touch] 抬起 x=%d y=%d dx=%d dy=%d dur=%lums\n", x, y, dx, dy,
                  (unsigned long)dur);

    if (dur >= 1500) {                 // 长按: 各界面统一当"返回/关闭"
      if (g_scr != SCR_READ) enterReading();
      return;
    }

    if (g_scr == SCR_MENU) {           // 菜单: 按行命中, 忽略滑动
      if (abs(dx) >= 40) return;
      int line = uiListHit(y, MENU_ROW_H, MENU_ITEMS);
      if (line >= 0) {
        Serial.printf("[menu] 命中行 %d (y=%d)\n", line, y);
        g_menuSel = line;
        drawMenu(line);                                // 先反白给出"点到了"的反馈
        menuAct(line);
      } else {
        Serial.printf("[menu] 点在菜单外 (y=%d), 关闭\n", y);
        enterReading();
      }
      return;
    }

    if (g_scr == SCR_KB) { kbKey(x, y); return; }

    if (g_scr == SCR_SET || g_scr == SCR_AP) {
      int n = (g_scr == SCR_SET) ? SET_ITEMS : g_apN;
      if (y < uiListTop()) {                    // 点标题带 -> 返回
        g_scr = (g_scr == SCR_AP) ? SCR_SET : SCR_MENU;
        if (g_scr == SCR_SET) drawSet(); else { g_menuSel = 3; drawMenu(g_menuSel); }
        return;
      }
      int rh = (g_scr == SCR_SET) ? SET_ROW_H : MENU_ROW_H;
      int i = uiListHit(y, rh, n);
      // 最后一行下面还有空白, 点到底部也算最后一项(不然"返回"很难点中)
      if (i < 0 && y >= uiListTop() && n > 0 &&
          y < uiListTop() + n * rh + 40) i = n - 1;
      if (i < 0) return;
      if (g_scr == SCR_SET) { g_setSel = i; setAct(i); }
      else { g_apSel = i; apAct(i); }
      return;
    }

    if (g_scr == SCR_SHELF) {
      int per = uiListRows(SHELF_ROW_H);
      // 竖向滑动(列表页的直觉手势)优先, 横向仍保留
      int step = 0;
      if (abs(dy) >= 40 && abs(dy) > abs(dx)) step = (dy < 0) ? 1 : -1;   // 上滑=下一页
      else if (abs(dx) >= 40) step = (dx < 0) ? 1 : -1;
      if (step != 0) {
        int want = g_shelfPage + step;
        int pages = ((int)g_shelfList.size() + per - 1) / per;
        if (pages < 1) pages = 1;
        if (want >= 0 && want < pages) { g_shelfPage = want; drawShelf(); }
        return;
      }
      if (y < uiListTop()) {                    // 点标题带 -> 回阅读
        enterReading(); return;
      }
      int i = uiListHit(y, SHELF_ROW_H, g_shelfN);
      if (i >= 0) openShelfIdx(g_shelfPage * per + i);
      return;
    }

    if (g_scr == SCR_TOC) {
      int per = uiListRows(TOC_ROW_H);
      int step = 0;
      if (abs(dy) >= 40 && abs(dy) > abs(dx)) step = (dy < 0) ? 1 : -1;   // 上滑=下一页
      else if (abs(dx) >= 40) step = (dx < 0) ? 1 : -1;
      if (step != 0) {
        int want = g_tocPage + step;
        int pages = ((int)g_tocOff.size() + per - 1) / per;
        if (pages < 1) pages = 1;
        if (want >= 0 && want < pages) { g_tocPage = want; drawToc(); }
        return;
      }
      if (y < uiListTop()) {
        enterReading(); return;
      }
      int i = uiListHit(y, TOC_ROW_H, g_tocN);
      if (i >= 0) {
        int ch = g_tocPage * per + i;
        Serial.printf("[toc] 跳到第 %d 章\n", ch + 1);
        if (loadChapter(ch)) { g_pageIdx = 0; saveState(); }
        g_scr = SCR_READ;
        showCurrentPage();
      }
      return;
    }

    // SCR_READ: 手势翻页 / 点中间开菜单
    if (dx <= -40) {              // 向左滑 -> 下一页
      Serial.println("[touch] 左滑翻页");
      nextPage();
    } else if (dx >= 40) {        // 向右滑 -> 上一页
      Serial.println("[touch] 右滑翻页");
      prevPage();
    } else {                         // 点击
      if (x > EPD_W * 2 / 3) nextPage();
      else if (x < EPD_W / 3) prevPage();
      else { g_scr = SCR_MENU; g_menuSel = 0; g_menuMsg = "菜单"; drawMenu(g_menuSel); }
    }
}

// ---------------- 后台缓存压力测试(状态见文件前部) ----------------

static void simFinish() {
  int okN = 0, miss = 0, bad = 0;
  static char body[9000];
  for (int b = 0; b < 3; b++) {
    uint32_t h = 0xB0000000u + b;
    for (int i = g_simN - 100; i < g_simN; i++) {
      if (i < 0) continue;
      const char *got = cacheGet(h, (uint16_t)i);
      if (!got) { miss++; continue; }
      int m = snprintf(body, sizeof(body), "B%dC%d ", b, i);
      if (!strncmp(got, body, m)) okN++;
      else bad++;
    }
  }
  Serial.printf("[sim] 完成: 命中 %d, 丢失 %d, 内容错 %d\n", okN, miss, bad);
  Serial.printf("[sim] 后台搬家单轮最长阻塞 %lu ms\n", (unsigned long)g_simTickMax);
  int recs = 0, bytes = 0;
  cacheStats(&recs, &bytes);
}

static void simTick() {
  if (!g_simRun) return;
  if (millis() - g_simLast < 30) return;   // 每 30ms 只写一章, 留出余量给交互
  g_simLast = millis();
  static char body[9000];
  uint32_t h = 0xB0000000u + g_simBook;
  int m = snprintf(body, sizeof(body), "B%dC%d ", g_simBook, g_simCh);
  memset(body + m, 'a' + (g_simCh % 26), sizeof(body) - m - 1);
  if (!cachePut(h, (uint16_t)g_simCh, body, sizeof(body) - 1)) return;  // 等搬家腾地方
  cacheTouch(h, g_simCh);
  g_simCh++;
  if (g_simCh >= g_simN) {
    g_simCh = 0;
    g_simBook++;
    if (g_simBook >= 3) {
      g_simRun = false;
      simFinish();
    }
  }
}

// 从队列里取出采样到的输入并执行(刷新结束后调用)
static void drainInput() {
  int kn = g_keyN;
  if (kn) {
    KeyEv tmp[8];
    for (int i = 0; i < kn; i++) tmp[i] = g_keyQ[i];
    g_keyN = 0;
    for (int i = 0; i < kn; i++) handleKey(tmp[i].idx, tmp[i].kind);
  }
  int tn = g_tapN;
  if (tn) {
    TapEv tmp[6];
    for (int i = 0; i < tn; i++) tmp[i] = g_tapQ[i];
    g_tapN = 0;
    for (int i = 0; i < tn; i++) handleTap(tmp[i].x, tmp[i].y, tmp[i].dx, tmp[i].dy, tmp[i].dur);
  }
}

// ---- 卡顿定位: 哪一段超过阈值就记一笔 ----
static uint32_t g_slowT = 0;
static void markSlow(const char *what, uint32_t dt) {
  if (dt < 300) return;
  Serial.printf("[slow] %s 阻塞 %lu ms (t=%lu)\n", what, (unsigned long)dt,
                (unsigned long)millis());
}

void loop() {
  uint32_t lp = millis();
  pollSerial();
  uint32_t t1 = millis();
  pollButtons();
  pollTouch();
  uint32_t t2 = millis();
  drainInput();       // 执行刷新期间攒下的点按/按键
  uint32_t t3 = millis();
  markSlow("轮询输入", t1 - lp);
  markSlow("执行输入事件", t3 - t2);
  {
    static uint32_t lastMem = 0;
    if (millis() - lastMem > 5000) { lastMem = millis(); memGuard("定期"); }
  }
  wifiAsyncTick();   // 后台连接进度(非阻塞)
  wifiIdleTick();
  {
    uint32_t tp = millis();
    cachePrefetchTick();
    tocIdleTick();      // 后台补目录(只为底栏章节名)
    markSlow("预取/补目录(含网络)", millis() - tp);
  }
  {
    uint32_t tc = millis();
    cacheCompactTick();   // 后台分片搬家: 每轮只做几十毫秒, 不阻塞交互
    uint32_t d = millis() - tc;
    if (d > g_simTickMax) g_simTickMax = d;
    markSlow("搬家分片", d);
  }
  {
    uint32_t ts = millis();
    simTick();            // 后台缓存压力(调试用, 平时 g_simRun=false 直接返回)
    markSlow("压力测试片", millis() - ts);
  }

  // 配网门户: 收到手机提交就保存并连接
  if (wifiSetupActive()) {
    WifiSetupResult r;
    if (wifiSetupPoll(&r)) {
      Serial.printf("[setup] 收到: ssid=%s host=%s:%d (密码长度 %u)\n",
                    r.ssid.c_str(), r.host.c_str(), r.port, (unsigned)r.pass.length());
      saveWifi(r.ssid, r.pass);
      if (r.host.length()) {
        g_host = r.host;
        g_port = r.port;
        g_prefs.begin("net", false);
        g_prefs.putString("host", g_host);
        g_prefs.putInt("port", g_port);
        g_prefs.end();
        wifiBindHost(g_host, g_port);
      }
      wifiSetupStop();
      wifiConnect();
      probeService();
      g_scr = SCR_SET;
      drawSet();
    }
  }

  // 自动休眠: 空闲够久就画海报、关前光、断射频
  static uint32_t lastTick = 0;
  if (millis() - lastTick > 500) {
    lastTick = millis();
    if (powerShouldSleep()) powerEnterSleep();
  }
  delay(20);
}
