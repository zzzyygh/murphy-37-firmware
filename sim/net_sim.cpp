// 主机仿真: 用同一份 net_read.h 跑各种"服务器不正常"的场景。
//
// 能测出来的四件事(都是真机上没法反复试的):
//   1. 服务器装死时, 读取会不会在硬上限内结束(否则取数任务永远不返回 -> 界面死)
//   2. 半截响应/主动断开时, 是否正常收尾而不是卡住
//   3. 循环里到底让出了几次 CPU —— 为 0 就是 Task WDT 5 秒 abort 的充要条件
//   4. 知道 Content-Length 时是否立刻返回, 而不是白等到 stall 超时
//
// 时钟是假的: now() 每次被调用前进 1ms, 所以即使循环不让出也一定能终止(不会挂死测试),
// 而"有没有让出"由 yield 计数单独断言。
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>

#ifdef NET_READ_HEADER
#include NET_READ_HEADER
#else
#include "net_read.h"
#endif

// Arduino String 的最小替身: 只实现 readAllBodyCore 用到的那几个方法
struct MiniString {
  std::string s;
  MiniString &operator=(const char *) { s.clear(); return *this; }
  void reserve(unsigned n) { s.reserve(n); }
  unsigned length() const { return (unsigned)s.size(); }
  void concat(const char *p, unsigned n) { s.append(p, n); }
  const char *c_str() const { return s.c_str(); }
};

struct FakeStream {
  std::vector<char> data;
  size_t pos = 0;
  bool alive = true;          // 连接是否还活着
  bool closeAtEnd = false;    // 数据给完后服务器主动断开(HTTP/1.0 风格)
  size_t chunk = 512;         // 每次最多给多少
  int delayMs = 0;            // 两块数据之间的间隔(虚拟 ms)
  uint64_t nextAt = 0;
  uint64_t *clock = nullptr;

  int available() {
    if (!connected()) return 0;
    if (*clock < nextAt) return 0;
    return (int)(data.size() - pos);
  }
  size_t read(uint8_t *buf, size_t n) {
    if (!connected() || *clock < nextAt) return 0;
    size_t k = std::min<size_t>(n, data.size() - pos);
    if (k > chunk) k = chunk;
    if (k) {
      memcpy(buf, data.data() + pos, k);
      pos += k;
      nextAt = *clock + delayMs;
    }
    return k;
  }
  bool connected() {
    if (closeAtEnd) return pos < data.size();
    return alive || pos < data.size();
  }
};

static uint64_t g_clock = 0;
static int g_yields = 0;
static int g_fails = 0;

static void expect(bool ok, const char *what) {
  printf("  %s %s\n", ok ? "[通过]" : "[失败]", what);
  if (!ok) g_fails++;
}

struct Result {
  unsigned len;
  uint64_t elapsed;
  int yields;
};

static Result run(FakeStream &st, int cap, long expected = -1, int stallMs = 8000,
                  int hardMs = 12000) {
  g_clock = 0;
  g_yields = 0;
  st.clock = &g_clock;
  st.nextAt = 0;
  uint64_t t0 = g_clock;
  MiniString out;
  readAllBodyCore(out, &st, cap, []() -> uint32_t { return (uint32_t)(++g_clock); },
                  []() { g_yields++; }, stallMs, hardMs, expected);
  return Result{out.length(), g_clock - t0, g_yields};
}

int main() {
  const int CAP = 64 * 1024;

  printf("场景 1: 正常响应(64KB 数据, 立即可读)\n");
  {
    FakeStream st;
    st.data.assign(CAP, 'x');
    Result r = run(st, CAP);
    expect(r.len == (unsigned)CAP, "读满整个上限 64KB");
    expect(r.yields > 0, "循环里让出过 CPU(不让出=真机 WDT abort)");
    printf("     用时(虚拟) %llu ms, 让出 %d 次\n", (unsigned long long)r.elapsed, r.yields);
  }

  printf("场景 2: 服务器装死(连接在, 但一个字节都不给)\n");
  {
    FakeStream st;
    Result r = run(st, CAP);
    expect(r.len == 0, "返回空, 不当成成功");
    expect(r.elapsed <= 12010, "在 12s 硬上限内结束(不会永远卡住)");
    expect(r.yields > 0, "等的时候也在让出 CPU");
    printf("     用时(虚拟) %llu ms, 让出 %d 次\n", (unsigned long long)r.elapsed, r.yields);
  }

  printf("场景 3: 半截响应后断开(只给 1000 字节)\n");
  {
    FakeStream st;
    st.data.assign(1000, 'y');
    st.closeAtEnd = true;
    Result r = run(st, CAP);
    expect(r.len == 1000, "拿到已到达的 1000 字节");
    expect(r.yields > 0, "收尾过程也让出 CPU");
  }

  printf("场景 4: 很慢的服务器 + 已知长度(每 200ms 给 512, 共 3000 字节)\n");
  {
    FakeStream st;
    st.data.assign(3000, 'z');
    st.delayMs = 200;
    Result r = run(st, CAP, 3000);
    expect(r.len == 3000, "慢但持续到达时能读完");
    expect(r.elapsed < 3000, "知道 Content-Length 就读满即返, 不白等 stall 超时");
    expect(r.yields > 0, "慢的时候也在让出 CPU");
    printf("     用时(虚拟) %llu ms(修之前会白等到 9 秒以上)\n", (unsigned long long)r.elapsed);
  }

  printf("场景 5: 响应比 cap 大(200KB, 上限 64KB)\n");
  {
    FakeStream st;
    st.data.assign(200 * 1024, 'w');
    Result r = run(st, CAP);
    expect(r.len == (unsigned)CAP, "读满上限就停, 不会无限增长");
  }

  printf("场景 6: keep-alive 不断开 + 已知长度(读完就该走)\n");
  {
    FakeStream st;
    st.data.assign(3000, 'k');
    st.closeAtEnd = false;      // 服务器不关连接
    Result r = run(st, CAP, 3000);
    expect(r.len == 3000, "读满 3000 字节");
    expect(r.elapsed < 200, "不做无谓等待, 立刻返回");
    printf("     用时(虚拟) %llu ms\n", (unsigned long long)r.elapsed);
  }

  printf("\n%s (%d 项失败)\n", g_fails ? "有断言没有通过" : "全部通过", g_fails);
  return g_fails ? 1 : 0;
}
