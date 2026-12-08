#include "render.h"

// 解码一个 UTF-8 字符, 返回其字节数; cp 无效时给 '?'
static int utf8Next(const String &s, uint32_t i, uint32_t *cp) {
  const uint8_t *p = (const uint8_t *)s.c_str() + i;
  uint8_t c = p[0];
  if (c < 0x80) {
    *cp = c;
    return 1;
  }
  int n;
  uint32_t v;
  if ((c & 0xE0) == 0xC0) {
    n = 2; v = c & 0x1F;
  } else if ((c & 0xF0) == 0xE0) {
    n = 3; v = c & 0x0F;
  } else if ((c & 0xF8) == 0xF0) {
    n = 4; v = c & 0x07;
  } else {
    *cp = '?';
    return 1;
  }
  for (int k = 1; k < n; k++) {
    if ((p[k] & 0xC0) != 0x80) {
      *cp = '?';
      return 1;
    }
    v = (v << 6) | (p[k] & 0x3F);
  }
  *cp = v;
  return n;
}

static void plot(uint8_t *fb, int x, int y) {
  if (x < 0 || x >= EPD_W || y < 0 || y >= EPD_H) return;
  fb[y * EPD_STRIDE + (x >> 3)] |= 0x80 >> (x & 7);
}

int g_fontPx = 16;
int g_lineExtra = 2;
int pageCharH() { return g_fontPx; }
int pageLineH() { return pageCharH() + g_lineExtra; }
int pageCols()  { int cw = pageCharH(); return cw > 0 ? (EPD_W - 2 * PAGE_MARGIN) / cw : 1; }
// 整行只能放整数个全角字, 剩下的宽度平分到左右, 否则右边会多出一截
int pageMarginX() { int cw = pageCharH(); int cols = pageCols(); return (EPD_W - cols * cw) / 2; }
int pageRows()  { int r = (PAGE_BOT - PAGE_TOP) / pageLineH(); return r < 1 ? 1 : r; }

// 通用点阵绘制: w×h 字身, 行跨 (w+7)/8 字节, bit=1 黑
void drawGlyph(uint8_t *fb, int x, int y, const uint8_t *g, int w, int h) {
  int stride = (w + 7) / 8;
  for (int row = 0; row < h; row++) {
    for (int col = 0; col < w; col++) {
      if (g[row * stride + (col >> 3)] & (0x80 >> (col & 7))) plot(fb, x + col, y + row);
    }
  }
}


// 不能在行首出现的字符(句读/右括号/右引号); 遇到就让它们留在上一行末尾
static bool noLineStart(uint32_t cp) {
  static const uint32_t t[] = {0x3002, 0xFF0C, 0x3001, 0xFF1B, 0xFF1A, 0xFF1F, 0xFF01,
                               0x201D, 0x2019, 0x300D, 0x3011, 0x300F, 0xFF09, 0x3015};
  for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) if (cp == t[i]) return true;
  return false;
}

int layoutPages(const FontTables &ft, const String &text, std::vector<uint32_t> *starts) {
  starts->clear();
  starts->push_back(0);
  int x = pageMarginX();
  int y = PAGE_TOP;
  const int lineH = pageLineH();
  const int rows = pageRows();
  int lines = 0;
  int lastW = 0;                 // 上一个字的宽度(标点回退时要用)
  uint32_t lastStart = 0;        // 上一个字的起始偏移(跨页回退时要用)
  uint32_t i = 0;
  uint32_t n = text.length();
  while (i < n) {
    uint32_t cp;
    int adv = utf8Next(text, i, &cp);
    if (cp == '\r') { i += adv; continue; }
    if (cp == '\n') {
      x = pageMarginX();
      y += lineH;
      lines++;
      i += adv;
      if (lines >= rows) {
        starts->push_back(i);
        lines = 0;
        y = PAGE_MARGIN;
      }
      continue;
    }
    int w = 16;
    const uint8_t *g = fontGlyph(ft, cp, &w);
    if (!g) {
      i += adv;
      continue;  // 字库缺失时不画, 免得空指针
    }
    int cw = w;
    if (x + cw > EPD_W - pageMarginX()) {
      if (noLineStart(cp)) {
        // 标点不能落行首, 但 24px 字 + 12px 边距时右边只剩 12px, 挂不出去:
        // 把"上一个字 + 标点"一起移到下一行(标准中文排版做法), 既不裁切也不重叠
        x = pageMarginX() + lastW;
        y += lineH;
        lines++;
        if (lines >= rows) {
          // 关键: 回退时页面要从"上一个字"开始, 否则新页第一行只剩一个标点
          starts->push_back(lastStart);
          lines = 0;
          y = PAGE_MARGIN;
          x = pageMarginX() + lastW;
        }
      } else {
        x = pageMarginX();
        y += lineH;
        lines++;
        if (lines >= rows) {
          starts->push_back(i);
          lines = 0;
          y = PAGE_MARGIN;
        }
      }
    }
    lastW = cw;
    lastStart = i;
    x += cw;
    i += adv;
  }
  // 最后一页有内容才计入; 若恰好整页结束且已推入新页, 去掉空页
  if (starts->size() > 1 && (*starts)[starts->size() - 1] >= n) starts->pop_back();
  return starts->size();
}

