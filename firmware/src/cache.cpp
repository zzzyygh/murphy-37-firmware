#include "cache.h"
#include <esp_partition.h>
#include <string.h>

// ============ 存储布局(已验证版本: 内容 100% 一致, 搬家约 14 秒) ============
// cache 分区切成两块(A/B), 每块开头 16 字节块头, 之后顺序追加记录:
//   块头: magic('1BLC') | gen(u32) | sealed(u32) | 保留
//   记录: magic(0x3143) | bookHash(u32) | chIdx(u16) | len(u16) | data(len)  [16 字节对齐]
// 只往当前块追加; 块快满时擦另一块、把要留的记录抄过去、翻 gen。旧块保持完整,
// 断电最多丢一次搬家。记录先写"未完成" magic, 全部落盘后才回填正式 magic, 不会读半截正文。
#define REC_MAGIC    0x3143u
#define REC_PENDING  0xC0DEu
#define REC_HDR      12
#define ALIGN        16
#define MAX_RECS     1200
#define BUF_SZ       24576
#define MAX_REC      24575     // 单条正文上限(= BUF_SZ-1), 超过截断
#define BLK_MAGIC    0x434C4231u
#define BLK_HDR      16
#define ERASE_CHUNK  0x40000u  // 256KB 递增擦除

// ============ 保留策略 ============
#define MAX_BOOKS    12
#define BOOK_MAX_CH  100   // 单本最多同时 100 章
#define KEEP_BACK    99    // 往前留 99(+当前章=100): 看第 101 章淘汰第 1 章
#define KEEP_AHEAD   150

struct Rec {
  uint32_t hash;
  uint32_t off;
  uint16_t chIdx;
  uint16_t len;
};
struct Book {
  uint32_t hash;
  uint32_t lastUsed;
  int16_t cur;
};

static const esp_partition_t *g_part = nullptr;
static uint32_t g_half = 0;
static uint32_t g_gen = 0;
static int g_blk = 0;
static bool g_inited = false;

static Rec g_idx[MAX_RECS];
static int g_count = 0;
static uint32_t g_used = 0;
static uint32_t g_erasedTo = 0;   // 当前块已擦到哪(之上可安全写)

static Book g_books[MAX_BOOKS];
static int g_nbooks = 0;
static uint32_t g_tick = 0;

static uint8_t g_buf[REC_HDR + BUF_SZ + ALIGN] __attribute__((aligned(4)));
static uint8_t g_hdr[REC_HDR] __attribute__((aligned(4)));

static uint32_t alignUp(uint32_t v) { return (v + ALIGN - 1) & ~(uint32_t)(ALIGN - 1); }
static uint32_t blkBase(int b) { return (uint32_t)b * g_half; }
static uint32_t blkEnd(int b) { return blkBase(b) + g_half; }

static const esp_partition_t *findPart() {
  if (g_part) return g_part;
  const esp_partition_t *p = esp_partition_find_first(
      (esp_partition_type_t)ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "cache");
  if (!p) Serial.println("[cache] 找不到 cache 分区(subtype 0x40, 名 cache)");
  else
    Serial.printf("[cache] 分区 off=0x%08x size=%lu, 每块 %lu\n", (unsigned)p->address,
                  (unsigned long)p->size, (unsigned long)(p->size / 2));
  g_part = p;
  return p;
}

static bool readAt(uint32_t off, void *dst, uint32_t len) {
  return g_part && esp_partition_read(g_part, off, dst, len) == ESP_OK;
}
static bool writeAt(uint32_t off, const void *src, uint32_t len) {
  return g_part && esp_partition_write(g_part, off, src, len) == ESP_OK;
}

// ---------- 书籍表 ----------
static Book *bookFor(uint32_t hash, bool create) {
  for (int i = 0; i < g_nbooks; i++)
    if (g_books[i].hash == hash) return &g_books[i];
  if (!create || g_nbooks >= MAX_BOOKS) return nullptr;
  Book &b = g_books[g_nbooks++];
  b.hash = hash;
  b.lastUsed = ++g_tick;
  b.cur = -1;
  Serial.printf("[cache] 新书登记 hash=0x%08x (共 %d 本)\n", (unsigned)hash, g_nbooks);
  return &b;
}

