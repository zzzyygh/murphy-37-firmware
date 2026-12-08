#pragma once
#include <Arduino.h>

// 自动休眠的空闲计时器(只管时间, 不管动作)
void powerInit(uint32_t timeoutMs);   // timeoutMs: 空闲多久算该睡; 0 = 关闭
void powerSetTimeoutMs(uint32_t timeoutMs);
uint32_t powerTimeoutMs();
void powerActivity();                 // 任何触摸/按键/翻页都调用, 重置计时
uint32_t powerIdleMs();               // 距上次 activity 多少毫秒
bool powerShouldSleep();              // timeout>0 且 idle>=timeout
void powerMarkAsleep();               // 标记已休眠, 避免重复触发
bool powerIsAsleep();
void powerWake();                     // 唤醒: 清标记 + 重置计时