// 把一块矩形清成白底(1bit, bit=1 为黑)
static void clearRect(uint8_t *fb, int x, int y, int w, int h) {
  for (int yy = y; yy < y + h; yy++) {
    if (yy < 0 || yy >= EPD_H) continue;
    for (int xx = x; xx < x + w; xx++) {
      if (xx < 0 || xx >= EPD_W) continue;
      fb[yy * EPD_STRIDE + (xx >> 3)] &= ~(1 << (7 - (xx & 7)));
    }
  }
}

void drawPage(const FontTables &ft, const String &text, uint32_t startChar, uint8_t *fb) {
  memset(fb, 0, EPD_STRIDE * EPD_H);
  int x = pageMarginX();
  int y = PAGE_TOP;
  const int lineH = pageLineH();
  const int rows = pageRows();
  int lines = 0;
  int prevX = 0, prevY = 0, prevW = 0;
  const uint8_t *prevGlyph = nullptr;
  bool havePrev = false;
  uint32_t i = startChar;
  uint32_t n = text.length();
  while (i < n && lines < rows) {
    uint32_t cp;
    int adv = utf8Next(text, i, &cp);
    if (cp == '\r') { i += adv; continue; }
    if (cp == '\n') {
      x = pageMarginX();
      y += lineH;
      lines++;
      i += adv;
      continue;
    }
    int w = 16;
    const uint8_t *g = fontGlyph(ft, cp, &w);
    if (!g) {
      i += adv;
      continue;  // 字库缺失时不画, 免得空指针
    }
    int cw = w;
    if (x + cw > EPD_W - pageMarginX()) {
      if (noLineStart(cp) && havePrev) {
        // 把上一个字连同标点一起移到下一行: 先擦掉刚才画的那个字, 再重画
        clearRect(fb, prevX, prevY, prevW, ft.px);
        x = pageMarginX();
        y += lineH;
        lines++;
        if (lines >= rows) break;
        drawGlyph(fb, x, y, prevGlyph, prevW, ft.px);
        x += prevW;
      } else {
        x = pageMarginX();
        y += lineH;
        lines++;
        if (lines >= rows) break;
      }
    }
    drawGlyph(fb, x, y, g, w, ft.px);
    prevX = x; prevY = y; prevW = cw; prevGlyph = g; havePrev = true;
    x += cw;
    i += adv;
  }
}

// 在 (x,y) 画一行 UTF-8 文本, 返回结束 x。字格由字库表决定。
int drawText(const FontTables &ft, uint8_t *fb, int x, int y, const char *s) {
  const uint8_t *p = (const uint8_t *)s;
  while (*p) {
    uint32_t cp; int adv = utf8Next(String((const char *)p), 0, &cp);
    if (adv <= 0) break;
    p += adv;
    if (cp == '\n') continue;
    int w = 0;
    const uint8_t *g = fontGlyph(ft, cp, &w);
    // ASCII 点阵生成时是"顶端对齐"的(实测: 汉字墨迹 397..411, 数字 397..408),
    // 同一行混排时数字会显得浮在上面。按 1/6 字高下移, 底部就和汉字对齐了。
    int drop = (cp < 0x80) ? (ft.px / 6) : 0;
    if (g && w > 0) { drawGlyph(fb, x, y + drop, g, w, ft.px); x += w; }
    else x += ft.asciiW > 0 ? ft.asciiW : 8;
  }
  return x;
}

int textWidth(const FontTables &ft, const char *s) {
  const uint8_t *p = (const uint8_t *)s;
  int x = 0;
  while (*p) {
    uint32_t cp; int adv = utf8Next(String((const char *)p), 0, &cp);
    if (adv <= 0) break;
    p += adv;
    int w = 0;
    const uint8_t *g = fontGlyph(ft, cp, &w);
    x += (g && w > 0) ? w : (ft.asciiW > 0 ? ft.asciiW : 8);
  }
  return x;
}
