#include "epd_ist7163.h"

// 刷新期前光补偿: 面板在刷新中会短暂变亮, 同步压低前光让净亮度保持不变
extern void applyLight(int pct);
extern void applyLightFine(int p10);
extern int epdLightPct();
extern int epdLightPct10();
int g_blComp = 7;      // 基准补偿(百分比, 仅日志/兼容用)
int g_blComp10 = 94;   // 千分比: 9.4%(实测最轻), 0.1% 级可调
// 两段式默认关闭(10 = 1.0x, 0ms): 实测前段加深反而让明暗跳变更明显
int g_blPeakK10 = 10;
int g_blPeakMs = 0;
#include <SPI.h>
#include "epd_stock_lut.h"    // 原厂 LUT 第一组
#include "epd_stock_lut_b.h"
#include "epd_partial_lut.h"  // 局部刷新短脉冲 LUT  // 原厂 LUT 第二组(多相位)

int g_lutSet = 1;   // 1 = 用寄存器 LUT(可标定)
static uint8_t g_prev[EPD_STRIDE * EPD_H];
static bool g_prevValid = false;
int g_diffMode = 0;   // 已由 samePlane 取代
int g_dualPlane = 1;   // 1=双平面 1bpp(原厂方式) 0=旧的单平面 2bpp   // 1=第一组 2=第二组
int g_spiHz = 4000000;
static SPISettings epdSpi(4000000, MSBFIRST, SPI_MODE0);

void epdSetSpeed(int hz) {
  g_spiHz = hz;
  SPI.endTransaction();
  epdSpi = SPISettings(hz, MSBFIRST, SPI_MODE0);
  SPI.beginTransaction(epdSpi);
  Serial.printf("[epd] SPI = %d Hz\n", hz);
}

static void cmd(uint8_t c) {
  digitalWrite(PIN_EPD_DC, LOW);
  digitalWrite(PIN_EPD_CS, LOW);
  SPI.transfer(c);
  digitalWrite(PIN_EPD_CS, HIGH);
}

static void data(const uint8_t *d, size_t n) {
  digitalWrite(PIN_EPD_DC, HIGH);
  digitalWrite(PIN_EPD_CS, LOW);
  for (size_t i = 0; i < n; i++) SPI.transfer(d[i]);
  digitalWrite(PIN_EPD_CS, HIGH);
}

static void cmdData(uint8_t c, const uint8_t *d, size_t n) {
  cmd(c);
  data(d, n);
}

// 实测(2026-12-06): 刷新结束后 BUSY 常常一直保持低电平(面板不释放),
// 于是每次刷新都白等满 15s。改成"首次有界等待 + 之后按固定时长兜底":
// 第一次最多等 busyMs; 一旦确认不释放, 后续只 delay(fixedMs), 保证不早于真实刷新完成。
static bool g_busyStuck = false;

// 原厂反汇编: 读到 HIGH 才算空闲 -> LOW=忙
void (*g_epdPump)() = nullptr;

bool epdBusyWait(uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (digitalRead(PIN_EPD_BUSY) == LOW) {
    if (g_epdPump) g_epdPump();     // 只采样输入, 不触发任何界面动作
    if (millis() - t0 > timeoutMs) {
      Serial.printf("[epd] BUSY 超时 %lums\n", (unsigned long)timeoutMs);
      return false;
    }
    delay(2);
  }
  return true;
}

static void epdPostDfrWait(uint32_t busyMs, uint32_t fixedMs) {
  if (g_busyStuck) {
    // 固定等待期间也保持采样, 否则 230ms 内的点按全丢
    uint32_t t = millis();
    while (millis() - t < fixedMs) {
      if (g_epdPump) g_epdPump();
      delay(2);
    }
    return;
  }
  uint32_t t0 = millis();
  if (epdBusyWait(busyMs)) return;
  g_busyStuck = true;
  uint32_t spent = millis() - t0;
  if (spent < fixedMs) delay(fixedMs - spent);
  Serial.printf("[epd] BUSY 刷新后不释放, 之后固定等 %lums\n", (unsigned long)fixedMs);
}

static void hwReset() {
  // 原厂: RST 低约 10ms 再拉高, 然后等 BUSY 空闲
  digitalWrite(PIN_EPD_RST, LOW);
  delay(10);
  digitalWrite(PIN_EPD_RST, HIGH);
  delay(20);
  if (!epdBusyWait(3000)) Serial.println("[epd] 警告: 复位后 BUSY 未空闲");
}

