#include "sleep_screen.h"
#include "render.h"
#include "ui_bar.h"
#include "epd_ist7163.h"

// ---- 版式常量(唯一来源) ----
static const int M          = 8;                    // 左右边距
static const int RULE_Y     = UI_BAR_RULE_Y;        // 顶部分隔线, 与常规页同一高度
static const int TITLE_Y    = RULE_Y + 30;          // 书名首行
static const int TITLE_LH   = 24;                   // 行距(16px 字身 + 8px 呼吸)
static const int TITLE_MAX  = 3;                    // 书名最多 3 行
static const int TITLE_W    = EPD_W - 2 * M;        // 折行宽度 224
static const int PROG_Y     = 232;                  // 进度: 固定锚点, 版面重心
static const int FOOT_LINE_Y = 356;                 // 底部分隔线
static const int BAT_Y      = 366;                  // 电池图标
static const int HINT_Y     = UI_FOOTER_TOP;        // 底部提示文字(与底栏同一基线)

// ---- 基础绘制 ----
static void hline(uint8_t *fb, int x0, int x1, int y) {
  if (y < 0 || y >= EPD_H) return;
  uint8_t *row = fb + y * EPD_STRIDE;
  for (int x = x0; x < x1; x++) {
    if (x < 0 || x >= EPD_W) continue;
    row[x >> 3] |= 0x80 >> (x & 7);
  }
}

static int utf8Bytes(uint8_t c) {
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

// 居中画一行; 传 nullptr/空串什么都不做
static void centerText(const FontTables &ft, uint8_t *fb, int y, const char *s) {
  if (!s || !*s) return;
  int w = textWidth(ft, s);
  int x = (EPD_W - w) / 2;
  if (x < M) x = M;
  drawText(ft, fb, x, y, s);
}

// 按像素宽度折行, 最多 maxLines 行; 放不下时末行 UTF-8 安全地截断并补 "..."
// 返回实际行数; 行首空白被吃掉, 避免居中后看起来偏右
static int wrapTitle(const FontTables &ft, const char *s,
                     char lines[TITLE_MAX][128], int maxW) {
  int n = 0;
  const char *p = s;
  while (*p && n < TITLE_MAX) {
    while (*p == ' ' || *p == '\r' || *p == '\n') p++;
    if (!*p) break;

    size_t o = 0;
    int w = 0;
    lines[n][0] = 0;
    while (*p) {
      int nb = utf8Bytes((uint8_t)*p);
      char one[5];
      if (nb > 4) nb = 1;
      memcpy(one, p, nb);
      one[nb] = 0;
      int cw = textWidth(ft, one);
      if (w + cw > maxW) break;                       // 下一行再放
      if (o + nb + 4 > sizeof(lines[0])) break;       // 缓冲满
      memcpy(lines[n] + o, p, nb);
      o += nb;
      lines[n][o] = 0;
      w += cw;
      p += nb;
    }
    if (o == 0) {                                     // 一个字符都放不下: 硬收一个, 免得死循环
      int nb = utf8Bytes((uint8_t)*p);
      if (nb > 4) nb = 1;
      if (nb < (int)sizeof(lines[0])) {
        memcpy(lines[n], p, nb);
        lines[n][nb] = 0;
      }
      p += nb;
    }

    if (n == TITLE_MAX - 1 && *p) {                   // 末行还有剩 -> 截断补省略号
      int ew = textWidth(ft, "...");
      while (o > 0 && w + ew > maxW) {
        do { o--; } while (o > 0 && ((uint8_t)lines[n][o] & 0xC0) == 0x80);
        lines[n][o] = 0;
        w = textWidth(ft, lines[n]);
      }
      if (w + ew <= maxW) strncat(lines[n], "...", sizeof(lines[0]) - o - 1);
    }
    n++;
  }
  return n;
}

void sleepScreenDraw(const FontTables &ft, uint8_t *fb, const char *bookTitle,
                     const char *chapterLine, const char *progress, int batteryPct) {

  memset(fb, 0, EPD_STRIDE * EPD_H);                  // 幂等: 调用方不清理也不会叠影

  // 顶部: 一条收边的细线, 与正文页状态栏分隔线同高
  hline(fb, M, EPD_W - M, RULE_Y);

  // 书名: 居中, 最多 3 行
  int lines = 0;
  if (bookTitle && *bookTitle) {
    char buf[TITLE_MAX][128];
    lines = wrapTitle(ft, bookTitle, buf, TITLE_W);
    for (int i = 0; i < lines; i++) centerText(ft, fb, TITLE_Y + i * TITLE_LH, buf[i]);
  }

  // 章节: 书名块下方留白 22px, 形成层级
  int titleBot = TITLE_Y + (lines > 0 ? lines : 1) * TITLE_LH;
  centerText(ft, fb, titleBot + 14, chapterLine);

  // 进度: 固定锚点, 上下都是大留白
  centerText(ft, fb, PROG_Y, progress);

  // 底部: 细线 + 电池 + "轻触唤醒"
  hline(fb, M, EPD_W - M, FOOT_LINE_Y);
  uiBatteryDraw(fb, batteryPct, EPD_W / 2 + 10, BAT_Y);   // 20px 电池壳居中
  centerText(ft, fb, HINT_Y, "轻触唤醒");

  Serial.printf("[sleep] 绘制海报: 标题行数=%d 进度=%s\n", lines, progress ? progress : "");
}
