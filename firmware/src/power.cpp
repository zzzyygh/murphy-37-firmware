#include "power.h"

// 全部状态都是 uint32_t 时间戳, 比较一律用差值 (uint32_t)(now - last),
// 这样 millis() 回绕(~49.7 天)时结果仍然正确。
static uint32_t s_timeoutMs   = 0;  // 0 = 关闭自动休眠
static uint32_t s_lastActiveMs = 0; // 上一次 activity 的时刻
static bool     s_asleep      = false;

// 计算以 now 为基准的空闲时长(独立成函数, 自检里可喂假时间验证回绕)
static inline uint32_t idleAt(uint32_t now) {
  return (uint32_t)(now - s_lastActiveMs);
}

void powerInit(uint32_t timeoutMs) {
  s_timeoutMs    = timeoutMs;
  s_lastActiveMs = millis();
  s_asleep       = false;
  Serial.printf("[power] init: timeout=%lums (%s), lastActive=%lu\n",
                (unsigned long)s_timeoutMs,
                s_timeoutMs ? "自动休眠已启用" : "自动休眠关闭",
                (unsigned long)s_lastActiveMs);
}

void powerSetTimeoutMs(uint32_t timeoutMs) {
  if (timeoutMs == s_timeoutMs) return;   // 没变就不吵
  uint32_t old = s_timeoutMs;
  s_timeoutMs = timeoutMs;
  Serial.printf("[power] timeout 变更: %lums -> %lums\n",
                (unsigned long)old, (unsigned long)s_timeoutMs);
}

uint32_t powerTimeoutMs() {
  return s_timeoutMs;
}

void powerActivity() {
  if (s_asleep) {
    // 睡着时用户摸一下就算醒(唤醒日志由 powerWake 统一打, 这里不重复)
    powerWake();
    return;
  }
  s_lastActiveMs = millis();
  // 故意不逐次打日志: 翻阅时每页都调用, 打出来太吵
}

uint32_t powerIdleMs() {
  return idleAt(millis());
}

bool powerShouldSleep() {
  if (s_asleep) return false;             // 已睡就不再重复触发
  if (s_timeoutMs == 0) return false;     // 0 = 关闭
  return idleAt(millis()) >= s_timeoutMs;
}

void powerMarkAsleep() {
  if (s_asleep) return;
  s_asleep = true;
  Serial.printf("[power] 进入休眠 (idle=%lums, timeout=%lums)\n",
                (unsigned long)idleAt(millis()), (unsigned long)s_timeoutMs);
}

bool powerIsAsleep() {
  return s_asleep;
}

void powerWake() {
  s_asleep       = false;
  s_lastActiveMs = millis();
  Serial.printf("[power] 唤醒, 计时重置 (timeout=%lums)\n", (unsigned long)s_timeoutMs);
}

// ---------------- 自检(只在 -DPOWER_SELFTEST 下编译, 正常构建不包含) ----------------
#ifdef POWER_SELFTEST

static int s_selfTestFails = 0;

static void selfTestCheck(bool cond, const char *what) {
  Serial.printf("[power][selftest] %s: %s\n", cond ? "PASS" : "FAIL", what);
  if (!cond) s_selfTestFails++;
}

// 不靠真实等待: 直接改 s_lastActiveMs 造出"已经过了 N 毫秒"的状态,
// 回绕用例则手工构造 last/now 验证差值比较。
void powerSelfTest() {
  Serial.println("[power][selftest] start");

  // 1) 超时判定: 2999ms 不该睡, 3000ms 该睡
  powerInit(3000);
  s_lastActiveMs = millis() - 2999;
  selfTestCheck(!powerShouldSleep(), "idle=2999 < timeout=3000 不睡");
  s_lastActiveMs = millis() - 3000;
  selfTestCheck(powerShouldSleep(), "idle=3000 >= timeout=3000 该睡");
  selfTestCheck(powerIdleMs() >= 3000, "powerIdleMs 反映真实空闲时长");

  // 2) markAsleep 后不再触发(即使空闲继续增长)
  powerMarkAsleep();
  selfTestCheck(powerIsAsleep(), "markAsleep 后 powerIsAsleep()==true");
  s_lastActiveMs = millis() - 60000;
  selfTestCheck(!powerShouldSleep(), "已睡状态下 powerShouldSleep()==false");

  // 3) wake 后清标记 + 重新计时
  powerWake();
  selfTestCheck(!powerIsAsleep(), "wake 后 powerIsAsleep()==false");
  selfTestCheck(!powerShouldSleep(), "wake 后立即不应再睡");
  s_lastActiveMs = millis() - 3000;
  selfTestCheck(powerShouldSleep(), "唤醒后重新计满 timeout 仍会睡");

  // 4) millis 回绕: last=0xFFFFF000, now=0x00001000, 差值应为 0x2000(8192)
  s_lastActiveMs = 0xFFFFF000u;
  selfTestCheck(idleAt(0x00001000u) == 0x2000u, "millis 回绕差值正确(8192ms)");
  selfTestCheck(idleAt(0xFFFFF000u) == 0u, "同一时刻差值为 0");

  // 5) timeout=0 表示关闭
  powerSetTimeoutMs(0);
  s_lastActiveMs = millis() - 100000;
  selfTestCheck(!powerShouldSleep(), "timeout=0 时永不该睡");
  selfTestCheck(powerTimeoutMs() == 0, "powerTimeoutMs 反映最新值");

  // 6) 睡眠中 activity 自动唤醒
  powerSetTimeoutMs(3000);
  powerMarkAsleep();
  powerActivity();
  selfTestCheck(!powerIsAsleep(), "睡眠中 powerActivity 自动唤醒");
  selfTestCheck(powerIdleMs() < 3000, "唤醒后空闲计时已重置");

  // 收尾: 恢复到可用状态
  powerInit(3000);
  Serial.printf("[power][selftest] done: %s (fails=%d)\n",
                s_selfTestFails ? "FAIL" : "ALL PASS", s_selfTestFails);
}

#endif  // POWER_SELFTEST
