# 墨菲 3.7 寸墨水屏阅读器固件

[![License: PolyForm Noncommercial 1.0.0](https://img.shields.io/badge/license-PolyForm_Noncommercial_1.0.0-red.svg)](LICENSE)
[![禁止商用](https://img.shields.io/badge/%E7%A6%81%E6%AD%A2%E5%95%86%E7%94%A8-No%20Commercial-red.svg)](LICENSE)

ESP32-S3 墨菲 3.7 寸（240×416）墨水屏阅读器的固件，通过 WiFi 连接局域网里的
[legado](https://github.com/gedoor/legado) 阅读服务，**自动追更章节**、翻页阅读。

## 直接烧录（不需要编译）

去 [Releases](../../releases) 下载 `reader-s3-full-16M.zip`，里面是完整的 16MB 整片镜像
（bootloader + 分区表 + 应用 + 字库），一个文件烧完：

```bash
esptool --chip esp32s3 -p <端口> -b 460800 write-flash 0x0 reader-s3-full-16M.bin
```

`<端口>` 在 macOS 是 `/dev/cu.usbmodem*`，Windows 是 `COMx`。看到
`Hash of data verified.` 即成功，设备会自动重启。

**硬件要求：ESP32-S3 + 16MB Flash。** 字库占 4.4MB，4MB / 8MB 的板子放不下。

## 第一次使用

镜像里不含任何 WiFi 和书籍数据（出厂空状态）。首次开机会走 4 步引导，**全部在设备上完成，不需要手机连热点**：

1. **按键说明** —— 按确认键继续
2. **连接 WiFi** —— 按确认键扫描，翻选你家网络，确认后在屏幕键盘上输密码
3. **开启阅读服务** —— 在手机上打开 legado（我的 → 其他设置 → 阅读服务，启动后记下 IP:端口）
4. **填写地址** —— 用屏幕键盘输入上一步记下的 `IP:端口`，长按返回即完成

觉得屏幕键盘输 WiFi 密码麻烦，也可以走「设置 → 手机配网」：设备开一个临时热点，
手机连上后用网页表单填。这只是备选路径，不是必须的。

设备本身不带书源，需要一个跑着 [legado](https://github.com/gedoor/legado) 的手机/电脑
（提供 `/getBookshelf`、`/getChapterList`、`/getBookContent`）。

## 操作

| 操作 | 作用 |
|---|---|
| 触摸点按 / 滑动 | 翻页；在目录和书架里滑动翻页 |
| 实体键 1/2/3 | 返回 / 上一页 / 下一页 |
| 熄屏后按任意实体键 | 唤醒，约 1.5 秒回到上次读到的位置 |
| 长按返回键 | 呼出菜单（目录 / 书架 / 下载 / 设置） |

触摸不能唤醒设备，这是故意的：触摸唤醒容易误触，砍掉之后主控才能进
deep sleep（待机电流从 30mA 量级降到 0.1mA 量级）。

## 功能

- 章节自动追更：读到章末自动取下一章，停手 5 秒后后台预取后续章节
- 本地章节缓存：8MB 分区、两块轮转，断网也能回看已读过的章节
- 目录按页懒加载（几百章的书不会一次读爆内存）
- 括号/标点避头尾、行尾标点回退
- 底栏显示「章号 · 章节名 · 页码」
- 前光亮度 0.1% 步进调节，休眠自动关灯
- 空闲 10 分钟关 WiFi 射频，5 分钟自动进深睡

## 从源码编译

需要 [PlatformIO](https://platformio.org/)：

```bash
cd firmware
pio run                     # 生成 .pio/build/esp32s3/firmware.bin
```

字库不在仓库里（4.4MB 太大），需要自己生成或用 Release 里的镜像。分区表见
`firmware/partitions.csv`。

## 已知限制

- 唤醒等于重新开机，有约 1.5 秒等待
- 1 秒内连续多次点开目录，可能偶发一次请求失败，隔几秒再点即可
- 依赖 legado 服务，没有它就取不到书

## 测试

`sim/` 下是主机侧测试，可以脱离硬件跑：

```bash
./sim/run.sh                      # 网络读取仿真 + 不变量检查（含反向验证）
python3 sim/check_invariants.py   # 只跑不变量检查
```

`sim/fulltest.py` 是真机串口测速脚本，需要设备连着 USB。

不变量检查覆盖了实际踩过的坑：读响应循环必须让出 CPU（否则 Task WDT 会 abort）、
不许直接反序列化原始 socket、补章名的目录流必须用完即关等。

## 授权

本项目采用 **[PolyForm Noncommercial License 1.0.0](LICENSE)**，**禁止商业使用**。

- **可以**：个人使用、修改、非商业性分享（需保留许可与版权声明）
- **不可以**：任何商业目的，包括但不限于烧录后出售或出租设备、预装固件销售硬件、以此提供付费服务、集成进商业产品
- 商业授权需与作者另行签约

[LICENSE](LICENSE) 是法律文本，条款以英文原文为准。
