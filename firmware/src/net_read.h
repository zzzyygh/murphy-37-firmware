#pragma once
#include <stdint.h>
#include <stddef.h>

// HTTP 响应体读取 —— 固件与主机仿真共用同一份源码。
//
// 为什么抽出来: 这段循环在真机上是 core 0 的取数任务里跑的, 出问题只有两种表现:
//   1. 不让出 CPU -> idle 饿死 -> Task WDT 5 秒 abort(界面假死, 只能拔电)
//   2. 超时边界算错 -> 服务器装死时读不完/读太久
// 这两种都没法靠串口反复试(每次连上就复位), 但可以在主机上用假时钟精确跑出来。
// 参数全部模板化: 固件里传 Arduino String / millis / delay, 仿真里传自己的。

// expected: 响应体长度(HTTP Content-Length), -1 = 未知。
// 给定时读到这么多就立刻返回 —— 否则服务器 keep-alive 不断开, 我们只能等到 stallMs
// 判定"没数据了", 明明早就读完了却白等好几秒(实测慢服务器上白等 8 秒)。
// 结果写进调用方给的 out(不清容量): 每章都新分配一块 8KB 再把旧的释放,
// 几十章之后堆就被切成碎片 —— 实测 max 连续块掉到 8180, ArduinoJson 直接 NoMemory。
template <class StrT, class StreamT, class NowFn, class YieldFn>
void readAllBodyCore(StrT &out, StreamT *st, int cap, NowFn now, YieldFn yieldFn, int stallMs,
                     int hardMs, long expected = -1) {
  out = "";                    // 只清长度, 容量留给下一章复用
  out.reserve(cap < 8192 ? cap : 8192);
  uint8_t buf[512];
  uint32_t t0 = now();
  uint32_t hardEnd = now() + hardMs;      // 绝对上限: 服务器再慢也不超过 hardMs
  while ((int32_t)(now() - t0) < stallMs && (int32_t)(hardEnd - now()) > 0) {
    // 不能用 readBytes(): 它要等满 512 字节或 1s 超时才返回,
    // 数据到达节奏一变就退化成"每块等 1 秒"(实测 65KB 要 16 秒)。
    // available()+read() 只取当前已到的数据, 立即返回。
    int avail = st->available();
    size_t n = 0;
    if (avail > 0) n = st->read(buf, avail > (int)sizeof(buf) ? sizeof(buf) : (size_t)avail);
    if (n) {
      int room = cap - (int)out.length();
      if (room > 0) out.concat((const char *)buf, n <= (size_t)room ? n : room);
      t0 = now();
      if ((int)out.length() >= cap) break;
      if (expected >= 0 && (long)out.length() >= expected) break;
    } else if (!st->connected()) break;
    // 必须让出 CPU: 这个循环在 core 0 的取数任务里空转等数据。不让出的话 idle 任务
    // 永远得不到调度, Task WDT 5 秒就 abort —— 实测 Backtrace 落在 task_wdt_isr。
    yieldFn();
  }
}
