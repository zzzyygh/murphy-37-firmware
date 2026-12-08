#!/usr/bin/env python3
"""把这次踩过的坑固化成机器可判定的不变量。

每条规则都对应一个真实发生过的故障, 不是为了好看:
  R1 取章不许直接反序列化原始 socket —— 无长度边界, 响应截断/keep-alive 时一直读
  R2 读循环必须让出 CPU —— 不让出 = core 0 上 idle 饿死 = Task WDT 5 秒 abort
  R3 知道长度就必须提前返回 —— 否则 keep-alive 下白等 stall 超时(实测 8 秒)
  R4 "上次任务未结束" 的检查必须在置 true 之前 —— 放反了每次取章都假报失败
  R5 为章名开的目录流必须用完即关 —— 不关就是每翻几十章吃掉几 KB
"""
import sys, os, re, tempfile, shutil, subprocess

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "firmware", "src")
MAIN = os.path.join(ROOT, "main.cpp")
NETREAD = os.path.join(ROOT, "net_read.h")


def load(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def rule_r1(main, netread):
    bad = re.search(r"deserializeJson\(\s*doc\s*,\s*[A-Za-z_]+\s*\.\s*getStream\s*\(", main)
    return (bad is None, "R1 取章没有直接读原始 socket")


def rule_r2(main, netread):
    body = netread
    ok = "yieldFn();" in body
    return (ok, "R2 读循环里有让出 CPU")


def rule_r3(main, netread):
    ok = re.search(r"expected\s*>=\s*0\s*&&.*out\.length\(\)\s*>=\s*expected", netread) is not None
    return (ok, "R3 已知长度时读到就返回")


def rule_r4(main, netread):
    i_check = main.find("上一次的任务如果还卡着")
    i_set = main.find("g_ftRunning = true;")
    if i_check < 0 or i_set < 0:
        return (False, "R4 找不到检查点或置位点")
    return (i_check < i_set, "R4 残留任务检查在置 true 之前")


def rule_r5(main, netread):
    ok = "if (selfOpened) tocClose();" in main
    return (ok, "R5 补章名的目录流用完即关")


RULES = [rule_r1, rule_r2, rule_r3, rule_r4, rule_r5]


def run_on(main_text, netread_text):
    results = []
    for fn in RULES:
        try:
            results.append(fn(main_text, netread_text))
        except Exception as e:                     # 规则本身写错也要暴露出来
            results.append((False, "%s 抛异常: %s" % (fn.__name__, e)))
    return results


def report(results, title):
    print(title)
    fails = 0
    for ok, desc in results:
        print("  %s %s" % ("[通过]" if ok else "[失败]", desc))
        if not ok:
            fails += 1
    return fails


def main():
    real = run_on(load(MAIN), load(NETREAD))
    fails = report(real, "=== 1. 正向: 当前源码")
    if fails:
        print("\n有 %d 条不变量被破坏" % fails)
        return 1

    # 反向验证: 每条规则都要能拦住对应的旧写法, 否则这些检查就是摆设
    print("\n=== 2. 反向: 逐个塞回旧写法, 必须报警")
    main_text, net_text = load(MAIN), load(NETREAD)
    moved = main_text.replace("  // 上一次的任务如果还卡着", "  // ", 1)
    moved = moved.replace("g_ftRunning = true;",
                          "g_ftRunning = true;  // 上一次的任务如果还卡着", 1)
    mutations = [
        ("R1", main_text.replace("deserializeJson(doc, g_ftBody)",
                                 "deserializeJson(doc, http.getStream())")),
        ("R2", (main_text, net_text.replace("yieldFn();", ""))),
        ("R3", (main_text, net_text.replace(
            "if (expected >= 0 && (long)out.length() >= expected) break;", ""))),
        ("R4", moved),
        ("R5", main_text.replace("if (selfOpened) tocClose();", "")),
    ]
    bad = 0
    for name, payload in mutations:
        if isinstance(payload, tuple):
            m, n = payload
        else:
            m, n = payload, net_text
        # R4 的变异是把置位挪到检查之前
        if name == "R4":
            idx_check = m.find("MOVED-AWAY")
            idx_set = m.find("g_ftRunning = true;")
            if idx_check > 0 and idx_set > 0:
                block_start = m.rfind("  if (g_ftRunning) {", 0, idx_check)
                if block_start > 0:
                    block_end = m.find("\n  }\n", idx_check)
                    if block_end > 0:
                        block = m[block_start:block_end + 5]
                        m = m[:block_start] + m[block_end + 5:]
                        pos = m.find("g_ftRunning = true;")
                        m = m[:pos] + block + m[pos:]
        res = run_on(m, n)
        caught = any(not ok for ok, _ in res)
        print("  %s %s" % ("[通过]" if caught else "[失败]", "%s 旧写法被拦住" % name))
        if not caught:
            bad += 1
    if bad:
        print("\n有 %d 条规则拦不住旧写法 —— 检查无效" % bad)
        return 2
    print("\n不变量检查全部有效")
    return 0


if __name__ == "__main__":
    sys.exit(main())
