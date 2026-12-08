// 字库来自 flash 的 fonts 分区(不占 RAM, 直接 mmap):
//   EKF3 = 头 + 表目录 + 每张表{hzk 点阵, idx 码位表, ascii}
// 一张表 = 一个字体 × 一个字号的完整点阵。
#pragma once
#include <Arduino.h>

#define FONT_MAX_TABLES 12

struct FontTables {
  const uint8_t *hzk;    // 每字 px×px, 行跨 (px+7)/8 字节, bit=1 黑
  uint32_t hzkLen;
  const uint8_t *idx;    // 每项 4B: u16 unicode + u16 glyphIndex, 按 unicode 升序
  uint32_t idxCount;
  const uint8_t *ascii;  // 0x20..0x7E, 每字 asciiW×px
  int px;                // 字身像素(每行高度)
  int asciiW;            // ASCII 字身宽度(px/2)
};

struct FontTableInfo {
  uint32_t off, hzkLen, idxCount, ascLen;
  uint8_t px, asciiW;
};

// 读分区里的表目录; 返回表数量(失败 0)
int fontList(FontTableInfo *out, int maxCount);
// 加载第 n 张表(mmapped)
bool fontLoad(FontTables *out, int n);
const uint8_t *fontGlyph(const FontTables &t, uint32_t cp, int *w);
