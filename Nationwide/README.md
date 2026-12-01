# 全国对讲

AI Passport 和 SenseCAP Watcher 可以连接同一个公网中继。EMQX 通过明文 MQTT 控制设备登记和话权，独立中继通过明文 UDP 转发现有的 16 kHz、20 ms ADPCM 语音帧。设备拿到 IP 后，还需要收到中继的 MQTT 应答和 UDP 探活应答才能使用全国对讲。

使用一台带公网 IPv4 的服务器。设备主动连接服务器，两端路由器无需做端口映射。新版设备按服务器分配的设备组进入公网房间，每间房同一时间允许一台设备发言。近距频道可以单独设置。

## 启动服务器

在 Linux 服务器上安装 Docker、Docker Compose 和 Python 3。把仓库中的 `Nationwide` 目录放到服务器，然后在该目录运行：

```sh
python3 provision.py passport01:home watcher01:home
docker compose up -d --build
docker compose logs -f emqx relay
```

`runtime/users.csv` 有两台设备的 MQTT 用户名和随机密码。保管 `runtime` 目录。EMQX 首次启动从 CSV 导入账号，运行后可通过 Dashboard 管理账号。新增设备还需在 `runtime/devices.json` 中设置所属组，再重启中继以加载。

Compose 等待 EMQX 的本机状态接口通过健康检查后再启动中继。中继在 MQTT 已连接但上行订阅尚未成功时每秒重试，避免 EMQX 初次启动或重启时授权规则尚未就绪导致语音链路一直不可用。

Compose 默认将服务端口绑定在服务器本机。确认本机启动正常后，将下面两行写入 `.env`，重新执行 `docker compose up -d`，并在服务器防火墙与云主机安全组开放 `1883/tcp`、`40100/udp`。

```dotenv
TALKER_MQTT_BIND=0.0.0.0
TALKER_UDP_BIND=0.0.0.0
```

Dashboard 保持绑定本机 `18083/tcp`。可通过 SSH 转发访问，查看两台设备的 MQTT 连接和账号。MQTT 用户名、密码、UDP 会话令牌与语音都在网络上明文传输，此版本适合受控联调。

## 两台设备的固件

| 设备 | 目标 | 构建环境 | 应用镜像 |
| --- | --- | --- | --- |
| AI Passport | ESP32-C3 | ESP-IDF 6.1.1 | `build/passport_walkie.bin` |
| SenseCAP Watcher | ESP32-S3 | ESP-IDF 5.5.3 | `build/watcher_walkie.bin` |

在对应版本的 ESP-IDF 环境中进入 `FoloToy` 或 `SenseWatcher`。在 `Nationwide walkie-talkie` 菜单填写 MQTT 和 UDP 服务器地址，以及各设备自己的 MQTT 账号和密码。两个服务器地址通常填相同的公网 IPv4 或域名。默认端口为 MQTT 1883 和 UDP 40100。首次使用在设备上选择「手机配网」。

```sh
idf.py -D SDKCONFIG=sdkconfig.nationwide menuconfig
idf.py -D SDKCONFIG=sdkconfig.nationwide build
```

AI Passport 第一次构建需要通过 Espressif Component Registry 下载 ESP-MQTT。使用各自设备目录的烧录脚本，将 `--image` 指向本次构建生成的应用镜像。设备配置和固件含专属 MQTT 凭据，需保存在本机。 [AI Passport 烧录说明](../FoloToy/README.md) · [Watcher 烧录说明](../SenseWatcher/README.md)

## 手机配网和复位

双击对讲键打开设置。FoloToy 用上下键移动，Watcher 用旋钮移动，短按确认。在「手机配网」中，手机连到屏幕上的 `TALKER-xxxxxx` 热点，输入屏幕上的临时密码，再打开 `http://192.168.4.1`。填入家用 2.4 GHz Wi-Fi 或兼容热点的名称和密码。提交后看设备屏幕的结果，切换射频信道可能使手机退出配网页。

设备取得 IP 后保存新配置。连接失败时会恢复临时热点，原配置保留。配网限时 3 分钟，可用设备按键取消。中继不可达时已验证的 Wi-Fi 仍可保存。固件的可选 Wi-Fi 配置用于迁移，没有保存过 Wi-Fi 设置的设备可用它首次上线。

「恢复出厂设置」先显示确认界面，默认选择「取消」。确认会清除应用的 Wi-Fi、近距频道和音频设置，随后重启到近距 1／1。设备身份、中继账户、固件和工厂数据保留。复位途中掉电后，系统会在下次开机继续复位。

## 上线和回退

开机先启用近距 1／1，有保存的 Wi-Fi 时再尝试远程。Wi-Fi 图标表示已连接并取得 IP，按信号强度显示档位。「中继」标识在 MQTT 登记和 UDP 检查通过后显示。对端未就绪时，屏幕会单独提示。中继授予话权后才播放本机开口提示音和发送语音。

