#pragma once
#include <Arduino.h>

// 章节离线缓存: 存在 flash 的 "cache" 分区。
// 分区切两块轮转: 只往当前块顺序追加, 快满时把"该留的记录"抄到另一块, 永不需要碎片整理。
bool cacheInit();                 // 分区缺失/头损坏 -> false
void cacheClear();                // 擦掉整个分区, 索引清空
bool cachePut(uint32_t bookHash, uint16_t chIdx, const char *data, uint32_t len);
const char *cacheGet(uint32_t bookHash, uint16_t chIdx);  // 命中返回内部缓冲(下次调用失效), 否则 nullptr
// 阅读位置变化时调用: 更新窗口(单本最多 100 章, 且只在当前章前后保留)与 LRU
void cacheTouch(uint32_t bookHash, int chIdx);
int cacheCount(uint32_t bookHash);                        // 该书已缓存多少章
uint32_t cacheBookHash(const String &bookUrl);            // 书 URL -> 32 位哈希
void cacheStats(int *records, int *bytes);                // 调试用
// 增量搬家: 由 loop 每轮调一次, 每次只做几十毫秒的活; 返回 true 表示还没搬完
bool cacheCompactTick();
bool cacheWantsCompact();                                 // 是否正在后台搬家(调试用)
