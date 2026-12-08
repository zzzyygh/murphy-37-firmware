#include "wifi_setup.h"

#include <DNSServer.h>
#include <WebServer.h>
#include <WiFi.h>

// 配网门户: 屏幕没键盘, 只能靠手机网页填 WiFi + 阅读服务地址。
// 这里只管"收参数", 不连网不重启 —— 连网/存 NVS/切页面都由主程序在 wifiSetupPoll 返回 true 后做,
// 避免把显示和重启逻辑耦合进门户模块。

namespace {

const char *kTag = "[wifi-setup]";
const char *kApPass = "";            // 热点不设密码: 现场配网最省事, 且它只活几十秒
// 固定 AP 网段, 手机浏览器访问 http://192.168.4.1
const IPAddress kApIp(192, 168, 4, 1);
const IPAddress kApMask(255, 255, 255, 0);
const int kDefaultPort = 1122;

WebServer server(80);
DNSServer dns;
String g_apName = "MoFei-Setup";
bool g_active = false;
bool g_routesAdded = false;  // WebServer 的 handler 列表只能挂一次, 反复 start/stop 重复注册会白吃 RAM
bool g_pending = false;      // 有提交结果还没被主程序取走
WifiSetupResult g_result;

// ---- 页面片段: 分块 sendContent 发送, 避免整页拼成一个 3KB 的 String ----

const char *kHead1 =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>配网</title><style>"
    "body{margin:0;padding:16px;background:#f4f5f7;font:16px/1.5 -apple-system,sans-serif;color:#222}"
    ".card{max-width:420px;margin:0 auto;background:#fff;border-radius:12px;padding:18px}"
    "h2{margin:0 0 6px;font-size:20px}"
    ".hint{margin:0 0 14px;color:#666;font-size:13px;word-break:break-all}"
    "label{display:block;margin:14px 0 6px;font-size:14px;color:#444}"
    "input{width:100%;box-sizing:border-box;padding:13px;font-size:17px;"
    "border:1px solid #ccc;border-radius:8px;background:#fafafa}"
    "button{width:100%;margin-top:20px;padding:15px;font-size:17px;border:0;"
    "border-radius:8px;background:#111;color:#fff}"
    ".err{margin:12px 0 0;padding:10px;border-radius:8px;background:#fdecea;color:#a00;font-size:14px}"
    ".ok{font-size:18px;margin:12px 0}"
    "</style></head><body><div class=\"card\"><h2>墨菲配网</h2>"
    "<p class=\"hint\">手机已连热点 <b>";

const char *kHead2 = "</b>，填完点「保存并连接」</p>";

const char *kForm1 =
    "<form method=\"POST\" action=\"/save\">"
    "<label>WiFi 名称 (SSID)</label>"
    "<input name=\"ssid\" value=\"";
const char *kForm2 =
    "\" autocapitalize=\"off\" autocomplete=\"off\" autocorrect=\"off\" required>"
    "<label>WiFi 密码</label>"
    "<input name=\"pass\" type=\"password\" autocomplete=\"off\" placeholder=\"开放网络可留空\">"
    "<label>阅读服务地址</label>"
    "<input name=\"host\" value=\"";
const char *kForm3 =
    "\" inputmode=\"decimal\" autocapitalize=\"off\" autocomplete=\"off\" placeholder=\"192.168.31.150\" required>"
    "<label>端口</label>"
    "<input name=\"port\" type=\"number\" min=\"1\" max=\"65535\" inputmode=\"numeric\" value=\"";
const char *kForm4 =
    "\"></form></div></body></html>";

const char *kSavedPage =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>已保存</title><style>"
    "body{margin:0;padding:16px;background:#f4f5f7;font:16px/1.5 -apple-system,sans-serif;color:#222}"
    ".card{max-width:420px;margin:0 auto;background:#fff;border-radius:12px;padding:18px}"
    "</style></head><body><div class=\"card\"><h2>已保存</h2>"
    "<p class=\"ok\">设备正在连接，稍后请回设备屏幕查看结果。<br>已可断开此热点。</p>"
    "</div></body></html>";

// 表单回填必须转义, 否则 SSID 里带 < & " 会把页面结构搞坏
String htmlEscape(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s.charAt(i);
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

// chunked 输出: 先发头, 再一块块发, 最后 sendContent("") 结束
void sendChunked(const char *type) {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, type, "");
}

void sendFormPage(const String &err, const String &vSsid, const String &vHost, const String &vPort) {
  sendChunked("text/html; charset=utf-8");
  server.sendContent(kHead1);
  server.sendContent(htmlEscape(g_apName));
  server.sendContent(kHead2);
  if (err.length()) {
    server.sendContent("<p class=\"err\">");
    server.sendContent(htmlEscape(err));
    server.sendContent("</p>");
  }
  server.sendContent(kForm1);
  server.sendContent(htmlEscape(vSsid));
  server.sendContent(kForm2);
  server.sendContent(htmlEscape(vHost));
  server.sendContent(kForm3);
  server.sendContent(htmlEscape(vPort));
  server.sendContent(kForm4);
  server.sendContent("");
}

void sendSavedPage() {
  sendChunked("text/html; charset=utf-8");
  server.sendContent(kSavedPage);
  server.sendContent("");
}

String clientIp() { return server.client().remoteIP().toString(); }

// GET / 和所有未知路径都回表单页: 手机连上热点后会自动探测 /generate_204、/hotspot-detect.html
// 之类地址, 一律给表单页就能触发"点击登录/已连接 WiFi"的弹出提示(简易 Captive Portal)
void handleForm() {
  Serial.printf("%s GET %s 来自 %s\n", kTag, server.uri().c_str(), clientIp().c_str());
  sendFormPage(String(), String(), String(), String(kDefaultPort));
}

void handleNotFound() {
  Serial.printf("%s %s %s 来自 %s -> 回表单页\n", kTag,
                server.method() == HTTP_POST ? "POST" : "GET",
                server.uri().c_str(), clientIp().c_str());
  sendFormPage(String(), String(), String(), String(kDefaultPort));
}

// 端口: 空=缺省 1122; 否则必须纯数字且 1~65535
bool parsePort(const String &raw, int *out, String *err) {
  if (raw.length() == 0) {
    *out = kDefaultPort;
    return true;
  }
  if (raw.length() > 5) {
    *err = "端口超出范围(1~65535)";
    return false;
  }
  for (size_t i = 0; i < raw.length(); i++) {
    if (!isDigit(raw.charAt(i))) {
      *err = "端口只能是数字";
      return false;
    }
  }
  long v = raw.toInt();
  if (v < 1 || v > 65535) {
    *err = "端口超出范围(1~65535)";
    return false;
  }
  *out = (int)v;
  return true;
}

void handleSave() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  String host = server.arg("host");
  String portRaw = server.arg("port");
  ssid.trim();
  host.trim();
  portRaw.trim();

