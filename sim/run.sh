#!/bin/bash
# 仿真 + 反向验证。
#
# 只有"修好的版本能过"还不够 —— 还要证明这套断言真能拦住旧 bug。
# 所以第二步把 net_read.h 里的 yieldFn() 删掉(等价于回到会触发 Task WDT 的写法),
# 重新编译跑同一套断言: 那时必须报错, 否则这些断言就是摆设。
set -u
here="$(cd "$(dirname "$0")" && pwd)"
fw="$here/../firmware/src"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

echo "=== 0. 不变量检查(防这次修过的坑被改回去)"
python3 "$here/check_invariants.py" || exit 1
echo
echo "=== 1. 正向: 用固件里同一份 net_read.h"
clang++ -std=c++14 -O1 -Wall -I"$fw" -o "$tmp/forward" "$here/net_sim.cpp" || exit 1
"$tmp/forward"
forward_rc=$?

echo
echo "=== 2. 反向: 删掉 yieldFn() (模拟"循环不让出 CPU"的旧写法)"
grep -v 'yieldFn();' "$fw/net_read.h" > "$tmp/net_read_noyield.h"
clang++ -std=c++14 -O1 -Wall -I"$fw" -DNET_READ_HEADER="\"$tmp/net_read_noyield.h\"" \
        -o "$tmp/reverse" "$here/net_sim.cpp" || exit 1
"$tmp/reverse" > "$tmp/rev.log" 2>&1
reverse_rc=$?
tail -4 "$tmp/rev.log"
echo
if [ $reverse_rc -ne 0 ]; then
  echo "反向验证: 旧写法被判失败 —— 断言有效"
else
  echo "反向验证: 旧写法居然也过了 —— 断言是摆设, 必须修"
  exit 2
fi
exit $forward_rc
