#include "font.h"
#include <esp_partition.h>
#include "esp_spi_flash.h"  // IDF4.4: spi_flash_mmap_handle_t / SPI_FLASH_MMAP_DATA

#define FONT_MAGIC 0x33464B45u  // "EKF3" 小端

static const esp_partition_t *g_part = nullptr;
// 同时最多保留 4 个映射: 正文一张 + 界面固定 16px 一张, 顶层状态栏再一张
#define FONT_MAX_MAPS 4
static spi_flash_mmap_handle_t g_maps[FONT_MAX_MAPS];
static int g_mapTable[FONT_MAX_MAPS];
static int g_mapCount = 0;

static const esp_partition_t *findPart() {
  if (g_part) return g_part;
  const esp_partition_t *p = esp_partition_find_first(
      (esp_partition_type_t)ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "fonts");
  if (!p) Serial.println("[font] 找不到 fonts 分区");
  g_part = p;
  return p;
}

int fontList(FontTableInfo *out, int maxCount) {
  const esp_partition_t *p = findPart();
  if (!p) return 0;
  const void *ptr = nullptr;
  spi_flash_mmap_handle_t h;
  if (esp_partition_mmap(p, 0, 64, SPI_FLASH_MMAP_DATA, &ptr, &h) != ESP_OK) return 0;
  const uint8_t *base = (const uint8_t *)ptr;
  uint32_t magic;
  memcpy(&magic, base, 4);
  if (magic != FONT_MAGIC) {
    Serial.printf("[font] 分区头错误: 0x%08x (期望 EKF3)\n", (unsigned)magic);
    spi_flash_munmap(h);
    return 0;
  }
  uint16_t n = base[4] | (base[5] << 8);
  if (n > maxCount) n = maxCount;
  for (int i = 0; i < n; i++) {
    const uint8_t *e = base + 8 + i * 20;
    FontTableInfo *t = &out[i];
    memcpy(&t->off, e + 0, 4);
    memcpy(&t->hzkLen, e + 4, 4);
    memcpy(&t->idxCount, e + 8, 4);
    memcpy(&t->ascLen, e + 12, 4);
    t->px = e[16];
    t->asciiW = e[17];
  }
  spi_flash_munmap(h);
  return n;
}

bool fontLoad(FontTables *out, int n) {
  const esp_partition_t *p = findPart();
  if (!p) return false;
  FontTableInfo info[FONT_MAX_TABLES];
  int cnt = fontList(info, FONT_MAX_TABLES);
  if (n < 0 || n >= cnt) { Serial.printf("[font] 表 %d 不存在(共 %d)\n", n, cnt); return false; }

  uint32_t size = info[n].hzkLen + info[n].idxCount * 4 + info[n].ascLen;
  uint32_t off = info[n].off & ~0x0FFF;                  // mmap 要 4KB 对齐
  uint32_t delta = info[n].off - off;
  for (int i = 0; i < g_mapCount; i++) {                 // 已经映射过就直接用
    if (g_mapTable[i] == n && delta == 0) return true;
  }
  if (g_mapCount >= FONT_MAX_MAPS) {                     // 满了就整体回收
    for (int i = 0; i < g_mapCount; i++) spi_flash_munmap(g_maps[i]);
    g_mapCount = 0;
  }
  const void *ptr = nullptr;
  spi_flash_mmap_handle_t h;
  if (esp_partition_mmap(p, off, size + delta, SPI_FLASH_MMAP_DATA, &ptr, &h) != ESP_OK) {
    Serial.println("[font] mmap 失败");
    return false;
  }
  g_maps[g_mapCount] = h;
  g_mapTable[g_mapCount] = n;
  g_mapCount++;
  // 映射句柄已存在 g_maps[] 里
  const uint8_t *base = (const uint8_t *)ptr + delta;
  out->hzk = base;
  out->hzkLen = info[n].hzkLen;
  out->idx = base + info[n].hzkLen;
  out->idxCount = info[n].idxCount;
  out->ascii = base + info[n].hzkLen + info[n].idxCount * 4;
  out->px = info[n].px;
  out->asciiW = info[n].asciiW;
  Serial.printf("[font] 表 %d: %dpx asciiW=%d %lu 字形\n", n, out->px, out->asciiW,
                (unsigned long)out->idxCount);
  return true;
}

const uint8_t *fontGlyph(const FontTables &t, uint32_t cp, int *w) {
  if (!t.hzk || !t.idx) return nullptr;
  int stride = (t.px + 7) / 8;
  if (cp >= 0x20 && cp <= 0x7E) {
    *w = t.asciiW;
    return t.ascii + (cp - 0x20) * ((t.asciiW + 7) / 8) * t.px;
  }
  uint32_t lo = 0, hi = t.idxCount;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    const uint8_t *e = t.idx + mid * 4;
    uint16_t c = e[0] | (e[1] << 8);
    if (c == cp) {
      uint16_t n = e[2] | (e[3] << 8);
      *w = t.px;
      return t.hzk + n * stride * t.px;
    }
    if (c < cp) lo = mid + 1;
    else hi = mid;
  }
  return nullptr;
}
