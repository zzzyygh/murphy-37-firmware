// 墨水屏追更固件 v0.1 — 手机 legado(阅读3.0) 提供正文, 设备负责排版+刷屏
#pragma once

// ---- 网络 ----
// 留空即可: 用串口命令 `wifi <ssid> <password>` 设置(存 NVS, 不进仓库)
#define WIFI_SSID ""
#define WIFI_PASS ""
// 手机上阅读3.0 的网络服务地址
#define LEGADO_HOST "192.168.5.23"
#define LEGADO_PORT 1122

// 首次启动默认书(可在串口里用 open <bookUrl> 改)
#define DEFAULT_BOOK_URL ""

// ---- 按键(来自原理图) ----
#define PIN_KEY_LOCK 0
#define PIN_KEY1 1
#define PIN_KEY2 2
