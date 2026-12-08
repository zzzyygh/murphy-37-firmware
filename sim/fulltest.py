#!/usr/bin/env python3
"""真机全路径测速/成功率报告。

一次连接内跑完(每打开一次串口都会复位设备, 所以不能分多次跑)。
每项都用设备自己日志里的"用时"统计, 不用墙钟, 避免把画屏时间算进网络耗时。

用法: PYTHONPATH=./pylibs python3 sim/fulltest.py
"""
import glob, re, statistics, sys, time
import serial

PORT = glob.glob("/dev/cu.usbmodem*")
if not PORT:
    print("找不到串口, 设备是不是休眠了?")
    sys.exit(1)

s = serial.Serial(PORT[0], 115200, timeout=0.2)
s.dtr = False
s.rts = False


def pump(sec):
    t = time.time()
    out = ""
    while time.time() - t < sec:
        n = s.in_waiting
        if n:
            out += s.read(n).decode("utf-8", "replace")
        else:
            time.sleep(0.02)
    return out


def send(cmd):
    s.write((cmd + "\n").encode())
    s.flush()


def cmd(c, pat, maxwait=15.0):
    s.reset_input_buffer()
    t0 = time.time()
    send(c)
    rx = re.compile(pat)
    out = ""
    while time.time() - t0 < maxwait:
        n = s.in_waiting
        if n:
            out += s.read(n).decode("utf-8", "replace")
            if rx.search(out):
                break
        else:
            time.sleep(0.02)
    return out, int((time.time() - t0) * 1000)


def stat(name, vals, ok, total):
    if not vals:
        print("%-16s 成功 %d/%d  耗时: 无数据" % (name, ok, total))
        return
    vals = sorted(vals)
    print("%-16s 成功 %d/%d  耗时 min=%d p50=%d max=%d ms" % (
        name, ok, total, vals[0], int(statistics.median(vals)), vals[-1]))


print("等启动...")
boot = pump(14)
print("启动:", "OK" if "boot] F" in boot else "异常")

# ---- 1. 环境 ----
out, _ = cmd("status", r"heap=", 5)
heap = re.search(r"heap=(\d+) max=(\d+) frag=(\d+)", out)
if heap:
    print("堆: %s 字节, 最大连续块 %s, 碎片 %s%%" % (heap.group(1), heap.group(2), heap.group(3)))

out, _ = cmd("socks", r"psram=", 6)
m = re.search(r"可建 (\d+) 个", out)
print("可建 socket:", m.group(1) if m else "?")

# ---- 2. TCP 连通 ----
lat, ok = [], 0
for i in range(6):
    out, _ = cmd("tcp 192.168.31.150:1122", r"errno=", 8)
    m = re.search(r"-> (\S+) 用时 (\d+) ms errno=(-?\d+)", out)
    if m and m.group(1) == "通":
        ok += 1
        lat.append(int(m.group(2)))
    elif m:
        print("   TCP 失败 errno=%s" % m.group(3))
stat("TCP 连接", lat, ok, 6)

# ---- 3. 书架 ----
lat, ok = [], 0
for i in range(3):
    out, _ = cmd("shelf", r"\[shelf\] (流式读完|取书架失败|加载失败)", 20)
    m = re.search(r"共 (\d+) 本, 用 (\d+)ms", out)
    if m:
        ok += 1
        lat.append(int(m.group(2)))
        books = m.group(1)
    else:
        e = re.search(r"\[shelf\] HTTP (-?\d+)", out)
        print("   书架失败 HTTP=%s" % (e.group(1) if e else "?"))
stat("书架", lat, ok, 3)
print("   书架本数:", books if lat else "-")

# ---- 4. 目录 ----
lat, ok = [], 0
for i in range(3):
    out, _ = cmd("toc", r"\[toc\] 当前 \d+ 章", 25)
    m = re.search(r"已解析 (\d+) 章\(需要 (\d+)\), 用 (\d+) ms", out)
    if m and int(m.group(1)) > 0:
        ok += 1
        lat.append(int(m.group(3)))
    else:
        e = re.search(r"\[toc\] HTTP (-?\d+)", out)
        print("   目录失败 HTTP=%s" % (e.group(1) if e else "?"))
stat("目录", lat, ok, 3)

# ---- 5. 取章(跨缓存窗口, 必须真联网) ----
lat, ok, fails = [], 0, []
chapters = [120, 260, 400, 180, 330, 470, 200, 280, 150, 360]
for k in chapters:
    out, _ = cmd("idx %d" % k, r"\[json\] 正文|取章超时|取章失败|命中缓存", 25)
    m = re.search(r"\[net\] HTTP \d+ 用时 (\d+)ms", out)
    hit = "命中缓存" in out and not m
    if "[json] 正文" in out or hit:
        ok += 1
        if m:
            lat.append(int(m.group(1)))
    else:
        code = re.search(r"\[net\] 失败: (-?\d+) ?(.*)", out)
        err = re.search(r"\[net\] 现场.*", out)
        fails.append((k, code.group(1) if code else "?", code.group(2) if code else "",
                      err.group(0) if err else ""))
stat("取章(联网)", lat, ok, len(chapters))
for f in fails:
    print("   失败 第%d章 code=%s %s" % (f[0], f[1], f[2]))
    if f[3]:
        print("      ", f[3])

# ---- 6. 重复取同一章(缓存命中) ----
lat, ok = [], 0
for i in range(3):
    out, _ = cmd("idx 202", r"\[json\] 正文|命中缓存|取章失败", 20)
    if "[json] 正文" in out or "命中缓存" in out:
        ok += 1
        m = re.search(r"用时 (\d+)ms", out)
        if m:
            lat.append(int(m.group(1)))
stat("重复取同一章", lat, ok, 3)

# ---- 7. 失败现场 ----
out, _ = cmd("netlog", r"共记录|diag\]", 6)
print("\n--- 设备记录的故障现场 ---")
lines = [l for l in out.splitlines() if "diag]" in l]
print("\n".join(lines) if lines else "(无故障记录)")
s.close()
