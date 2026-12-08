#pragma once
#include <stdint.h>

// 从 legado 的 /getBookContent 响应里取字段, 不给堆增加任何临时大块。
//
// 为什么不用 ArduinoJson:
//   一份章节 JSON 实测 10919 字节, 解析需要一块 >=11KB 的连续内存。
//   长跑之后堆被切成几个 8KB 的洞(任务栈一释放就是 8180), 根本拿不到 11KB,
//   于是每一章都报 json:NoMemory —— 用户看到的就是"翻着翻着全都加载失败"。
//   这个接口只有三个固定字段, 手工提取既省内存又能精确控制, 不会再有这个问题。
//
// 正确性由 sim/ 里的主机测试拿真实响应样本逐字节比对(python 的 json 作参考真值)。

// 在 [s, s+n) 里找 key(含引号, 如 "data") 之后的冒号, 返回值起点
static inline const char *jeFindKey(const char *s, int n, const char *key, int keyLen) {
  for (int i = 0; i + keyLen < n; i++) {
    bool hit = true;
    for (int k = 0; k < keyLen; k++) {
      if (s[i + k] != key[k]) { hit = false; break; }
    }
    if (!hit) continue;
    int j = i + keyLen;
    while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
    if (j < n && s[j] == ':') {
      j++;
      while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
      return s + j;
    }
  }
  return nullptr;
}

// 把 JSON 字符串字面量(从 p 开始, 已跳过开引号)解码写进 out, 返回收尾引号之后的位置。
// 处理 \" \\ \/ \b \f \n \r \t \uXXXX。
// shortcut: \uXXXX 只按基本平面处理, 遇到代理对(emoji)会输出两个替换码点;
//           小说正文里不会出现, 真出现了再加代理对合并。
template <class StrT>
static inline const char *jeUnescape(const char *p, int n, StrT &out) {
  int i = 0;
  auto put = [&out](const char *b, int len) { out.concat(b, (unsigned)len); };
  char tmp[4];
  while (i < n) {
    char c = p[i];
    if (c == '"') { i++; break; }
    if (c != '\\') {
      // 连续普通字节一起送, 减少 concat 次数
      int st = i;
      while (i < n && p[i] != '"' && p[i] != '\\') i++;
      put(p + st, i - st);
      continue;
    }
    i++;                                     // 跳过反斜杠
    if (i >= n) break;
    char e = p[i++];
    switch (e) {
      case 'n': tmp[0] = '\n'; put(tmp, 1); break;
      case 'r': tmp[0] = '\r'; put(tmp, 1); break;
      case 't': tmp[0] = '\t'; put(tmp, 1); break;
      case 'b': tmp[0] = '\b'; put(tmp, 1); break;
      case 'f': tmp[0] = '\f'; put(tmp, 1); break;
      case '"': tmp[0] = '"'; put(tmp, 1); break;
      case '\\': tmp[0] = '\\'; put(tmp, 1); break;
      case '/': tmp[0] = '/'; put(tmp, 1); break;
      case 'u': {
        if (i + 4 > n) { i = n; break; }
        uint32_t cp = 0;
        for (int k = 0; k < 4; k++) {
          char h = p[i + k];
          cp <<= 4;
          if (h >= '0' && h <= '9') cp |= (uint32_t)(h - '0');
          else if (h >= 'a' && h <= 'f') cp |= (uint32_t)(h - 'a' + 10);
          else if (h >= 'A' && h <= 'F') cp |= (uint32_t)(h - 'A' + 10);
        }
        i += 4;
        // UTF-8 编码(U+3000 这类全角空格在正文里很常见, 必须解对)
        if (cp < 0x80) {
          tmp[0] = (char)cp;
          put(tmp, 1);
        } else if (cp < 0x800) {
          tmp[0] = (char)(0xC0 | (cp >> 6));
          tmp[1] = (char)(0x80 | (cp & 0x3F));
          put(tmp, 2);
        } else {
          tmp[0] = (char)(0xE0 | (cp >> 12));
          tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
          tmp[2] = (char)(0x80 | (cp & 0x3F));
          put(tmp, 3);
        }
        break;
      }
      default: tmp[0] = e; put(tmp, 1); break;   // 不认识的转义原样保留
    }
  }
  return p + i;
}

// 结果码与原来的 code 语义保持一致, 方便上层不改判断
enum JeResult { JE_OK = 0, JE_NOT_BOOL = -3, JE_NO_DATA = -4, JE_EMPTY = -2 };

// 返回 JE_OK 时: isSuccess 已填, data 写进 out(调用方应先清空它), err 写进 errOut
template <class StrT>
static inline int jeParseChapter(const char *s, int n, bool *isSuccess, StrT &data, StrT &errOut) {
  if (!s || n <= 0) return JE_EMPTY;
  const char *p = jeFindKey(s, n, "\"isSuccess\"", 11);
  if (p && p < s + n) {
    *isSuccess = (p[0] == 't');
  } else {
    *isSuccess = false;
  }
  const char *e = jeFindKey(s, n, "\"errorMsg\"", 10);
  if (e && e < s + n && *e == '"') jeUnescape(e + 1, (int)(s + n - e - 1), errOut);

  const char *d = jeFindKey(s, n, "\"data\"", 6);
  if (!d || d >= s + n || *d != '"') return JE_NO_DATA;
  jeUnescape(d + 1, (int)(s + n - d - 1), data);
  return JE_OK;
}