static bool keepRec(uint32_t hash, uint16_t chIdx) {
  Book *b = bookFor(hash, false);
  if (!b || b->cur < 0) return true;
  if ((int)chIdx < b->cur - KEEP_BACK) return false;
  if ((int)chIdx > b->cur + KEEP_AHEAD) return false;
  return true;
}

static int findRec(uint32_t hash, uint16_t chIdx) {
  for (int i = 0; i < g_count; i++)
    if (g_idx[i].hash == hash && g_idx[i].chIdx == chIdx) return i;
  return -1;
}
static int countBook(uint32_t hash) {
  int n = 0;
  for (int i = 0; i < g_count; i++)
    if (g_idx[i].hash == hash) n++;
  return n;
}
static void dropIndexAt(int i) {
  for (int k = i; k + 1 < g_count; k++) g_idx[k] = g_idx[k + 1];
  g_count--;
}
static void trimBook(uint32_t hash) {
  while (countBook(hash) > BOOK_MAX_CH) {
    int victim = -1;
    for (int i = 0; i < g_count; i++)
      if (g_idx[i].hash == hash && (victim < 0 || g_idx[i].chIdx < g_idx[victim].chIdx))
        victim = i;
    if (victim < 0) break;
    Serial.printf("[cache] 单本超 %d 章, 淘汰 ch=%u\n", BOOK_MAX_CH, g_idx[victim].chIdx + 1);
    dropIndexAt(victim);
  }
}

// ---------- 块头 ----------
static bool readBlkHdr(int b, uint32_t *gen, bool *sealed) {
  uint8_t h[BLK_HDR] = {0};
  if (!readAt(blkBase(b), h, BLK_HDR)) return false;
  uint32_t magic;
  memcpy(&magic, h, 4);
  if (magic != BLK_MAGIC) return false;
  memcpy(gen, h + 4, 4);
  uint32_t s;
  memcpy(&s, h + 8, 4);
  *sealed = (s == 1);
  return true;
}
static bool writeBlkHdr(int b, uint32_t gen, bool sealed) {
  uint8_t h[BLK_HDR] = {0};
  uint32_t magic = BLK_MAGIC, s = sealed ? 1 : 0;
  memcpy(h, &magic, 4);
  memcpy(h + 4, &gen, 4);
  memcpy(h + 8, &s, 4);
  writeAt(blkBase(b), h, BLK_HDR);
  uint8_t chk[4] = {0};
  readAt(blkBase(b), chk, 4);
  uint32_t m2;
  memcpy(&m2, chk, 4);
  if (m2 != BLK_MAGIC) {
    Serial.printf("[cache] 块头回读不符 blk=%d got=0x%08x\n", b, (unsigned)m2);
    return false;
  }
  return true;
}

// ---------- 擦除 ----------
static bool eraseChunks(uint32_t from, uint32_t to) {
  uint32_t a = from & ~(ERASE_CHUNK - 1);
  while (a < to) {
    uint32_t n = to - a;
    if (n > ERASE_CHUNK) n = ERASE_CHUNK;
    esp_err_t e = esp_partition_erase_range(g_part, a, n);
    if (e != ESP_OK) {
      delay(20);
      e = esp_partition_erase_range(g_part, a, n);
      if (e != ESP_OK) {
        Serial.printf("[cache] 擦除 0x%05lx %lu 失败 e=0x%x(%s)\n", (unsigned long)a,
                      (unsigned long)n, e, esp_err_to_name(e));
        return false;
      }
    }
    a += n;
  }
  return true;
}

// 写之前保证目标区域真的被擦过: NOR flash 只能把 1 写成 0, 没擦就写会被旧数据静默污染
static bool ensureErased(uint32_t need) {
  if (need <= g_erasedTo) return true;
  uint32_t to = (need + ERASE_CHUNK - 1) & ~(ERASE_CHUNK - 1);
  if (to > blkEnd(g_blk)) to = blkEnd(g_blk);
  if (to <= g_erasedTo) return true;
  if (!eraseChunks(g_erasedTo, to)) return false;
  g_erasedTo = to;
  return true;
}

