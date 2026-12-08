#pragma once
#include <Arduino.h>
#include "font.h"

// 屏上小键盘: 10 列 × 4 行字符键 + 底部 3 个功能键。
// 只做"按键布局 + 绘制 + 命中", 输入内容与状态由调用方(编辑框)持有。
//
// 布局(240×416):
//   标题        y = 6
//   输入框      y = 26, 高 26 (显示已输入内容 + 光标)
//   字符键区    y = 60 起, 每键 23×34, 4 行
//   底部功能键  y = 60 + 4*34 + 6

#define KB_COLS 7
#define KB_ROWS 4
#define KB_KEY_W 30
#define KB_KEY_H 56
#define KB_TOP 60
#define KB_BOTTOM_Y (EPD_H - 52)
#define KB_BTN_H 36

// 命中结果里的特殊键
#define KB_NONE   (-1)
#define KB_DEL    (-2)   // 退格
#define KB_OK     (-3)   // 确定
#define KB_CANCEL (-4)   // 取消
#define KB_PAGE   (-5)   // 切换字母/符号页
#define KB_SPACE  (-6)   // 空格

struct KbLayout {
  const char *title;     // 顶部标题(如 "WiFi 密码")
  const char *hint;      // 输入框下方提示(可为 nullptr)
  const char *text;      // 已输入内容
  int textLen;
  int page;              // 0 = 字母页, 1 = 数字符号页
  bool masked;           // 密码模式: 只显示 *
};

void kbDraw(const FontTables &ft, uint8_t *fb, const KbLayout &kb);
// 返回按键字符(>0), 或 KB_DEL/KB_OK/KB_CANCEL/KB_PAGE/KB_SPACE, 未命中返回 KB_NONE
int kbHit(int x, int y);
// 是否点在输入框区域(点这里可以等于"继续编辑")
bool kbHitField(int y);
// 屏幕坐标 -> 该键字符; 不在字符键区返回 0
char kbCharAt(int x, int y, int page);