static void seqPre();

static void seqPre();

void epdInit() {
  pinMode(PIN_EPD_CS, OUTPUT);
  pinMode(PIN_EPD_DC, OUTPUT);
  pinMode(PIN_EPD_RST, OUTPUT);
  pinMode(PIN_EPD_BUSY, INPUT_PULLUP);
  digitalWrite(PIN_EPD_CS, HIGH);
  digitalWrite(PIN_EPD_DC, HIGH);
  digitalWrite(PIN_EPD_RST, HIGH);
  SPI.begin(PIN_EPD_CLK, -1, PIN_EPD_DIN, -1);
  SPI.beginTransaction(epdSpi);
  Serial.println("[epd] 复位");
  hwReset();

  seqPre();
  Serial.println("[epd] Power ON");
  cmd(0x04);
  delay(100);
  if (!epdBusyWait(10000)) Serial.println("[epd] 警告: PON 后 BUSY 未释放");
  Serial.println("[epd] 初始化完成");
}

// 整屏刷新前调用: 清掉局部窗口状态(否则控制器只按上次窗口取数据)
void epdReinit() {
  Serial.println("[epd] 重新初始化(清窗口状态)");
  hwReset();
  seqPre();
  cmd(0x04);
  delay(100);
  epdBusyWait(10000);
}

// 原厂初始化序列(反汇编重建), PON 之前
static void seqPre() {
  Serial.println("[epd] 下发原厂序列");
  uint8_t pwr[] = {0x03, 0x10, 0x3F, (uint8_t)g_vdh, (uint8_t)g_vdl};
  cmdData(0x01, pwr, 5);   // PWR: VDH 正压轨 / VDL 负压轨(各 0..0x3F, 0x3F=15V)
  uint8_t btst[] = {0xD7, 0xD7, 0x1F};
  cmdData(0x06, btst, 3);  // BTST
  // 原厂此处等 BUSY 空闲; 超时不阻塞, 只记日志
  if (!epdBusyWait(3000)) Serial.println("[epd] 警告: BTST 后 BUSY 未空闲(继续)");
  // PSR 参数2 = 0x89: bit7 LUT_EN=1(改用寄存器 LUT, 默认 0 是从 OTP 取), 其余位同默认 0x09。
  // 不开这一位, 后面 0x20~0x24 发的 LUT 根本不会被芯片采用。
  // 参数2: 0xA9 = LUT_EN=1 + FOPT=1(波形结束后不再多扫一帧), 其余位同 0x89
  uint8_t psr[] = {0xFF, (uint8_t)g_psr2};   // 第2参数见 g_psr2
  cmdData(0x00, psr, 2);   // PSR
  // PLL: bit3 Dyna, FR[2:0] 帧率 000=12.5 001=25 010=50 011=65 100=75 101=85 110=100 111=120
  // 原来 0x09 = 25Hz; 改 0x0F = 120Hz, 单次刷新时间应约降为 1/4.8
  uint8_t pll[] = {0x0F};   // 实测最快(120Hz); 原厂 0x09(25Hz) 实测 485ms 更慢
  cmdData(0x30, pll, 1);   // PLL
  uint8_t tres[] = {0xF0, 0x01, 0xA0};  // 240 x 416
  cmdData(0x61, tres, 3);  // TRES
  uint8_t v82[] = {(uint8_t)g_vdcs};
  cmdData(0x82, v82, 1);   // VDCS: VCOM 直流偏置, 0000000=0V, 每步 -0.05V
  uint8_t cdi[] = {0x97};
  cmdData(0x50, cdi, 1);   // CDI
  epdSetTse(g_tse);
}