Wi-Fi、MQTT 应答或 UDP 探活失效后，设备回到近距 1／1。仅一台失联时，另一台可选择「切换近距」。两端在射频覆盖范围内、使用相同的无线信道与对讲频道即可通话。用「调用近距偏好」恢复原有设置，或从无线频道菜单选择自动重新搜台。

ESP32 使用同一块 2.4 GHz 射频进行 Wi-Fi 和 ESP-NOW。空闲时短暂探测公网，探测成功后回到近距频道并弹出「远程对讲已恢复」。确认会重新检查 MQTT 和 UDP，留在近距则继续等待用户操作。探测期间可能短暂漏听，按下 PTT 会优先退出探测。中断后松键再按，以开始新发言。

| 验收场景 | 预期结果 |
| --- | --- |
| 两台设备分别接入 Wi-Fi 和手机热点 | 依次双向按键通话，Dashboard 可看到两个设备账号 |
| 两台设备同时试图发言 | 同一房间只转发获准设备的语音，松键后对端可发言 |
| 关闭 Wi-Fi 或热点 | 两台近距离设备恢复 ESP-NOW 并可双向通话 |
| Wi-Fi 保持连接，停止中继或分别阻断 MQTT、UDP | 两台近距离设备恢复 ESP-NOW 并可双向通话 |
| 恢复服务和网络 | 设备空闲后提示确认。双方确认上线后再次双向通话 |
| 两台设置不同近距频道 | 同组的两台仍能远程通话，切到近距后须对齐频道 |

## 协议

MQTT 使用每台设备的 `talker/v1/<设备账号>/up` 和 `talker/v1/<设备账号>/down` 两个主题。设备发布到自己的 `up`，订阅自己的 `down`。ACL 只允许中继跨设备订阅和下发。消息均无保留。

MQTT 帧头是 `[版本:1][类型:1][房间字段:1][连接随机数:8]`。主题路径兼容旧 ACL。新版协议版本为 2，房间字段固定为 1，中继用已认证设备的配置确定设备组。

| 控制消息 | 类型 | 后缀 |
| --- | --- | --- |
| HELLO / WELCOME | 1 / 2 | 本机可收听标志 1 字节 / UDP 令牌 16 字节、对端可收听标志 1 字节 |
| REQUEST / RELEASE | 3 / 4 | 按键 ID / 按键 ID、最后已发帧号 |
| GRANT / BUSY | 5 / 6 | 按键 ID、发言 ID / 按键 ID |
| OFFLINE / UNREADY | 7 / 8 | 空 / 按键 ID |
| START / END | 9 / 10 | 发言 ID / 发言 ID、最后帧号 |

控制字段里的按键 ID、发言 ID 和帧号均为 32 位大端数，`0xffffffff` 表示没有发送任何语音帧。HELLO/WELCOME 使用 QoS 0，其他控制消息使用 QoS 1。

UDP 帧头是 `[TK:2][版本:1][类型:1][令牌:16]`。登记包类型 1，后缀为 `[探测序号:4][上次下行挑战:4]`。ACK 类型 2，后缀为 `[收到的探测序号:4][新挑战:4]`。回程会在收到当前源地址对挑战的确认后生效。语音包类型 3，后缀为 `[发言 ID:4][帧号:4][ADPCM:167]`。每次发言从帧号 0 开始。中继收到 RELEASE 后保留 160 ms 尾帧窗口。新发言可提前结束旧发言的窗口。

新版中继同时支持版本 1。旧设备按原协议在近距频道 1 时可与同组的新版设备远程联调。旧设备的 UDP 可达性沿用旧版的探测判定。新版客户端在旧中继未响应版本 2 登记时会退回版本 1。先升级中继，再逐台烧录，分阶段验证。

## 模拟对端

在 `Nationwide` 目录执行以下命令。模拟设备应使用单独的 EMQX 账号，并在中继设备表里加入待测组，以免顶掉真机的 MQTT 连接。

```sh
python -m pip install -r relay/requirements.txt
python simulate.py --host BROKER --device testpeer01 --send tone --receive received.wav --seconds 90
```

命令提示输入测试账号密码。内置 `tone` 提供 2 秒固定样音，`--send sample.wav` 接受 16 kHz、16 位单声道 PCM WAV。用任意音频播放器打开 `received.wav` 可回放收听结果。用 `--probe-only` 模拟只探测恢复的设备，用 `--no-udp-echo` 保持 MQTT 登录并模拟 UDP 回程未确认。

运行 `python -m unittest discover -s relay -v` 检查房间、话权、回程、尾帧、新旧固件互通和 32 位帧号。