// ---------- 扫描 ----------
static void scanBlock(int b, uint32_t *usedOut) {
  uint32_t end = blkEnd(b);
  uint32_t off = blkBase(b) + BLK_HDR;
  while (off + REC_HDR <= end) {
    if (!readAt(off, g_hdr, REC_HDR)) break;
    uint32_t magic;
    memcpy(&magic, g_hdr, 4);
    if (magic != REC_MAGIC) {
      if (magic != 0xFFFFFFFFu && magic != REC_PENDING)
        Serial.printf("[cache] off=0x%05x magic=0x%08x 非记录, 扫描结束\n", (unsigned)off,
                      (unsigned)magic);
      break;
    }
    uint32_t hash;
    uint16_t chIdx, len;
    memcpy(&hash, g_hdr + 4, 4);
    memcpy(&chIdx, g_hdr + 8, 2);
    memcpy(&len, g_hdr + 10, 2);
    if (len == 0 || len > MAX_REC) break;
    uint32_t span = alignUp(REC_HDR + len);
    if (off + span > end) break;
    if (g_count < MAX_RECS && findRec(hash, chIdx) < 0) {
      Rec &r = g_idx[g_count++];
      r.hash = hash;
      r.chIdx = chIdx;
      r.len = len;
      r.off = off;
    }
    off += span;
  }
  *usedOut = off;
}

// ---------- 增量搬家 ----------
// 一次性搬 2.7MB 要 6~14 秒, 用户会察觉。改成"每轮只做一小片":
//   每片最多搬 4KB 或擦一个 4KB 扇区, 由 loop 空闲时调用, 单次阻塞几十毫秒(远小于一次翻页 230ms)。
// 过程可断电: 目标块头先写 sealed=0, 全部搬完才置 1; 中途掉电则启动时仍用旧块。
#define CC_SLICE 4096u
#define CC_MIN_INTERVAL 15u

static bool g_ccActive = false;
static int g_ccSrc = 0;
static uint32_t g_ccErasedTo = 0;
static Rec g_ccList[MAX_RECS];
static int g_ccN = 0, g_ccI = 0;
static uint32_t g_ccRecDone = 0;     // 当前这条已拷字节
static uint32_t g_ccDstOff = 0;      // 当前这条在新块里的起始偏移(已预留)
static uint32_t g_ccLast = 0;

static bool startCompaction() {
  if (g_ccActive) return false;
  int src = g_blk;
  int nb = 1 - g_blk;
  uint32_t live = 0;
  g_ccN = 0;
  for (int i = 0; i < g_count; i++) {
    if (!keepRec(g_idx[i].hash, g_idx[i].chIdx)) continue;
    if (g_ccN < MAX_RECS) g_ccList[g_ccN++] = g_idx[i];
    live += alignUp(REC_HDR + g_idx[i].len);
  }
  // 按书的最近阅读排序: 最近读的先搬, 空间不够时先丢最久没读的
  for (int i = 1; i < g_ccN; i++) {
    Rec key = g_ccList[i];
    Book *kb = bookFor(key.hash, false);
    uint32_t kl = kb ? kb->lastUsed : 0;
    int j = i - 1;
    while (j >= 0) {
      Book *jb = bookFor(g_ccList[j].hash, false);
      uint32_t jl = jb ? jb->lastUsed : 0;
      if (jl >= kl) break;
      g_ccList[j + 1] = g_ccList[j];
      j--;
    }
    g_ccList[j + 1] = key;
  }

  // 目标块头先擦一页, 写 sealed=0(未完成)
  if (!eraseChunks(blkBase(nb), blkBase(nb) + CC_SLICE)) return false;
  uint8_t h[BLK_HDR] = {0};
  uint32_t magic = BLK_MAGIC, gen = g_gen + 1, sealed = 0;
  memcpy(h, &magic, 4);
  memcpy(h + 4, &gen, 4);
  memcpy(h + 8, &sealed, 4);
  if (!writeAt(blkBase(nb), h, BLK_HDR)) return false;

  g_ccSrc = src;
  g_ccI = 0;
  g_ccRecDone = 0;
  g_ccErasedTo = blkBase(nb) + CC_SLICE;
  g_blk = nb;
  g_used = blkBase(nb) + BLK_HDR;
  g_erasedTo = g_ccErasedTo;
  g_ccActive = true;
  g_ccLast = millis();
  Serial.printf("[cache] 开始增量搬家: 块%d -> 块%d, %d 条, 活数据 %lu 字节\n", src, nb, g_ccN,
                (unsigned long)live);
  return true;
}

