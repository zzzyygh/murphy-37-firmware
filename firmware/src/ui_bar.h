#pragma once
#include <Arduino.h>
#include "font.h"

// 顶部状态栏: y=0..15 三段文字, y=17 一条左右各留 8px 的细分隔线。
#define UI_BAR_H 16
// 外壳压住了屏顶, 顶栏文字要往下让: UI_TOP_INSET 就是被遮掉的高度
#define UI_TOP_INSET 5
#define UI_BAR_TEXT_Y UI_TOP_INSET
#define UI_BAR_RULE_Y (UI_TOP_INSET + 18)

// left 左对齐 / mid 居中 / right 右对齐; 传 nullptr 或空串表示不画。
void uiBarDraw(const FontTables &ft, uint8_t *fb, const char *left, const char *mid, const char *right);

// 底栏: 贴屏幕底部 16px 一行文字, 上方一条细线。用于页码 / 电量这类"常驻但次要"的信息。
#define UI_FOOTER_TOP (EPD_H - 20)        // 底栏文字 y(底部留 4px, 不然贴边像被裁)
void uiFooterDraw(const FontTables &ft, uint8_t *fb, const char *left, const char *mid, const char *right);

// 电池图标(22x11 + 正极凸起), 右对齐到 x1。pct<0 表示未知, 只画空壳。
// 16px 点阵里的 "%" 在 240ppi 上糊成一团, 所以电量用图标+数字表达。
void uiBatteryDraw(uint8_t *fb, int pct, int x1, int y);
#define UI_BATTERY_W 26
// WiFi 图标: level = -1 关闭(不画) / 0 未连接(空心) / 1..4 信号格数
void uiWifiDraw(uint8_t *fb, int level, int x1, int y);
#define UI_WIFI_W 18
