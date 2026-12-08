#pragma once
#include <Arduino.h>

// 配对门户: 开热点 -> 手机打开 http://192.168.4.1 填表 -> 提交后把结果交给主程序保存
struct WifiSetupResult {
  String ssid;
  String pass;
  String host;      // 阅读服务地址, 如 192.168.31.150
  int port;         // 端口, 如 1122
};

bool wifiSetupStart(const char *apName = "MoFei-Setup");   // 成功开热点返回 true
void wifiSetupStop();                                      // 关热点, 回到 STA 模式
bool wifiSetupActive();
bool wifiSetupPoll(WifiSetupResult *out);                  // 收到提交时填 out 并返回 true(只返回一次)
