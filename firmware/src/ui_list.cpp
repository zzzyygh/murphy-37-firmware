#include "ui_list.h"
#include "render.h"
#include "epd_ist7163.h"
#include "ui_bar.h"

// ---- 布局常量(唯一来源) ----
static const int M        = 8;              // 左右边距
static const int RULE_Y   = UI_BAR_RULE_Y;  // 状态栏下的细分隔线
static const int BAND_Y   = RULE_Y + 4;     // 黑带标题顶部
static const int BAND_H   = 26;             // 黑带标题高度
static const int LIST_Y   = BAND_Y + BAND_H + 2;
static const int LIST_BOT = 22;             // 底部留白(让出底栏)
static const int TEXT_DX  = 8;              // 行内左侧缩进

int uiListTop() { return LIST_Y; }

int uiListRows(int rowH) {
  if (rowH <= 0) return 1;
  int n = (EPD_H - LIST_Y - LIST_BOT) / rowH;
  return n < 1 ? 1 : n;
}

// 按像素宽度截断 UTF-8, 末尾补 "..."(宽度不够时回退到放得下为止)
static void clipToWidth(const FontTables &ft, const char *s, int maxW,
                        char *out, size_t cap) {
  size_t o = 0;
  int w = 0;
  out[0] = 0;
  const char *p = s;
  while (*p) {
    uint8_t c = (uint8_t)*p;
    int nb = c < 0x80 ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
    char one[5];
    if (nb > 4) nb = 1;
    memcpy(one, p, nb);
    one[nb] = 0;
    int cw = textWidth(ft, one);
    if (w + cw + textWidth(ft, "...") > maxW) break;   // 给省略号留位
    if (o + nb + 4 >= cap) break;
    memcpy(out + o, p, nb);
    o += nb;
    out[o] = 0;
    w += cw;
    p += nb;
  }
  if (*p) {                                    // 有截断 -> 补省略号
    if (w + textWidth(ft, "...") <= maxW) strcat(out, "...");
  }
}

static void fillRect(uint8_t *fb, int x0, int y0, int x1, int y1) {
  for (int y = y0; y < y1 && y < EPD_H; y++) {
    if (y < 0) continue;
    uint8_t *row = fb + y * EPD_STRIDE;
    for (int x = x0; x < x1; x++) {
      if (x < 0 || x >= EPD_W) continue;
      row[x >> 3] |= 0x80 >> (x & 7);
    }
  }
}

// 在黑底上写白字: 先把字形画到临时行缓冲再取反? 这里用直接清位实现,
// 只有黑带(已整块填黑)才这么用, 不会误清别处。
static void whiteText(const FontTables &ft, uint8_t *fb, int x, int y, const char *s) {
  for (const char *p = s; *p;) {
    uint8_t c = (uint8_t)*p;
    int nb = c < 0x80 ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
    char one[5];
    if (nb > 4) nb = 1;
    memcpy(one, p, nb);
    one[nb] = 0;
    int w = 0;
    // 借用 fontGlyph 拿到点阵, 但需要自己按位清黑
    uint32_t cp = 0;
    {
      const uint8_t *q = (const uint8_t *)one;
      if (nb == 1) cp = q[0];
      else if (nb == 2) cp = ((q[0] & 0x1F) << 6) | (q[1] & 0x3F);
      else if (nb == 3) cp = ((q[0] & 0x0F) << 12) | ((q[1] & 0x3F) << 6) | (q[2] & 0x3F);
      else cp = ((q[0] & 0x07) << 18) | ((q[1] & 0x3F) << 12) | ((q[2] & 0x3F) << 6) | (q[3] & 0x3F);
    }
    const uint8_t *g = fontGlyph(ft, cp, &w);
    if (g) {
      // 行跨按 (w+7)/8 算 —— ASCII 现在最宽 10px(占 2 字节), 不能假定"宽 8 = 1 字节"
      int stride = (w + 7) / 8;
      int h = ft.px > 0 ? ft.px : 16;
      for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
          if (!(g[row * stride + (col >> 3)] & (0x80 >> (col & 7)))) continue;
          int px = x + col, py = y + row;
          if (px < 0 || px >= EPD_W || py < 0 || py >= EPD_H) continue;
          fb[py * EPD_STRIDE + (px >> 3)] &= ~(0x80 >> (px & 7));
        }
      }
    }
    x += w;
    p += nb;
  }
}

void uiBandDraw(const FontTables &ft, uint8_t *fb, const char *title, const char *meta) {
  fillRect(fb, 0, BAND_Y, EPD_W, BAND_Y + BAND_H);
  int ty = BAND_Y + (BAND_H - 16 + 1) / 2;   // 略微下移, 视觉更居中
  if (title && *title) whiteText(ft, fb, M, ty, title);
  if (meta && *meta) {
    int w = textWidth(ft, meta);
    whiteText(ft, fb, EPD_W - M - w, ty, meta);
  }
}

void uiCenterText(const FontTables &ft, uint8_t *fb, int y, const char *s) {
  if (!s || !*s) return;
  int w = textWidth(ft, s);
  drawText(ft, fb, (EPD_W - w) / 2, y, s);
}

void uiListDraw(const FontTables &ft, uint8_t *fb, const UiListSpec &s) {

  uiBandDraw(ft, fb, s.title, s.meta);

  int cap = uiListRows(s.rowH);
  int n = s.n > cap ? cap : s.n;
  int textW = EPD_W - M - (M + s.gutter + (s.gutter ? 8 : 0));

  char buf[256];
  for (int i = 0; i < n; i++) {
    int ry = LIST_Y + i * s.rowH;
    bool sel = (i == s.sel);
    if (sel) fillRect(fb, 0, ry, EPD_W, ry + s.rowH);
    int ly = ry + (s.rowH - 16) / 2;

    int x = M;
    if (s.gutter > 0) {
      char num[12];
      snprintf(num, sizeof(num), "%d", s.firstIdx + i + 1);
      int nw = textWidth(ft, num);
      if (sel) whiteText(ft, fb, M + s.gutter - nw, ly, num);
      else drawText(ft, fb, M + s.gutter - nw, ly, num);
      x = M + s.gutter + 8;
    } else {
      x = M + TEXT_DX;
    }

    const char *val = (s.values && s.values[i]) ? s.values[i] : "";
    int vw = *val ? textWidth(ft, val) : 0;
    const char *item = (s.items && s.items[i]) ? s.items[i] : "";
    clipToWidth(ft, item, textW - (vw ? vw + 8 : 0), buf, sizeof(buf));
    if (sel) whiteText(ft, fb, x, ly, buf);
    else drawText(ft, fb, x, ly, buf);
    if (vw) {
      int vx = EPD_W - M - vw;
      if (sel) whiteText(ft, fb, vx, ly, val);
      else drawText(ft, fb, vx, ly, val);
    }

    // 行间细分隔线(选中行不画, 保持整块反白干净)
    if (!sel && i + 1 < n) {
      int ly2 = ry + s.rowH - 1;
      uint8_t *row = fb + ly2 * EPD_STRIDE;
      for (int xx = M; xx < EPD_W - M; xx++) row[xx >> 3] |= 0x80 >> (xx & 7);
    }
  }

}

int uiListHit(int y, int rowH, int n) {
  if (rowH <= 0 || y < LIST_Y) return -1;
  int idx = (y - LIST_Y) / rowH;
  if (idx < 0 || idx >= n || idx >= uiListRows(rowH)) return -1;
  return idx;
}
