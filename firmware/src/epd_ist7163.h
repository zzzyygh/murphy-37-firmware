// IST7163CA1 (XZ037 3.7" 240x416 四色) 驱动
// 时序/寄存器序列来自 Waveshare EPD_3in7g 与 Good Display A32-GDEM037F51 demo
#pragma once

// 刷新等待期间的回调: 主程序挂上"只采样不执行"的输入轮询, 避免连点被吞
extern void (*g_epdPump)();

// 刷新期前光补偿(0.1% 精度 + 两段式)
extern int g_blComp;
extern int g_blComp10;
extern int g_blPeakK10;
extern int g_blPeakMs;
int epdLightPct10();
#include <Arduino.h>

#define EPD_W 240
#define EPD_H 416
#define EPD_STRIDE (EPD_W / 8)  // 1bpp 每行字节数

// 引脚: 来自卖家原理图 ESP32_S3_370_4.3
#define PIN_EPD_DIN 3
#define PIN_EPD_CLK 4
#define PIN_EPD_CS 5
#define PIN_EPD_DC 6
#define PIN_EPD_RST 7
#define PIN_EPD_BUSY 8

// 2bpp 像素值(单平面 0x10)。若首次点亮四色映射不对, 只改这两行。
#define EPD_BLACK 0x00
#define EPD_WHITE 0x01

void epdInit();
void epdSetLut(int n);
void epdBuildLut();
extern int g_calW[2];
extern int g_calB[2];
extern int g_calD;
extern int g_tse;
void epdSetTse(int on);
extern int g_vdcs;
void epdSetVdcs(int v);
extern int g_psr2;
void epdSetPsr2(int v);
extern int g_vdh, g_vdl;
void epdSetPwr(int vdh, int vdl);
extern int g_blComp;
void epdSetSpeed(int hz);
void epdSetMode(int n);
void epdSetDiff(int n);
void epdReinit();
void epdSetPartial(int on);
void epdSetPartialStrong(int on);
void epdSetSwap(int on);
void epdSetSamePlane(int on);
void epdSetWinUnit(int on);
void epdSetWinOrder(int v);
void epdSetWinFull(int v);
void epdSetPartialRepeat(int n);
void epdSetSendOld(int v);
void epdWindowTest(int h);
void epdWindowTest2(int x0, int w, int y0, int h);
bool epdDisplayPartial(const uint8_t *fb);
extern int g_partialMode;   // 1=差分快刷 0=每页全刷   // 1=双平面1bpp 0=单平面2bpp   // 运行时改 SPI 时钟   // 1=第一组 2=第二组
void epdDisplay(const uint8_t *fb);  // fb: 1bpp, 1=黑
void epdClear(uint8_t color2bpp);
void epdSleep();
bool epdBusyWait(uint32_t timeoutMs);
// 诊断: 复位与 PON 前后采样 BUSY 时间线, 判断面板是否真的响应
void epdProbe();
