#include "ui_bar.h"
#include "render.h"
#include "epd_ist7163.h"

// 状态栏: y=0..15 三段文字; y=UI_BAR_RULE_Y 一条左右各留 8px 的细分隔线。
// 分隔线不顶到屏幕边缘, 视觉上"收"一点, 比整宽横线干净。
void uiBarDraw(const FontTables &ft, uint8_t *fb, const char *left, const char *mid, const char *right) {

  const int gap = 8;

  int leftEnd = gap;
  if (left && *left) leftEnd = drawText(ft, fb, gap, UI_BAR_TEXT_Y, left);

  int rightStart = EPD_W - gap;
  if (right && *right) {
    int rw = textWidth(ft, right);
    rightStart = EPD_W - gap - rw;
    drawText(ft, fb, rightStart, UI_BAR_TEXT_Y, right);
  }

  // 居中段两侧各留 6px 才画, 免得和左右挤在一起
  if (mid && *mid) {
    int mw = textWidth(ft, mid);
    int mStart = (EPD_W - mw) / 2;
    if (mStart >= leftEnd + 6 && mStart + mw + 6 <= rightStart)
      drawText(ft, fb, mStart, UI_BAR_TEXT_Y, mid);
  }


  // 细分隔线(bit=1 为黑), 左右各留 gap
  uint8_t *row = fb + UI_BAR_RULE_Y * EPD_STRIDE;
  for (int x = gap; x < EPD_W - gap; x++) row[x >> 3] |= 0x80 >> (x & 7);
}

// 底栏: 与状态栏同一套排版, 只是贴底, 细线在文字上方
void uiFooterDraw(const FontTables &ft, uint8_t *fb, const char *left, const char *mid, const char *right) {

  const int gap = 8;
  const int ty = UI_FOOTER_TOP;

  int leftEnd = gap;
  if (left && *left) leftEnd = drawText(ft, fb, gap, ty, left);

  int rightStart = EPD_W - gap;
  if (right && *right) {
    int rw = textWidth(ft, right);
    rightStart = EPD_W - gap - rw;
    drawText(ft, fb, rightStart, ty, right);
  }
  if (mid && *mid) {
    int mw = textWidth(ft, mid);
    int mStart = (EPD_W - mw) / 2;
    if (mStart >= leftEnd + 6 && mStart + mw + 6 <= rightStart)
      drawText(ft, fb, mStart, ty, mid);
  }


  // 三段都没内容就不画线, 免得底栏变成一条空栏
  bool empty = (!left || !*left) && (!mid || !*mid) && (!right || !*right);
  if (empty) return;

  // 细线在文字上方 3px 处, 左右各留 gap
  uint8_t *row = fb + (UI_FOOTER_TOP - 3) * EPD_STRIDE;
  for (int x = gap; x < EPD_W - gap; x++) row[x >> 3] |= 0x80 >> (x & 7);
}

static void setPx(uint8_t *fb, int x, int y) {
  if (x < 0 || x >= EPD_W || y < 0 || y >= EPD_H) return;
  fb[y * EPD_STRIDE + (x >> 3)] |= 0x80 >> (x & 7);
}

void uiBatteryDraw(uint8_t *fb, int pct, int x1, int y) {
  const int w = 20, h = 10;
  int x0 = x1 - w;
  for (int x = x0; x <= x1; x++) { setPx(fb, x, y); setPx(fb, x, y + h - 1); }
  for (int yy = y; yy <= y + h - 1; yy++) { setPx(fb, x0, yy); setPx(fb, x1, yy); }
  for (int yy = y + 3; yy <= y + h - 4; yy++) { setPx(fb, x1 + 1, yy); setPx(fb, x1 + 2, yy); }
  if (pct < 0) return;
  if (pct > 100) pct = 100;
  int fw = (w - 4) * pct / 100;
  for (int yy = y + 2; yy <= y + h - 3; yy++)
    for (int x = x0 + 2; x < x0 + 2 + fw; x++) setPx(fb, x, yy);
}

// 四根递增的柱子表示信号; 未连接时画空心柱 + 一个小叉
void uiWifiDraw(uint8_t *fb, int level, int x1, int y) {
  if (level < 0) return;
  const int bars = 4, bw = 3, gap = 2, hmax = 10;
  int x0 = x1 - (bars * bw + (bars - 1) * gap);
  for (int i = 0; i < bars; i++) {
    int h = 3 + i * 2;
    int bx = x0 + i * (bw + gap);
    int by = y + hmax - h;
    if (level == 0) {                       // 未连接: 只画外框
      for (int yy = by; yy < by + h; yy++) { setPx(fb, bx, yy); setPx(fb, bx + bw - 1, yy); }
      for (int xx = bx; xx < bx + bw; xx++) { setPx(fb, xx, by); setPx(fb, xx, by + h - 1); }
    } else if (i < level) {                 // 已连接: 实心柱
      for (int yy = by; yy < by + h; yy++)
        for (int xx = bx; xx < bx + bw; xx++) setPx(fb, xx, yy);
    }
  }
}