// ---------- 运行时可标定波形 ----------
// 5 张 LUT 放在 RAM 里, 由 4 个"每 slot 帧数"参数生成, 串口 `cal` 可现场改, 不必重新烧录。
// 每组 7 字节 = [0x01, 6 个电平字节]; 电平字节高半字节: 8=推白, 4=推黑, 0=不驱动; 低半字节=帧数。
static uint8_t g_lVcom[56], g_lWw[42], g_lBw[42], g_lWb[56], g_lBb[42];
int g_calW[2] = {7, 7};   // 白推: slot0 / slot1 帧数(0 = 该 slot 空转)
int g_calB[2] = {7, 7};   // 黑推: slot0 / slot1
int g_calD = 1;           // 放电(slot2): 电平 0 + N 帧, 释放残余电荷
int g_tse = 0;            // 1 = 启用芯片内部温度传感器补偿
// PSR 第2参数: bit7 LUT_EN | bit5 FOPT | bit4 VCMZ | bit3 固定1 | bit1 NORG | bit0 VC_LUTZ
// 0xA9 = LUT_EN+FOPT+固定1+VC_LUTZ(刷新后 VCOM 浮空 -> 电场消失, 微粒回弹)
// 0xA8 = 同上但 VC_LUTZ=0, 刷新后继续保持 VCOM 输出
// 0xAA = 0xA8 + NORG, 刷新后 VCOM 拉地
int g_psr2 = 0xA8;   // 实测 0xA8(VC_LUTZ=0) 比 0xA9 明显更淡; 0xAA 与 0xA8 无差别
void epdSetPsr2(int v) {
  g_psr2 = v & 0xFF;
  uint8_t psr[] = {0xFF, (uint8_t)g_psr2};
  cmdData(0x00, psr, 2);
  Serial.printf("[epd] PSR2=0x%02X (LUT_EN=%d FOPT=%d VCMZ=%d NORG=%d VC_LUTZ=%d)\n",
                g_psr2, (g_psr2>>7)&1, (g_psr2>>5)&1, (g_psr2>>4)&1, (g_psr2>>1)&1, g_psr2&1);
}
// PWR 电压轨: 0x3F=15V。原厂 DROM 值 VDH=0x3F VDL=0x03; 旧代码用的是 0x3B/0x0D
int g_vdh = 0x3F;
int g_vdl = 0x03;
void epdSetPwr(int vdh, int vdl) {
  g_vdh = vdh & 0x3F; g_vdl = vdl & 0x3F;
  uint8_t pwr[] = {0x03, 0x10, 0x3F, (uint8_t)g_vdh, (uint8_t)g_vdl};
  cmdData(0x01, pwr, 5);
  Serial.printf("[epd] PWR VDH=0x%02X VDL=0x%02X\n", g_vdh, g_vdl);
}
int g_vdcs = 0x00;        // VCOM 直流偏置: 0V = 实测最优(原厂值 0x0F=-0.75V 会导致白底过冲)  /* 0x0F */
void epdSetVdcs(int v) {
  g_vdcs = v < 0 ? 0 : (v > 0x50 ? 0x50 : v);
  uint8_t d[] = {(uint8_t)g_vdcs};
  cmdData(0x82, d, 1);
  Serial.printf("[epd] VDCS = 0x%02X (%.2fV)\n", g_vdcs, -(g_vdcs * 0.05));
}
void epdSetTse(int on) {
  g_tse = on ? 1 : 0;
  uint8_t v[] = {(uint8_t)(g_tse ? 0x80 : 0x00)};
  cmdData(0x41, v, 1);    // TSE: bit7 使能, 低4位为温度偏移校准
  Serial.printf("[epd] 温度补偿 TSE = %s\n", g_tse ? "开(0x80)" : "关(0x00)");
}

void epdBuildLut() {
  memset(g_lVcom, 0, sizeof(g_lVcom));
  memset(g_lWw, 0, sizeof(g_lWw));
  memset(g_lBw, 0, sizeof(g_lBw));
  memset(g_lWb, 0, sizeof(g_lWb));
  memset(g_lBb, 0, sizeof(g_lBb));
  g_lVcom[0] = g_lWw[0] = g_lBw[0] = g_lWb[0] = g_lBb[0] = 0x01;
  for (int i = 1; i < 7; i++) {           // 默认全空转(电平 0, 1 帧)
    g_lVcom[i] = g_lWw[i] = g_lBw[i] = g_lWb[i] = g_lBb[i] = 0x01;
  }
  // Phase D(放电): 电平 0 + g_calD 帧, 五个 LUT 一致
  if (g_calD > 0) {
    g_lVcom[3] = g_lWw[3] = g_lBw[3] = g_lWb[3] = g_lBb[3] = (uint8_t)g_calD;
  }
  for (int sl = 0; sl < 2; sl++) {
    int wf = g_calW[sl], bf = g_calB[sl];
    int vf = wf > bf ? wf : bf;           // 共电极跟随较长的那个, 保持对齐
    if (vf) g_lVcom[1 + sl] = (uint8_t)vf;
    if (wf) { g_lWw[1 + sl] = (uint8_t)(0x80 | wf); g_lWb[1 + sl] = (uint8_t)(0x80 | wf); }
    if (bf) { g_lBw[1 + sl] = (uint8_t)(0x40 | bf); g_lBb[1 + sl] = (uint8_t)(0x40 | bf); }
  }
  Serial.printf("[cal] 白推 %d+%d | 黑推 %d+%d | 放电 %d 帧\n",
                g_calW[0], g_calW[1], g_calB[0], g_calB[1], g_calD);
}