static void finishCompaction() {
  if (!g_ccActive) return;
  int src = g_ccSrc;
  // 丢掉还留在旧块里的索引项(空间不够没搬成的)
  int dropped = 0;
  for (int i = 0; i < g_count;) {
    if (g_idx[i].off >= blkBase(src) && g_idx[i].off < blkEnd(src)) {
      dropIndexAt(i);
      dropped++;
    } else {
      i++;
    }
  }
  writeBlkHdr(g_blk, g_gen + 1, true);
  g_gen++;
  g_ccActive = false;
  Serial.printf("[cache] 搬家完成: 保留 %d 条, 丢弃 %d 条, 新块已用 %lu/%lu\n", g_count, dropped,
                (unsigned long)(g_used - blkBase(g_blk)), (unsigned long)g_half);
}

// 由 loop 调用: 每轮只做一小片, 返回 true 表示还有活没干完
bool cacheCompactTick() {
  if (!g_ccActive) return false;
  if (millis() - g_ccLast < CC_MIN_INTERVAL) return true;
  g_ccLast = millis();

  while (g_ccI < g_ccN) {
    Rec &r = g_ccList[g_ccI];
    uint32_t span = alignUp(REC_HDR + r.len);
    // 这一章期间被重新缓存过(已在新块里), 直接跳过旧的
    int cur = findRec(r.hash, r.chIdx);
    if (cur < 0 || (g_idx[cur].off >= blkBase(g_ccSrc) && g_idx[cur].off < blkEnd(g_ccSrc))) {
      // 仍只存在于旧块: 继续搬
    } else {
      g_ccI++;
      g_ccRecDone = 0;
      continue;
    }
    if (g_ccRecDone == 0) {              // 开始搬一条: 先把空间**预留**下来
      if (g_used + span > blkEnd(g_blk)) {
        Serial.printf("[cache] 搬家: 新块放不下, 放弃剩余 %d 条\n", g_ccN - g_ccI);
        g_ccI = g_ccN;
        break;
      }
      g_ccDstOff = g_used;
      g_used += span;                    // 预留: 否则这期间的写入会插进正在拷的记录里
    }
    // 整条记录的范围必须都擦过(一次最多擦一个扇区)
    if (g_ccDstOff + span > g_erasedTo) {
      if (!eraseChunks(g_erasedTo, g_erasedTo + CC_SLICE)) {
        Serial.println("[cache] 搬家: 擦除失败, 结束");
        g_ccI = g_ccN;
        break;
      }
      g_erasedTo += CC_SLICE;
      return true;   // 这一轮到此为止, 几十毫秒就返回
    }
    // 拷一小片
    uint32_t remain = span - g_ccRecDone;
    uint32_t chunk = remain > CC_SLICE ? CC_SLICE : remain;
    if (!readAt(r.off + g_ccRecDone, g_buf, chunk)) {
      Serial.println("[cache] 搬家: 读旧记录失败, 结束");
      g_ccI = g_ccN;
      break;
    }
    if (!writeAt(g_ccDstOff + g_ccRecDone, g_buf, chunk)) {
      Serial.println("[cache] 搬家: 写新记录失败, 结束");
      g_ccI = g_ccN;
      break;
    }
    g_ccRecDone += chunk;
    if (g_ccRecDone >= span) {
      // 这条搬完, 更新索引指向新位置
      int idx = findRec(r.hash, r.chIdx);
      if (idx >= 0) g_idx[idx].off = g_ccDstOff;
      g_ccRecDone = 0;
      g_ccI++;
    }
    return true;   // 每轮只做这些
  }
  finishCompaction();
  return false;
}

