#pragma once
#include <Arduino.h>
#include "font.h"

// 统一列表页: 黑带标题 + 序号栏 + 细分隔线 + 整行反白选中。
// 书架 / 目录 / 菜单都用这一套, 布局常量只在 ui_list.cpp 里定义,
// 绘制与命中引用同一组值, 不会因为两处各写一份而错位。

struct UiListSpec {
  const char *title;          // 黑带左侧标题
  const char *meta;           // 黑带右侧元信息(可 nullptr)
  const char *const *items;   // 行文本
  const char *const *values;  // 行右侧值(可 nullptr), 例如 亮度 70%
  int n;                      // 行数
  int rowH;                   // 行高
  int gutter;                 // 序号栏宽度; 0 = 不画序号
  int firstIdx;               // 首行序号(从 1 开始显示 firstIdx+1)
  int sel;                    // 高亮行, -1 = 无
};

// 一屏能放几行(给定行高)
int uiListRows(int rowH);
// 画一屏列表(会自动把 n 截到 uiListRows)
void uiListDraw(const FontTables &ft, uint8_t *fb, const UiListSpec &s);
// 点击命中(屏幕 y), 返回本页行下标, 未命中 -1
int uiListHit(int y, int rowH, int n);
// 列表区起始 y(黑带之下), 用于判断"点的是标题区还是列表区"
int uiListTop();
// 只画黑带标题(加载页复用同一套标题样式, 保持界面一致)
void uiBandDraw(const FontTables &ft, uint8_t *fb, const char *title, const char *meta);
// 在黑带下方垂直居中画一行文字(受 g_fontScale 影响)
void uiCenterText(const FontTables &ft, uint8_t *fb, int y, const char *s);