static void loadLut() {
  if (g_lutSet == 0) return;            // 0 = 不装载, 用芯片 OTP 波形
  cmdData(0x20, g_lVcom, 56);
  cmdData(0x21, g_lWw, 42);
  cmdData(0x24, g_lBw, 42);
  cmdData(0x22, g_lWb, 56);
  cmdData(0x23, g_lBb, 42);
}

// 原厂局部刷新 LUT(0x4203ba48): 极短脉冲, 前 7 字节有效其余为 0, 所以不做黑白反转
static void loadPartialLut() {
  cmdData(0x20, LUTP_VCOM, sizeof(LUTP_VCOM));
  cmdData(0x21, LUTP_WW, sizeof(LUTP_WW));
  cmdData(0x22, LUTP_WB, sizeof(LUTP_WB));
  cmdData(0x23, LUTP_BB, sizeof(LUTP_BB));
  cmdData(0x24, LUTP_BW, sizeof(LUTP_BW));
  Serial.println("[epd] 装载 LUT(局部短脉冲)");
}

// ---------- 局部刷新(窗口) ----------
int g_partialMode = 1;   // 默认走按行窗口局部刷新(基线为 0=全屏刷)
int g_partialStrong = 0;
int g_swapPlanes = 0;
int g_samePlane = 1;
int g_winByteUnit = 0;  // 1=0x90 的 X 用字节列   // 1=两个平面写同一帧(原厂做法, 默认)   // 1=交换 0x10/0x13 两个平面  // 1=局部窗口但用全长脉冲LUT   // 0=整屏全刷 1=窗口局部刷新
int g_winOrder = 0;
int g_winFull = 0;                   // 1=窗口恒为整屏(用于区分波形不够 vs 窗口几何错)
// 窗口有效性自测: 只设 h 行窗口, 发整帧数据, 看 DRF 耗时是否随 h 变化
void epdWindowTest(int h) {
  if (h < 8) h = 8;
  if (h > EPD_H) h = EPD_H;
  loadPartialLut();
  cmd(0x91);
  cmd(0x90);
  uint8_t win[7] = {0x00, (uint8_t)(EPD_W - 1), 0x00, 0x00,
                    (uint8_t)((h - 1) >> 8), (uint8_t)((h - 1) & 0xFF), 0x01};
  data(win, 7);
  cmd(0x10);
  digitalWrite(PIN_EPD_DC, HIGH); digitalWrite(PIN_EPD_CS, LOW);
  for (int y = 0; y < h; y++) for (int i = 0; i < EPD_STRIDE; i++) SPI.transfer(0xFF);
  digitalWrite(PIN_EPD_CS, HIGH);
  cmd(0x13);
  digitalWrite(PIN_EPD_DC, HIGH); digitalWrite(PIN_EPD_CS, LOW);
  for (int y = 0; y < h; y++) for (int i = 0; i < EPD_STRIDE; i++) SPI.transfer(0x00);
  digitalWrite(PIN_EPD_CS, HIGH);
  cmd(0x92);
  uint8_t a[] = {0xA5};
  uint32_t t = millis();
  cmdData(0x17, a, 1);
  epdBusyWait(15000);
  Serial.printf("[wintest] h=%d DRF %lums\n", h, (unsigned long)(millis() - t));
}

int g_sendOld = 0;                   // 1=额外发 0x10(自己算的旧图)。芯片 DRF 后会自动新→旧, 发它反而覆盖正确基准
int g_pRepeat = 1;                   // 一次翻页连刷几轮局部波形(整帧发送后应 1 轮就够)
static bool g_windowDirty = false;   // 上次是否设过局部窗口      // 0: x0,x1,y0h,y0l,y1h,y1l  1: 另一顺序(待验证)

static void setPartialWindow(int x0, int x1, int y0, int y1) {
  cmd(0x90);                       // partial in
  uint8_t d[7];
  if (g_winOrder == 0) {
    d[0] = x0 & 0xFF; d[1] = x1 & 0xFF;
    d[2] = (y0 >> 8) & 0xFF; d[3] = y0 & 0xFF;
    d[4] = (y1 >> 8) & 0xFF; d[5] = y1 & 0xFF;
  } else {
    d[0] = x1 & 0xFF; d[1] = x0 & 0xFF;
    d[2] = y0 & 0xFF; d[3] = (y0 >> 8) & 0xFF;
    d[4] = y1 & 0xFF; d[5] = (y1 >> 8) & 0xFF;
  }
  d[6] = 0x01;
  data(d, 7);
}