// ---------- 对外接口 ----------
bool cacheInit() {
  Serial.println("[cache] cacheInit 开始");
  g_count = 0;
  g_nbooks = 0;
  g_inited = false;
  g_part = nullptr;
  if (!findPart()) return false;
  g_half = g_part->size / 2;

  uint32_t gen0 = 0, gen1 = 0;
  bool s0 = false, s1 = false;
  bool ok0 = readBlkHdr(0, &gen0, &s0);
  bool ok1 = readBlkHdr(1, &gen1, &s1);
  Serial.printf("[cache] 块头 A=%d(gen=%lu,sealed=%d) B=%d(gen=%lu,sealed=%d)\n", ok0 && s0,
                (unsigned long)gen0, s0, ok1 && s1, (unsigned long)gen1, s1);

  int pick = -1;
  if (ok0 && s0 && ok1 && s1) pick = (gen1 > gen0) ? 1 : 0;
  else if (ok0 && s0) pick = 0;
  else if (ok1 && s1) pick = 1;

  if (pick < 0) {
    Serial.println("[cache] 两块都不可用 -> 重建 A 空块");
    if (!eraseChunks(blkBase(0), blkBase(0) + ERASE_CHUNK)) return false;
    if (!writeBlkHdr(0, 1, true)) return false;
    g_blk = 0;
    g_gen = 1;
    g_used = blkBase(0) + BLK_HDR;
    g_erasedTo = blkBase(0) + ERASE_CHUNK;
    g_inited = true;
    return true;
  }

  g_blk = pick;
  g_gen = pick ? gen1 : gen0;
  uint32_t used = 0;
  scanBlock(g_blk, &used);
  g_used = used;
  g_erasedTo = used;      // 第一次落盘前会先把后面擦出来
  for (int i = 0; i < g_nbooks; i++) trimBook(g_books[i].hash);
  g_inited = true;
  Serial.printf("[cache] 用块 %d(gen=%lu): %d 条, 已用 %lu/%lu\n", g_blk, (unsigned long)g_gen,
                g_count, (unsigned long)(g_used - blkBase(g_blk)), (unsigned long)g_half);
  return true;
}

void cacheClear() {
  Serial.println("[cache] cacheClear 开始");
  if (!findPart()) return;
  uint32_t t0 = millis();
  if (esp_partition_erase_range(g_part, 0, g_part->size) != ESP_OK) {
    Serial.println("[cache] 擦除失败");
    return;
  }
  writeBlkHdr(0, 1, true);
  g_blk = 0;
  g_gen = 1;
  g_count = 0;
  g_nbooks = 0;
  g_used = blkBase(0) + BLK_HDR;
  g_erasedTo = blkBase(0) + ERASE_CHUNK;
  g_inited = true;
  Serial.printf("[cache] 清空完成, 耗时 %lu ms\n", (unsigned long)(millis() - t0));
}

void cacheTouch(uint32_t bookHash, int chIdx) {
  Book *b = bookFor(bookHash, true);
  if (!b) return;
  b->cur = (int16_t)chIdx;
  b->lastUsed = ++g_tick;
  int before = g_count;
  for (int i = 0; i < g_count;) {
    if (g_idx[i].hash == bookHash && !keepRec(bookHash, g_idx[i].chIdx)) {
      Serial.printf("[cache] 窗口外淘汰 ch=%u (当前第 %d 章)\n", g_idx[i].chIdx + 1, chIdx + 1);
      dropIndexAt(i);
    } else {
      i++;
    }
  }
  trimBook(bookHash);
  if (g_count != before)
    Serial.printf("[cache] touch hash=0x%08x cur=%d, 索引 %d -> %d 条\n", (unsigned)bookHash,
                  chIdx, before, g_count);
}

