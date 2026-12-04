# ESP32 半双工对讲机

把 **SenseCAP Watcher** 和 **FoloToy AI Passport** 用作按键对讲机。同型号可以配对，两种设备也可以混用。按住对讲键，听到提示音后说话，松开结束。同一组内的设备轮流发言。

| 对讲模式 | 适用场景 | 使用条件 |
| --- | --- | --- |
| **近距** | 两台设备在 2.4 GHz 射频覆盖范围内，通过 ESP-NOW 直接通话 | 两台设备的射频信道和对讲频道分别一致。无需路由器或中继服务器。 |
| **远距** | 两台设备在不同地点，通过 Wi-Fi 和自建中继通话 | 两台设备分别连接 2.4 GHz Wi-Fi，使用各自的 MQTT 账号，并在管理台划入同一组。 |

Wi-Fi 或中继链路失效时，设备自动回到近距，射频信道和对讲频道均回落到 `01`。Wi-Fi 图标显示联网状态和信号强度。MQTT 注册与 UDP 探测通过后，设备才显示绿色中继图标和「远距」。

## 支持的设备与烧录

| 设备 | 芯片与闪存 | 对讲键 | 烧录与恢复 |
| --- | --- | --- | --- |
| SenseCAP Watcher | ESP32-S3，32 MB | 滚轮中键 | [Watcher 烧录说明](SenseWatcher/README.md) |
| FoloToy AI Passport | ESP32-C3，8 MB | OK 键 | [FoloToy 烧录说明](FoloToy/README.md) |

烧录前按对应说明确认设备的 OTA 分区布局。脚本会备份当前应用槽，便于恢复。仓库里的两个 `*_walkie.bin` 是早期发布的镜像。需要使用本文介绍的远距对讲和手机配网功能时，请从当前源码构建镜像，并用烧录脚本的 `--image` 指定新文件。

## 快速开始

[Windows 远距对讲客户端](Windows/README.md) 连接现有中继，使用空格键对讲。

### 近距直连

1. 两台设备都双击对讲键打开设置，在「对讲模式」中选择「近距」。Watcher 转动滚轮，FoloToy 使用上下键，再短按对讲键确认。
2. 将两台设备的「射频信道」和「对讲频道」分别设为同样的值。首次测试可都用 `01`。
3. 一台设备按住对讲键发送，另一台设备收听。松开后交换方向测试。

射频信道可设为 `01`–`13`，也可选「自动」搜台。搜台时，让固定射频信道的一台发射，另一台在相同对讲频道下启动搜台。设置中还可以调整扬声器音量和麦克风灵敏度。

### 远距对讲

1. 按 [中继部署与恢复指南](DEPLOYMENT.md) 部署 EMQX、UDP 中继和管理台。在管理台用不同的设备 ID 注册两台设备，并将它们加入同一组。
2. 在设备上选择「WIFI设置」或「远程对讲 → 手机配置」开启配网热点。手机连接屏幕上的 `TALKER-xxxxxx`，热点密码为 `88888888`。在手机浏览器打开 [http://192.168.4.1/](http://192.168.4.1/)。
3. 在页面填写 Wi-Fi、中继地址及本机的 MQTT 用户名和密码。默认注册端口为 `1883/tcp`，语音端口为 `40100/udp`。
4. 在「对讲模式」中选择「远距」，等两台设备都显示绿色中继图标。将它们接到不同的网络，轮流按键通话，确认双向收音。

## 中继与管理台

EMQX 负责 MQTT 认证和控制消息传递。中继维护设备会话和话权，并通过 UDP 转发语音。管理台用于分组、注册和停用设备、重置 MQTT 密码，以及查看设备状态。HTTPS 可以用 Nginx 通过标准 `443/tcp` 提供，EMQX Dashboard 可通过 SSH 转发访问。

- [中继部署与恢复指南](DEPLOYMENT.md) 包括 VPS 安装、SSH 免密、DNS、防火墙、证书续期和无备份重装。
- [全国对讲技术说明](Nationwide/README.md) 包括配网、联调验收、协议和语音模拟器。

## 从源码构建

分别在对应设备目录进入 ESP-IDF 环境，再执行构建。

| 目录 | ESP-IDF 版本 | 应用镜像 |
| --- | --- | --- |
| [FoloToy/](FoloToy/) | 6.1.1 | `build/passport_walkie.bin` |
| [SenseWatcher/](SenseWatcher/) | 5.5.3 | `build/watcher_walkie.bin` |

```bash
idf.py -D SDKCONFIG=sdkconfig.nationwide build
```

中继和管理台测试可在仓库根目录运行。

```bash
python -m unittest discover -s Nationwide/relay -v
```

## 开源协议

本项目的原创代码采用 [Apache License 2.0](LICENSE)。设备目录中已有代码的版权声明和许可证继续适用，字库资源遵循其附带的 [SIL Open Font License](Nationwide/firmware/network_font.OFL.txt)。其他第三方组件按各自许可证使用。

部署配置使用独立运行的 EMQX 开源版 `5.8.8`，其许可证为 Apache License 2.0。EMQX 从 `5.9.0` 起改用 Business Source License 1.1，升级前请核对目标版本的许可条件。详见 [EMQX 许可说明](https://www.emqx.com/en/content/license-faq)。