void epdSetPartial(int on) { g_partialMode = on ? 1 : 0; }
void epdSetPartialStrong(int on) { g_partialStrong = on ? 1 : 0; }
void epdSetSwap(int on) { g_swapPlanes = on ? 1 : 0; }
void epdSetSamePlane(int on) { g_samePlane = on ? 1 : 0; }
void epdSetWinUnit(int on) { g_winByteUnit = on ? 1 : 0; }
void epdSetWinOrder(int v) { g_winOrder = v ? 1 : 0; }
void epdSetWinFull(int v) { g_winFull = v ? 1 : 0; }
void epdSetPartialRepeat(int n) { g_pRepeat = n < 1 ? 1 : (n > 6 ? 6 : n); }
void epdSetSendOld(int v) { g_sendOld = v ? 1 : 0; }


// 返回 true 表示已用局部刷新完成; false 表示无变化
// ---------- 局部刷新(按行窗口) ----------
// 已验证的窗口机制(2026-12-06, 用户目视确认):
//   GSST(0x65): HST=源起始列, VST=扫描/读取起始行(物理行)
//   TRES(0x61): HRES=有效宽,  VRES=从 VST 起往下扫多少行
//   数据永远从 SRAM 第 0 行顺序写 -> 要更新第 y0 行必须先发 y0 行填充
// 说明: 列方向仍按全宽发送(控制器按整行 30 字节解析, 从行首开始),
//       所以窗口是"整宽 × 若干行"的横带, 不是任意矩形。
bool epdDisplayPartial(const uint8_t *fb) {
  if (!g_prevValid) return false;

  // 逐像素求差分外接框
  int minX = EPD_W, maxX = -1, minY = EPD_H, maxY = -1;
  for (int y = 0; y < EPD_H; y++) {
    const uint8_t *a = fb + y * EPD_STRIDE, *b = g_prev + y * EPD_STRIDE;
    for (int i = 0; i < EPD_STRIDE; i++) {
      uint8_t d = a[i] ^ b[i];
      if (!d) continue;
      if (y < minY) minY = y;
      if (y > maxY) maxY = y;
      for (int bit = 0; bit < 8; bit++)
        if (d & (0x80 >> bit)) {
          int x = i * 8 + bit;
          if (x < minX) minX = x;
          if (x > maxX) maxX = x;
        }
    }
  }
  if (maxX < 0) { Serial.println("[partial] 无变化, 跳过"); return false; }

  // x 按 8 位对齐(数据以字节为单位), y 向上取整到 8(原厂做法)
  int x0 = (minX / 8) * 8;
  int x1 = ((maxX / 8) + 1) * 8 - 1;
  if (x1 > EPD_W - 1) x1 = EPD_W - 1;
  int y0 = minY;
  int h = ((maxY - minY + 1 + 7) / 8) * 8;
  if (y0 + h > EPD_H) h = EPD_H - y0;
  int y1 = y0 + h - 1;
  // 差分面积大(=翻页)时用整屏窗口: 四周不驱动会让被驱动区与边界的白色不一致,
  // 整体反光率变化 -> 肉眼感到"亮了一下"。窗口只对局部小改动才省得下来。
  long cov = (long)(x1 - x0 + 1) * h * 100 / ((long)EPD_W * EPD_H);
  if (cov > 50) {
    x0 = 0; x1 = EPD_W - 1; y0 = 0; h = EPD_H; y1 = EPD_H - 1;
    Serial.printf("[partial] 差分占 %ld%% -> 改用整屏窗口\n", cov);
  }
  int nb = (x1 / 8) - (x0 / 8) + 1;      // 每行字节数
  Serial.printf("[partial] 差分 x%d..%d y%d..%d -> 窗口 (%d,%d)-(%d,%d) 每行%d字节 占%d%% 屏\n",
                minX, maxX, minY, maxY, x0, y0, x1, y1, nb,
                (int)(100L * (x1 - x0 + 1) * h / ((long)EPD_W * EPD_H)));

  loadLut();                              // 第 1 套: 单相位快刷、无反相

  // 原厂序列(反汇编 0x4203b984 / 0x4203b468):
  //   0x91 -> 0x90 + 7 字节窗口 -> 0x10 数据 -> 0x13 数据 -> 0x92 -> AUTO(0x17)+0xA5
  cmd(0x91);
  uint8_t win[7] = {
    (uint8_t)(x0 & 0xFF), (uint8_t)(x1 & 0xFF),
    (uint8_t)((y0 >> 8) & 0xFF), (uint8_t)(y0 & 0xFF),
    (uint8_t)((y1 >> 8) & 0xFF), (uint8_t)(y1 & 0xFF),
    0x01
  };
  cmd(0x90);
  data(win, 7);

  // 0x10 与 0x13 发同一份数据(原厂如此): 芯片自己拿内部上一帧做差分,
  // 只有真正变化的像素被驱动 -> 旧字渐淡、新字渐显, 不闪。
  for (int pass = 0; pass < 2; pass++) {
    cmd(pass ? 0x13 : 0x10);
    digitalWrite(PIN_EPD_DC, HIGH); digitalWrite(PIN_EPD_CS, LOW);
    for (int y = y0; y <= y1; y++) {
      const uint8_t *row = fb + y * EPD_STRIDE + (x0 / 8);
      for (int i = 0; i < nb; i++) SPI.transfer((uint8_t)(~row[i]));
    }
    digitalWrite(PIN_EPD_CS, HIGH);
  }
  cmd(0x92);

  // 面板在 epdInit 里已 Power ON, 这里直接 DRF, 不做 PON/POF 电源循环。
  // 每次翻页通断一次电源会在电压建立/撤除时产生可见的明暗跳变。
  uint32_t t = millis();
  // 两段式补偿: 面板变亮集中在刷新前 60~80ms, 之后回落。
  // 前段压 1.8x, 后段回到基准值; 两次切换都用渐变, 避免自己造出可见的台阶。
  int saved10 = epdLightPct10();
  int baseDrop = saved10 * g_blComp10 / 1000;
  int peakDrop = baseDrop * g_blPeakK10 / 10;
  int baseL = saved10 - baseDrop;
  int peakL = saved10 - peakDrop;
  auto ramp = [](int from, int to, int steps, int ms) {
    if (from == to) return;
    for (int i = 1; i <= steps; i++) {
      applyLightFine(from + (to - from) * i / steps);
      delay(ms);
    }
  };
  ramp(saved10, peakL, 5, 2);            // 快速压到前段深度
  uint32_t t0 = millis();
  cmd(0x12);                              // 原厂: DRF 不带参数
  while (millis() - t0 < (uint32_t)g_blPeakMs && digitalRead(PIN_EPD_BUSY) == LOW) {
    if (g_epdPump) g_epdPump();
    delay(2);
  }
  ramp(peakL, baseL, 6, 2);              // 回落到基准
  epdPostDfrWait(1500, 500);             // 剩余等待(内部会继续采样输入)
  bool ok = !g_busyStuck;
  ramp(baseL, saved10, 5, 2);            // 恢复
  memcpy(g_prev, fb, EPD_STRIDE * EPD_H);
  g_prevValid = true;
  return true;
}