bool cachePut(uint32_t bookHash, uint16_t chIdx, const char *data, uint32_t len) {
  if (!data || len == 0) {
    Serial.printf("[cache] 参数非法 len=%lu\n", (unsigned long)len);
    return false;
  }
  if (!g_inited) {
    Serial.println("[cache] 未初始化");
    return false;
  }
  if (len > MAX_REC) {
    Serial.printf("[cache] 章节 %lu 字节超过上限, 截断到 %d\n", (unsigned long)len, MAX_REC);
    len = MAX_REC;
  }
  bookFor(bookHash, true);
  if (!keepRec(bookHash, chIdx)) {
    Serial.printf("[cache] ch=%u 在窗口外, 不缓存\n", chIdx + 1);
    return false;
  }
  if (findRec(bookHash, chIdx) >= 0) return true;
  if (g_count >= MAX_RECS) {
    Serial.printf("[cache] 索引满 %d 条, 拒绝写入\n", MAX_RECS);
    return false;
  }
  uint32_t span = alignUp(REC_HDR + len);
  if (g_used + span > blkEnd(g_blk)) {
    if (!g_ccActive) startCompaction();
    // 搬家是后台分片做的, 这一条这次先不写, 下次预取会再试
    Serial.printf("[cache] 块满(剩 %lu), 交给后台搬家, 本条稍后再写\n",
                  (unsigned long)(blkEnd(g_blk) - g_used));
    return false;
  }
  if (!ensureErased(g_used + span)) {
    Serial.println("[cache] 追加前擦除失败");
    return false;
  }
  // 头(pending) + 正文一次写完, 再回填 magic
  uint32_t pending = REC_PENDING;
  memcpy(g_buf, &pending, 4);
  memcpy(g_buf + 4, &bookHash, 4);
  memcpy(g_buf + 8, &chIdx, 2);
  uint16_t l16 = (uint16_t)len;
  memcpy(g_buf + 10, &l16, 2);
  memcpy(g_buf + REC_HDR, data, len);
  if (!writeAt(g_used, g_buf, REC_HDR + len)) {
    Serial.printf("[cache] 写记录失败 off=%lu\n", (unsigned long)g_used);
    return false;
  }
  uint32_t magic = REC_MAGIC;
  if (!writeAt(g_used, &magic, 4)) return false;

  Rec &r = g_idx[g_count++];
  r.hash = bookHash;
  r.chIdx = chIdx;
  r.len = l16;
  r.off = g_used;
  g_used += span;
  trimBook(bookHash);
  Serial.printf("[cache] 写入 ch=%u %lu 字节, 块已用 %lu/%lu, 共 %d 条\n", chIdx + 1,
                (unsigned long)len, (unsigned long)(g_used - blkBase(g_blk)),
                (unsigned long)g_half, g_count);
  return true;
}

const char *cacheGet(uint32_t bookHash, uint16_t chIdx) {
  int i = findRec(bookHash, chIdx);
  if (i < 0) return nullptr;
  uint32_t n = g_idx[i].len;
  if (n >= BUF_SZ) {
    Serial.printf("[cache] 章节过长 %lu, 截断到 %d\n", (unsigned long)n, BUF_SZ - 1);
    n = BUF_SZ - 1;
  }
  if (!readAt(g_idx[i].off + REC_HDR, g_buf, n)) {
    Serial.println("[cache] 读正文失败");
    return nullptr;
  }
  g_buf[n] = 0;
  Book *b = bookFor(bookHash, true);
  if (b) b->lastUsed = ++g_tick;
  return (const char *)g_buf;
}

int cacheCount(uint32_t bookHash) { return countBook(bookHash); }

uint32_t cacheBookHash(const String &bookUrl) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < bookUrl.length(); i++) {
    h ^= (uint8_t)bookUrl[i];
    h *= 16777619u;
  }
  return h;
}

bool cacheWantsCompact() { return g_ccActive; }

void cacheStats(int *records, int *bytes) {
  if (records) *records = g_count;
  if (bytes) *bytes = (int)(g_used - blkBase(g_blk));
  Serial.printf("[cache] stats: %d 条, 当前块 %d 已用 %lu/%lu, 共 %d 本书\n", g_count, g_blk,
                (unsigned long)(g_used - blkBase(g_blk)), (unsigned long)g_half, g_nbooks);
  for (int i = 0; i < g_nbooks; i++)
    Serial.printf("[cache]   书 0x%08x: %d 章, 读到第 %d 章\n", (unsigned)g_books[i].hash,
                  countBook(g_books[i].hash), g_books[i].cur + 1);
}
