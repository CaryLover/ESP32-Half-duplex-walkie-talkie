# SenseCAP Watcher 对讲机

这是给 SenseCAP Watcher（ESP32-S3）做的独立测试固件。用 Watcher 的滚轮按键和内置麦克风、扬声器，与运行 AI Passport Cyber Firmware v1.0.0 的设备轮流通话。圆屏显示搜寻信道、待机、发送中和接收中，并标出对讲频道和射频信道。

## 固件下载

[watcher_walkie.bin](watcher_walkie.bin) 是已验证的应用镜像。SHA-256 校验值见 [SHA256SUMS](SHA256SUMS)。这份镜像用于兼容布局的 OTA 应用槽。

## 编译

在 ESP-IDF 5.5.3 的 PowerShell 中进入本目录。默认使用对讲频道 CH 1，开机后从射频信道 1 开始搜寻 AI Passport。

```powershell
idf.py menuconfig
idf.py build
```

在 `Watcher walkie-talkie` 菜单设置对讲频道，使其与 AI Passport 界面上的 `CH` 一致。自动搜寻使用中国 Wi‑Fi 区域设置，逐个测量射频信道 1 至 13 上的有效语音包数，再锁定收包最多的信道。关闭自动搜寻后，也可手动指定与 AI Passport 当前 2.4 GHz Wi‑Fi 相同的射频信道。Watcher 无需加入路由器。

成功编译后，应用文件为 `build/watcher_walkie.bin`。

## 上板前

Watcher 底部 USB 口用于数据。连接后用 `python -m serial.tools.list_ports -v` 找到它对应的串口，并在 Seeed 指南中核对你的设备版本。下面是官方备份命令的 Windows 形式，把 `COMx` 替换成 Watcher 的串口。备份文件包含出厂身份信息，请留在本机。

```powershell
esptool.py --port COMx --baud 2000000 --chip esp32s3 --before default_reset --after hard_reset --no-stub read_flash 0x9000 204800 nvsfactory.bin
Get-Item .\nvsfactory.bin
Get-FileHash .\nvsfactory.bin -Algorithm SHA256
```

本工程按小智 Watcher 32 MB 分区表编译。烧录前还要读取设备实际分区表和 OTA 启动槽，并确认原固件恢复方式。核对兼容后只写目标应用槽。不要执行全片擦除或把 AI Passport 的合并镜像写入 Watcher。

## 中键和充电灯

- 中键短按可唤醒屏幕。直接按住约 350 毫秒进入发送，听到开始提示音后讲话。松手立即停止发送，本机播放结束提示音。
- 电池供电时，亮屏或熄屏都可短按一下，在 1.5 秒内再次按住中键至少 3 秒，松手关机。关机手势不会发送语音。
- 插入 USB 后，指示灯和屏幕电池图标显示红色。充电芯片报告充满后，两者显示绿色。熄屏时可看指示灯。

## 对讲设置

双击中键打开对讲设置。滚动选择项目，单击进入调整，再转动滚轮改变数值。再次单击保存并回到设置列表。选择最后一项「返回」并单击，回到对讲主界面。确认后的设置在重启后保留。闲置 30 秒会关闭浮层并撤销未确认的调整。

扬声器音量默认 55%，每格 5%，可调至 0–100%。麦克风灵敏度以增益显示，默认 27 dB，每格 3 dB，可调至 0–30 dB。

- **射频信道**可选「自动」或 1–13。选择固定信道并确认后立即切换。确认「自动」会重新搜寻，此时按住 AI Passport 的 OK，直到 Watcher 锁定信道。
- **对讲频道**可选 1–6。将它设为与 AI Passport 对讲页显示的 `CH` 相同。

## 双机测试

1. AI Passport 进入「对讲机」，确认 `CH` 一致，并关闭自听。
2. Watcher 使用已保存的固定射频信道。使用「自动」时，在 AI Passport 按住 OK 约 10 秒，让 Watcher 比较各射频信道的收包数。Watcher 串口以 115200 波特率输出 `RF scan CH` 测量结果和 `Ready`。若 AI Passport 换了 Wi‑Fi 信道，在 Watcher 上重新确认「自动」即可搜寻。
3. 按住 Watcher 的滚轮说一句话，检查 AI Passport 是否出声。松手后按住 Passport 的 OK 键，检查 Watcher 是否出声。
4. Watcher 每约 5 秒打印语音帧数、最近收到的 `RSSI` 和音频诊断。`TX_STALE` 是超过 100 ms 发送时限的帧数，`TX_MAC_FAIL` 是 Wi‑Fi 层报告的发送失败数，`TX_CB_MAX_MS` 是开机以来最长的发送回调时延。`RX_AIR` 是进入播放队列之前统计的收包数，`RX_AIR_GAP` 是同一发射端在 160 ms 内相邻收包的序号跳号数。`RX_PLC` 是播放端生成的补帧数，包含松开按键后的短尾音。

音频使用 16 kHz 单声道和 20 ms 帧。每帧按 v1.0.0 格式打包为 167 字节，通过 ESP‑NOW 广播发送。接收端预缓冲 4 帧。缺帧时淡出到静音，短时断供最多等待 3 帧。Watcher 工作时关闭 Wi‑Fi 省电，包括未连接路由器时的 STA 省电。对讲音频未加密。

## 屏幕资源

圆屏由 Watcher 的 SPD2010 面板和 SPI3 驱动。屏幕单独刷新，背光在首次画面写入后打开。重做界面时，用安装了 Pillow 的 Windows Python 运行 `python tools/generate_watcher_ui.py`，生成固件图像资源和 PNG 预览。固件日常编译直接使用已有的图像资源。

## 源码参考

- [AI Passport Cyber Firmware v1.0.0 的 walkie.cc](https://github.com/legominism/ai-passport-cyber-firmware/blob/v1.0.0/main/walkie.cc)，复用 IMA ADPCM 实现。
- [小智 ESP32 的 SenseCAP Watcher 板级代码](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/sensecap-watcher)，用于核对音频引脚、供电和滚轮按键。
- [Seeed Watcher 开发环境与出厂分区备份](https://wiki.seeedstudio.com/build_watcher_development_environment/#flash)。
- [Espressif SPD2010 面板驱动](https://github.com/espressif/esp-iot-solution/tree/master/components/display/lcd/esp_lcd_spd2010)，面板初始化数据按 Apache 2.0 授权。