// 矩形窗口自测: 验证 HST(列起点) 是否和 VST(行起点) 一样可用。
// 数据按"整宽 30 字节/行"从 SRAM 第 0 行写起, 前面补 y0 行; 只在 [x0,x0+w) × [y0,y0+h) 画黑块。
// 预期: 黑块出现在 (x0,y0) 处、其余不动 -> 列窗口成立; 黑块贴左边缘 -> HST 被忽略。
void epdWindowTest2(int x0, int w, int y0, int h) {
  if (x0 < 0) x0 = 0;
  if (w < 8) w = 8;
  if (x0 + w > EPD_W) w = EPD_W - x0;
  if (y0 < 0) y0 = 0;
  if (h < 8) h = 8;
  if (y0 + h > EPD_H) h = EPD_H - y0;
  w = (w / 4) * 4;  x0 = (x0 / 4) * 4;   // HRES/HST 都是 4 的倍数

  // GSST: [1]=HST[7:2](单位 4px), [2]=VST[9:8], [3]=VST[7:0]
  uint8_t gsst[4] = {0x00, (uint8_t)(x0 & 0xFC),
                     (uint8_t)((y0 >> 8) & 0x03), (uint8_t)(y0 & 0xFF)};
  cmdData(0x65, gsst, 4);
  // TRES: [0]=HRES[9:8], [1]=HRES[7:2], [2]=VRES[9:8], [3]=VRES[7:0]
  uint8_t tres[4] = {0x00, (uint8_t)(w & 0xFC),
                     (uint8_t)((h >> 8) & 0x03), (uint8_t)(h & 0xFF)};
  cmdData(0x61, tres, 4);
  Serial.printf("[wtest2] HST=%d(0x%02X) HRES=%d | VST=%d VRES=%d\n",
                x0, x0 & 0xFC, w, y0, h);

  loadLut();
  uint8_t row[EPD_STRIDE];
  cmd(0x10);
  digitalWrite(PIN_EPD_DC, HIGH); digitalWrite(PIN_EPD_CS, LOW);
  for (int y = 0; y < y0 + h; y++) {
    memset(row, 0xFF, sizeof(row));                 // 0xFF = 白
    if (y >= y0) {
      for (int x = x0; x < x0 + w; x++) row[x >> 3] &= (uint8_t)~(0x80 >> (x & 7));  // 0 = 黑
    }
    for (int i = 0; i < EPD_STRIDE; i++) SPI.transfer(row[i]);
  }
  digitalWrite(PIN_EPD_CS, HIGH);

  cmd(0x11); delay(5);
  uint8_t drf[] = {0x00};
  uint32_t t = millis();
  cmdData(0x12, drf, 1);
  delay(100);
  epdBusyWait(15000);
  Serial.printf("[wtest2] DRF %lums\n", (unsigned long)(millis() - t));

  uint8_t g0[4] = {0x00, 0x00, 0x00, 0x00};
  cmdData(0x65, g0, 4);
  uint8_t t0[4] = {0x00, (uint8_t)(EPD_W & 0xFC), 0x01, (uint8_t)(EPD_H & 0xFF)};
  cmdData(0x61, t0, 4);
  g_prevValid = false;   // 这次写入不是正文, 作废差分基准
}

