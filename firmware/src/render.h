// 排版: 16px 字格, 全角 16px / ASCII 8px, 240x416, 页边距 8px
#pragma once
#include <Arduino.h>
#include <vector>
#include "epd_ist7163.h"
#include "font.h"

// 与 preview.py 完全一致: 可用行数、折行宽度
#define PAGE_MARGIN 8
#define TOP_BAR_H 16                                  // 顶部状态栏(时间/进度)
#define PAGE_TOP 34                                   // 正文起始 y: 顶栏(含 5px 顶部预留) + 线 + 留白
#define PAGE_BOT (EPD_H - 22)                         // 正文下边界: 让出底栏(16px + 线)
#define PAGE_TEXT_W (EPD_W - 2 * PAGE_MARGIN)         // 232

// 字身像素由加载的字库表决定(16/20/24), 不再做整数倍放大
extern int g_fontPx;       // 当前正文的字身像素
extern int g_lineExtra;    // 额外行距(像素)
int pageCharH();           // 字高 = g_fontPx
int pageCols();            // 每行能放几个全角字
int pageMarginX();         // 左右边距(把整行居中, 左右对称)
int pageLineH();           // 行高 = 字高 + 行距
int pageRows();            // 当前设置下每页行数

// 返回总页数, starts 里是每页起始字符(字节)偏移
int layoutPages(const FontTables &ft, const String &text, std::vector<uint32_t> *starts);
// 从 startChar 开始画满一页
void drawPage(const FontTables &ft, const String &text, uint32_t startChar, uint8_t *fb);
// 在 (x,y) 画一行 UTF-8 文本(字格由字库表决定), 返回结束 x
int drawText(const FontTables &ft, uint8_t *fb, int x, int y, const char *s);
// 一行 UTF-8 文本的像素宽度
int textWidth(const FontTables &ft, const char *s);
