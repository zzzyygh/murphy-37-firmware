#pragma once
#include <Arduino.h>
#include "font.h"

// 休眠海报: 不做图片解码, 用排版做一张"锁屏页"。
// 版式: 顶部分隔线 -> 大标题(书名, 可换行最多 3 行) -> 巨大页码/进度 -> 底部提示"轻触唤醒"
void sleepScreenDraw(const FontTables &ft, uint8_t *fb, const char *bookTitle,
                     const char *chapterLine, const char *progress, int batteryPct);