  // 密码绝不进日志, 只打长度
  Serial.printf("%s POST /save 来自 %s: args=%d ssid='%s' pass(len)=%u host='%s' port='%s'\n",
                kTag, clientIp().c_str(), server.args(), ssid.c_str(),
                (unsigned)pass.length(), host.c_str(), portRaw.c_str());

  String err;
  if (ssid.length() == 0) {
    err = "WiFi 名称不能为空";
  } else if (host.length() == 0) {
    err = "阅读服务地址不能为空";
  } else if (host.indexOf(' ') >= 0) {
    err = "阅读服务地址不能含空格";
  }

  int port = kDefaultPort;
  if (err.length() == 0 && !parsePort(portRaw, &port, &err)) {
    // parsePort 已写好原因
  }

  if (err.length()) {
    Serial.printf("%s 校验失败: %s (ssid='%s' host='%s' port='%s')\n", kTag, err.c_str(),
                  ssid.c_str(), host.c_str(), portRaw.c_str());
    // 用 200 + 页面内提示, 手机浏览器不会跳错误页, 用户直接重填
    sendFormPage(err, ssid, host, portRaw);
    return;
  }

  g_result.ssid = ssid;
  g_result.pass = pass;
  g_result.host = host;
  g_result.port = port;
  g_pending = true;
  Serial.printf("%s 提交成功: ssid='%s' host='%s' port=%d (等主程序取走)\n", kTag, ssid.c_str(),
                host.c_str(), port);
  sendSavedPage();
}

void addRoutesOnce() {
  if (g_routesAdded) return;
  server.on("/", HTTP_GET, handleForm);
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound(handleNotFound);
  g_routesAdded = true;
}

}  // namespace

bool wifiSetupStart(const char *apName) {
  if (g_active) {
    Serial.printf("%s 已在运行, 复用现有门户 ip=%s\n", kTag, WiFi.softAPIP().toString().c_str());
    return true;
  }
  g_apName = (apName && *apName) ? apName : "MoFei-Setup";

  WiFi.persistent(false);  // 门户只在内存里开, 别每次都写 NVS
  WiFi.mode(WIFI_AP_STA);  // AP_STA: 热点开着的同时允许 STA 侧继续尝试连已存网络
  WiFi.softAPConfig(kApIp, kApIp, kApMask);

  bool ok = WiFi.softAP(g_apName.c_str(), kApPass);
  if (!ok) {
    Serial.printf("%s 开热点失败 name='%s'\n", kTag, g_apName.c_str());
    WiFi.mode(WIFI_STA);
    return false;
  }

  IPAddress ip = WiFi.softAPIP();
  // 简易 Captive Portal: 所有域名都解析到本机
  dns.start(53, "*", kApIp);
  addRoutesOnce();
  server.begin();

  g_active = true;
  g_pending = false;
  Serial.printf("%s 热点已开: ssid='%s' pass='%s' ip=%s 门户 http://%s\n", kTag,
                g_apName.c_str(), kApPass, ip.toString().c_str(), ip.toString().c_str());
  return true;
}

void wifiSetupStop() {
  if (!g_active) {
    Serial.printf("%s 停止: 本来就没在跑\n", kTag);
    return;
  }
  server.stop();
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  g_active = false;
  g_pending = false;
  Serial.printf("%s 门户已停止, 回到 STA 模式\n", kTag);
}

bool wifiSetupActive() { return g_active; }

bool wifiSetupPoll(WifiSetupResult *out) {
  if (!g_active) return false;
  dns.processNextRequest();  // 处理 DNS 劫持请求, 让手机把任意域名都打到门户
  server.handleClient();
  if (!g_pending) return false;

  if (out) *out = g_result;
  Serial.printf("%s 主程序取走结果: ssid='%s' host='%s' port=%d\n", kTag,
                g_result.ssid.c_str(), g_result.host.c_str(), g_result.port);
  g_pending = false;
  g_result = WifiSetupResult();  // 清空, 保证只交付一次(含密码, 别留在内存里)
  return true;
}
