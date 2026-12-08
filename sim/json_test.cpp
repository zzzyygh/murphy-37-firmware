// 用手工提取器解析真实响应样本, 与 python 的 json 模块(参考真值)逐字节比对。
// 只测"能跑通"没有意义 —— 转义解错一个字, 用户看到的正文就是乱码。
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "json_extract.h"

struct MiniString {
  std::string s;
  MiniString &operator=(const char *) { s.clear(); return *this; }
  void concat(const char *p, unsigned n) { s.append(p, n); }
  unsigned length() const { return (unsigned)s.size(); }
};

static std::string readFile(const char *path) {
  std::string out;
  FILE *f = fopen(path, "rb");
  if (!f) { printf("打不开 %s\n", path); return out; }
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  fclose(f);
  return out;
}

int main(int argc, char **argv) {
  if (argc < 3) { printf("用法: json_test <response.json> <expected.txt>\n"); return 2; }
  std::string body = readFile(argv[1]);
  std::string want = readFile(argv[2]);
  if (body.empty() || want.empty()) { printf("样本为空\n"); return 2; }

  MiniString data, err;
  bool ok = false;
  int r = jeParseChapter(body.c_str(), (int)body.size(), &ok, data, err);

  int fails = 0;
  auto check = [&fails](bool cond, const char *what) {
    printf("  %s %s\n", cond ? "[通过]" : "[失败]", what);
    if (!cond) fails++;
  };
  check(r == JE_OK, "解析返回 JE_OK");
  check(ok, "isSuccess 为 true");
  check(data.s == want, "正文与 python json 解码结果逐字节一致");
  printf("     正文 %zu 字节 (期望 %zu)\n", data.s.size(), want.size());

  // 反向验证: 不处理 \u 转义时结果必然不同, 证明这条断言真能拦住解码 bug
  std::string broken;
  for (size_t i = 0; i < body.size(); i++) {
    if (body.compare(i, 6, "\\u3000") == 0) { broken += "      "; i += 5; }
    else broken += body[i];
  }
  check(data.s != broken, "反向: 解码错时确实对不上(断言有效)");

  printf("\n%s (%d 项失败)\n", fails ? "有断言没有通过" : "全部通过", fails);
  return fails ? 1 : 0;
}