void epdSetLut(int n) { g_lutSet = (n == 2) ? 2 : 1; }
void epdSetMode(int n) { g_dualPlane = (n == 0) ? 0 : 1; }
void epdSetDiff(int n) { g_diffMode = (n == 0) ? 0 : 1; }

void epdDisplay(const uint8_t *fb) {
  loadLut();
  uint32_t t0 = millis();

  if (g_dualPlane) {
    // 原厂方式: 两个 1bpp 平面, 每个 12480 字节(240*416/8)
    // 0x10 = 目标帧(要显示的内容), 0x13 = 基准帧。
    // 整屏刷新时基准发 0xFF(全白), 这是文档 8.5 记录的做法, 否则会刷成整屏纯白。
    cmd(0x10);                        // 两平面同一帧(之前验证可正常显示)
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    for (int i = 0; i < EPD_STRIDE * EPD_H; i++) SPI.transfer((uint8_t)(~fb[i]));
    digitalWrite(PIN_EPD_CS, HIGH);

    cmd(0x13);
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    for (int i = 0; i < EPD_STRIDE * EPD_H; i++) SPI.transfer((uint8_t)(~fb[i]));
    digitalWrite(PIN_EPD_CS, HIGH);
  } else {
    // 旧方式: 单平面 2bpp
    cmd(0x10);
    uint8_t row[EPD_W / 4];
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    for (int y = 0; y < EPD_H; y++) {
      const uint8_t *src = fb + y * EPD_STRIDE;
      for (int x = 0; x < EPD_W; x += 4) {
        uint8_t byte = 0;
        for (int k = 0; k < 4; k++) {
          bool black = src[(x + k) >> 3] & (0x80 >> ((x + k) & 7));
          byte |= (black ? EPD_BLACK : EPD_WHITE) << (6 - 2 * k);
        }
        row[x / 4] = byte;
      }
      for (int i = 0; i < (int)sizeof(row); i++) SPI.transfer(row[i]);
    }
    digitalWrite(PIN_EPD_CS, HIGH);
  }

  // DSP(0x11): 通知芯片一帧数据已发完, 它检查 data_flag 后才允许刷新。
  // 之前一直没发, 芯片可能处于"数据未确认"状态。
  cmd(0x11);
  delay(5);

  Serial.println("[epd] DRF 刷新");
  uint8_t drf[] = {0x00};
  uint32_t t1 = millis();
  cmdData(0x12, drf, 1);
  delay(100);
  epdPostDfrWait(2500, 1800);           // 整屏刷新实测 ~1.5s
  bool ok = !g_busyStuck;
  memcpy(g_prev, fb, EPD_STRIDE * EPD_H);
  g_prevValid = true;
  Serial.printf("[epd] 发帧 %lums, DRF %lums busy_ok=%d mode=%s\n",
                (unsigned long)(t1 - t0), (unsigned long)(millis() - t1), ok,
                g_dualPlane ? "双平面1bpp" : "单平面2bpp");
}

