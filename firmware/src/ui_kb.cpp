#include "ui_kb.h"
#include "render.h"
#include "epd_ist7163.h"
#include "ui_bar.h"

// 键面字符表: 两页, 每页 4 行 × 10 键
static const char *kPages[3][KB_ROWS] = {
    {"abcdefg", "hijklmn", "opqrstu", "vwxyz.."},
    {"ABCDEFG", "HIJKLMN", "OPQRSTU", "VWXYZ.."},
    {"1234567", "890.:/-", "@#%&*+=", "()[]{}_"},   // 0 必须在: 输入 IP 少不了
};
#define KB_PAGES 3

#define KB_MARGIN 8
#define KB_KEY_X(c) (KB_MARGIN + (c) * KB_KEY_W)
#define KB_KEY_Y(r) (KB_TOP + (r) * KB_KEY_H)

// 底部 5 个功能键: 取消 / 换页 / 空格 / 退格 / 完成
#define KB_BTN_COUNT 5
#define KB_BTN_W 44
#define KB_BTN_GAP 1

static void fillRect(uint8_t *fb, int x0, int y0, int x1, int y1, bool on) {
  for (int y = y0; y < y1; y++) {
    if (y < 0 || y >= EPD_H) continue;
    for (int x = x0; x < x1; x++) {
      if (x < 0 || x >= EPD_W) continue;
      uint8_t *p = &fb[y * EPD_STRIDE + (x >> 3)];
      if (on) *p |= 0x80 >> (x & 7);
      else *p &= ~(0x80 >> (x & 7));
    }
  }
}

static void frame(uint8_t *fb, int x0, int y0, int x1, int y1) {
  for (int x = x0; x <= x1; x++) { fillRect(fb, x, y0, x + 1, y0 + 1, true); fillRect(fb, x, y1, x + 1, y1 + 1, true); }
  for (int y = y0; y <= y1; y++) { fillRect(fb, x0, y, x0 + 1, y + 1, true); fillRect(fb, x1, y, x1 + 1, y + 1, true); }
}

static void centerText(const FontTables &ft, uint8_t *fb, int x0, int x1, int y, const char *s) {
  int w = textWidth(ft, s);
  drawText(ft, fb, x0 + ((x1 - x0 + 1) - w) / 2, y, s);
}

void kbDraw(const FontTables &ft, uint8_t *fb, const KbLayout &kb) {
  memset(fb, 0, EPD_STRIDE * EPD_H);
  uiBarDraw(ft, fb, kb.title ? kb.title : "", "", "");
  // 提示并到顶栏右侧, 输入框和按键区之间没有空位, 放哪都会压到键
  if (kb.hint && *kb.hint) {
    int w = textWidth(ft, kb.hint);
    drawText(ft, fb, EPD_W - KB_MARGIN - w, UI_BAR_TEXT_Y, kb.hint);
  }

  // 输入框: 显示已输入内容(密码模式打点), 末尾留一个光标方块
  const int fx0 = KB_MARGIN, fx1 = EPD_W - KB_MARGIN - 1;
  frame(fb, fx0, 26, fx1, 26 + 25);
  char shown[80];
  int n = kb.textLen < 60 ? kb.textLen : 60;
  for (int i = 0; i < n; i++) shown[i] = kb.masked ? '*' : kb.text[i];
  shown[n] = 0;
  // 太长就从尾部截断显示(编辑时关心的是末尾)
  const char *disp = shown;
  while (*disp && textWidth(ft, disp) > (fx1 - fx0 - 20)) disp++;
  int tx = drawText(ft, fb, fx0 + 4, 30, disp);
  fillRect(fb, tx + 1, 30, tx + 3, 30 + 16, true);   // 光标

  // 字符键
  for (int r = 0; r < KB_ROWS; r++) {
    const char *row = kPages[kb.page % KB_PAGES][r];
    for (int c = 0; c < KB_COLS; c++) {
      int x0 = KB_KEY_X(c), y0 = KB_KEY_Y(r);
      frame(fb, x0, y0, x0 + KB_KEY_W - 2, y0 + KB_KEY_H - 2);
      char one[2] = {row[c], 0};
      centerText(ft, fb, x0, x0 + KB_KEY_W - 2, y0 + (KB_KEY_H - 16) / 2, one);
    }
  }

  // 底部功能键
  static const char *btn[KB_BTN_COUNT] = {"取消", "ABC", "空格", "退格", "完成"};
  for (int i = 0; i < KB_BTN_COUNT; i++) {
    int x0 = KB_MARGIN + i * (KB_BTN_W + KB_BTN_GAP);
    frame(fb, x0, KB_BOTTOM_Y, x0 + KB_BTN_W - 1, KB_BOTTOM_Y + KB_BTN_H);
    const char *label = (i == 1) ? (kb.page == 0 ? "ABC" : (kb.page == 1 ? "123" : "abc")) : btn[i];
    centerText(ft, fb, x0, x0 + KB_BTN_W - 1, KB_BOTTOM_Y + (KB_BTN_H - 16) / 2, label);
  }
}

bool kbHitField(int y) { return y >= 26 && y <= 52; }

int kbHit(int x, int y) {
  // 字符键交给 kbCharAt() 取字符, 这里只报底部功能键
  if (y >= KB_TOP && y < KB_TOP + KB_ROWS * KB_KEY_H) return KB_NONE;
  if (y >= KB_BOTTOM_Y && y <= KB_BOTTOM_Y + KB_BTN_H) {
    int i = (x - KB_MARGIN) / (KB_BTN_W + KB_BTN_GAP);
    if (x < KB_MARGIN || i < 0 || i >= KB_BTN_COUNT) return KB_NONE;
    switch (i) {
      case 0: return KB_CANCEL;
      case 1: return KB_PAGE;
      case 2: return KB_SPACE;
      case 3: return KB_DEL;
      default: return KB_OK;
    }
  }
  return KB_NONE;
}

// 把屏幕坐标换成"这一键的字符"; 未命中返回 0
char kbCharAt(int x, int y, int page) {
  if (y < KB_TOP || y >= KB_TOP + KB_ROWS * KB_KEY_H) return 0;
  int r = (y - KB_TOP) / KB_KEY_H;
  int c = (x - KB_MARGIN) / KB_KEY_W;
  if (x < KB_MARGIN || c < 0 || c >= KB_COLS) return 0;
  return kPages[page % KB_PAGES][r][c];
}