// 整屏填充: 走和 epdDisplay 相同的双平面格式, 并同步更新差分基准
void epdClear(uint8_t c2) {
  if (g_windowDirty) {                  // 只有用过局部窗口才需要重置
    epdReinit();
    g_windowDirty = false;
  }
  bool white = (c2 & 1) != 0;          // 0=黑 1=白
  uint8_t val = white ? 0xFF : 0x00;   // 面板编码: 1=白
  loadLut();

  cmd(0x10);
  digitalWrite(PIN_EPD_DC, HIGH);
  digitalWrite(PIN_EPD_CS, LOW);
  for (int i = 0; i < EPD_STRIDE * EPD_H; i++) SPI.transfer(val);
  digitalWrite(PIN_EPD_CS, HIGH);

  cmd(0x13);
  digitalWrite(PIN_EPD_DC, HIGH);
  digitalWrite(PIN_EPD_CS, LOW);
  for (int i = 0; i < EPD_STRIDE * EPD_H; i++) SPI.transfer(0xFF);
  digitalWrite(PIN_EPD_CS, HIGH);

  uint32_t t1 = millis();
  cmd(0x12);                              // 原厂: DRF 不带参数
  delay(100);
  epdBusyWait(15000);
  Serial.printf("[epd] 清屏(%s) DRF %lums\n", white ? "白" : "黑",
                (unsigned long)(millis() - t1));

  // 面板现在就是这一色, 同步基准(我们的约定 1=黑)
  memset(g_prev, white ? 0x00 : 0xFF, EPD_STRIDE * EPD_H);
  g_prevValid = true;
}

void epdSleep() {
  uint8_t v[] = {0x00};
  cmdData(0x02, v, 1);  // POF
  epdBusyWait(5000);
  delay(100);
  uint8_t s[] = {0xA5};
  cmdData(0x07, s, 1);  // DSLP
  Serial.println("[epd] 已进入深睡(需硬复位唤醒)");
}

static String sampleBusy(int n, int ms) {
  String t;
  for (int i = 0; i < n; i++) {
    t += digitalRead(PIN_EPD_BUSY) ? '1' : '0';
    delay(ms);
  }
  return t;
}

void epdProbe() {
  pinMode(PIN_EPD_BUSY, INPUT_PULLDOWN); delay(30);
  int pd0 = digitalRead(PIN_EPD_BUSY);
  pinMode(PIN_EPD_BUSY, INPUT_PULLUP); delay(30);
  int pu0 = digitalRead(PIN_EPD_BUSY);
  Serial.printf("[probe] init 前 BUSY 上拉=%d 下拉=%d -> %s\n", pu0, pd0,
                pu0 == pd0 ? (pu0 ? "驱动(高)" : "驱动(低)") : "悬空");

  digitalWrite(PIN_EPD_RST, LOW);
  delay(10);
  digitalWrite(PIN_EPD_RST, HIGH);
  Serial.print("[probe] 复位后 3s: ");
  Serial.println(sampleBusy(120, 25));

  seqPre();
  Serial.print("[probe] PON 后 1s 细采(5ms): ");
  cmd(0x04);
  Serial.println(sampleBusy(200, 5));
  Serial.print("[probe] PON 后 8s: ");
  Serial.println(sampleBusy(160, 50));

  Serial.print("[probe] DRF 后 5s: ");
  cmd(0x12);
  Serial.println(sampleBusy(100, 50));
  Serial.print("[probe] DRF 后 5-25s: ");
  Serial.println(sampleBusy(200, 100));

  uint8_t s[] = {0xA5};
  cmdData(0x07, s, 1);
  delay(200);
  pinMode(PIN_EPD_BUSY, INPUT_PULLDOWN); delay(30);
  int d2 = digitalRead(PIN_EPD_BUSY);
  pinMode(PIN_EPD_BUSY, INPUT_PULLUP); delay(30);
  int u2 = digitalRead(PIN_EPD_BUSY);
  Serial.printf("[probe] DSLP 后 BUSY 上拉=%d 下拉=%d -> %s\n", u2, d2,
                u2 == d2 ? "仍在被驱动" : "悬空(SPI 通)");
}
