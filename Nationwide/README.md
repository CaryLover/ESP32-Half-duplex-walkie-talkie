# 全国对讲

AI Passport 和 SenseCAP Watcher 可以连接同一个公网中继。EMQX 通过明文 MQTT 控制设备登记和话权，独立中继通过明文 UDP 转发现有的 16 kHz、20 ms ADPCM 语音帧。设备拿到 IP 后，还需要收到中继的 MQTT 应答和 UDP 探活应答才能使用全国对讲。

使用一台带公网 IPv4 的服务器。设备主动连接服务器，两端路由器无需做端口映射。新版设备按服务器分配的设备组进入公网房间，每间房同一时间允许一台设备发言。近距频道可以单独设置。

## 启动服务器

在 Linux 服务器上安装 Docker、Docker Compose 2.24 或更新版和 Python 3。把仓库中的 `Nationwide` 目录放到服务器。全新实例首次运行以下命令。

```sh
python3 provision.py passport01:home watcher01:home
sudo install -d -m 0700 -o 65534 -g 65534 runtime/state
docker compose -f compose.yaml -f compose.bootstrap.yaml up -d --wait emqx
docker compose up -d --build
docker compose logs -f emqx relay
```

`runtime/users.csv` 有初始设备的 MQTT 用户名和随机密码，请妥善保管。`compose.bootstrap.yaml` 仅用于初始化空的 EMQX 数据卷。常规启动使用空 CSV，避免已停用或删除的初始账号在 EMQX 重启时重新导入。设备和 MQTT 账号分别保存在 `runtime/state/devices.sqlite3` 和 `emqx-data` 卷中。

升级现有实例时保留 `runtime`、Compose 项目名、EMQX 节点名与数据卷，先备份并确认 Dashboard 中能查看原设备及 `_relay` 账号。创建 `runtime/state` 后执行常规 `docker compose up -d --build`。这次升级会重建中继和 EMQX 容器，设备会短暂重连。中继首次启动时会事务性导入 `runtime/devices.json`。导入成功后的重启不会覆盖管理台改动。运行中的新增、停用及切组由中继在下一轮配置更新中读取，通常在 0.5 秒内生效。已在网络中传输的旧语音包仍可能到达。

Compose 等待 EMQX 的本机状态接口通过健康检查后再启动中继。中继在 MQTT 已连接但上行订阅尚未成功时每秒重试，避免 EMQX 初次启动或重启时授权规则尚未就绪导致语音链路一直不可用。

Compose 默认将服务端口绑定在服务器本机。确认本机启动正常后，将下面两行写入 `.env`，重新执行 `docker compose up -d`，并在服务器防火墙与云主机安全组开放 `1883/tcp`、`40100/udp`。

```dotenv
TALKER_MQTT_BIND=0.0.0.0
TALKER_UDP_BIND=0.0.0.0
```

Dashboard 保持绑定本机 `18083/tcp`。可通过 SSH 转发访问，查看两台设备的 MQTT 连接和账号。MQTT 用户名、密码、UDP 会话令牌与语音都在网络上明文传输，此版本适合受控联调。

## 设备与群组管理台

1. 在 EMQX Dashboard 的「系统 → API 密钥」中创建管理 API 密钥，并保留密钥和 Secret。管理台使用此密钥管理内置认证用户和 MQTT 连接。设备日常管理应从管理台发起，避免只更新 EMQX 一侧。
2. 运行 `python3 relay/admin.py --hash-password`，设置 6 至 256 个字符的初始密码。把输出的 `TALKER_ADMIN_PASSWORD_HASH` 一整行（含单引号）写到权限为 `0600` 的 `runtime/admin.env`。同一文件另写入 `TALKER_ADMIN_USER=admin`（可自定）、`TALKER_EMQX_KEY` 和 `TALKER_EMQX_SECRET`。
3. 运行 `docker compose --profile admin up -d --build`。默认通过 SSH 转发访问。在客户端执行 `ssh -N -L 18084:127.0.0.1:18084 china-vps`，浏览器打开 [本机管理台](http://127.0.0.1:18084/) 并使用第 2 步设置的密码登录。

登录后，点击右上角的「修改密码」，输入当前密码及两次新密码。保存后，请使用新密码重新登录。管理台将密码哈希保存在 SQLite 中，重启后继续使用新密码。数据库有该管理员的密码哈希时，会优先使用它登录。

### 用 Nginx 开放公网 HTTPS

以下示例使用 `mqtt.liqihr.com`。先确认所用域名指向 VPS，且 VPS 上有该域名的有效 TLS 证书。更换域名时，`runtime/admin.env`、Nginx 的 `server_name` 和证书须使用同一域名。

1. 在现有 `.env` 里添加或更新 `TALKER_ADMIN_LOCAL_PORT=18085`。在现有 `runtime/admin.env` 里添加或更新 `TALKER_ADMIN_PUBLIC_HOST=mqtt.liqihr.com` 和 `TALKER_ADMIN_PUBLIC_PORT=443`。
2. 在部署目录执行 `docker compose --profile admin up -d --build --no-deps admin`，将管理台后端映射到本机 `127.0.0.1:18085`。
3. 检查 [Nginx 配置](deploy/nginx-admin.conf) 的证书路径，将文件安装到 Nginx 读取的 `conf.d` 目录后执行 `sudo nginx -t && sudo systemctl reload nginx`。
4. 在云防火墙或安全组和已启用的系统防火墙中放通入站 `443/tcp`，再用外网浏览器访问 [HTTPS 管理台](https://mqtt.liqihr.com/)。如需继续用 SSH 转发，目标端口改为 `18085`。

继续使用旧版公网 `18084` 时，保留现有 Nginx 站点配置；若从新模板重新安装，将 `listen 443 ssl;` 改回 `listen 18084 ssl;`。将 `TALKER_ADMIN_PUBLIC_PORT` 保持未设置（默认 `18084`）或显式设为 `18084`，浏览器仍使用带 `:18084` 的 HTTPS 地址。本机后端和容器端口不变。

先创建群组，再登记设备。同一条记录的设备 ID、Client ID 和 MQTT 用户名相同。「MQTT 连接」来自 EMQX，「语音状态」来自中继的房间会话及 UDP 探活。停用会移除账号并断开 MQTT，重新启用时需输入一个 MQTT 密码。密码重置后，把新密码写入设备接入配置。审核记录可用 `docker compose logs admin` 查看。

遇到「待处理」时，打开该设备的「处理」按钮查看原因并重试。若新建或启用请求超时，且 EMQX 现在已存在同名账号，管理台将保留待处理状态。请在 EMQX Dashboard 核对归属。经确认是本次操作产生的账号时，可先在 Dashboard 移除它，再回管理台重试。如果是既有账号，保留该账号并使用其他设备 ID。数据库迁移和日常操作均不会在列表或管理日志中写入密码。

### 备份与回退

定期同时备份 EMQX 数据和 SQLite。运行中的 SQLite 可用在线备份 API 生成一致快照，例如 `sudo python3 -c 'import sqlite3; s=sqlite3.connect("runtime/state/devices.sqlite3"); d=sqlite3.connect("runtime/devices.backup.sqlite3"); s.backup(d); d.close(); s.close()'`。恢复前停止 `admin` 和 `relay`；用同一个备份 API 将快照复制回 `runtime/state/devices.sqlite3` 并保留 UID/GID `65534` 的访问权限。配套恢复对应的 EMQX 数据卷后再次启动。如果中继升级受阻，可将旧中继接回原 JSON 和现有 EMQX 数据卷。回退前核对 JSON 的设备及分组与当前账号状态。常规启动继续使用空 CSV，防止恢复已停用的旧认证账号。

## 两台设备的固件

| 设备 | 目标 | 构建环境 | 应用镜像 |
| --- | --- | --- | --- |
| AI Passport | ESP32-C3 | ESP-IDF 6.1.1 | `build/passport_walkie.bin` |
| SenseCAP Watcher | ESP32-S3 | ESP-IDF 5.5.3 | `build/watcher_walkie.bin` |

在对应版本的 ESP-IDF 环境中进入 `FoloToy` 或 `SenseWatcher`。首次使用时在设备上设置 Wi-Fi 和远程对讲。`Nationwide walkie-talkie` 构建配置可以提供初始参数，以兼容已有部署。

```sh
idf.py -D SDKCONFIG=sdkconfig.nationwide build
```

AI Passport 第一次构建需要通过 Espressif Component Registry 下载 ESP-MQTT。使用各自设备目录的烧录脚本，将 `--image` 指向本次构建生成的应用镜像。预填过初始凭据的固件需保存在本机。 [AI Passport 烧录说明](../FoloToy/README.md) · [Watcher 烧录说明](../SenseWatcher/README.md)

## 远程对讲、配网与复位

双击对讲键打开设置。FoloToy 用上下键移动，Watcher 转动旋钮移动，短按对讲键选择。选择「WIFI设置」或「远程对讲 → 手机配置」开启热点。

手机连接屏幕上的 `TALKER-xxxxxx` 热点，密码固定为 `88888888`。在手机浏览器打开 [http://192.168.4.1](http://192.168.4.1)，在同一页面填写 2.4 GHz Wi-Fi 和远程对讲参数。

中继地址默认 `mqtt.liqihr.com`，DNS 默认 `114.114.114.114`，默认注册端口为 MQTT `1883`，默认语音端口为 UDP `40100`。MQTT 用户名使用管理台为本机登记的账号。页面会填写已保存的非密码字段，Wi-Fi 名称或 MQTT 用户名不变时，密码留空可沿用原值。设备上的「远程对讲」可查看已保存的值，较长的中继地址会横向滚动。

提交后设备关闭热点。修改的 Wi-Fi 取得 IP 后，设备保存设置并重启。Wi-Fi 连接失败时保留原设置，并重新开启同名热点，手机可重新连接后重试。热点在 3 分钟后关闭，也可从设备菜单取消。

「恢复出厂设置」先显示确认界面，默认选择「取消」。确认会清除应用的 Wi-Fi、近距频道和音频设置，随后重启到近距 1／1。设备身份、中继账户、固件和工厂数据保留。复位途中掉电后，系统会在下次开机继续复位。

## 上线和回退

开机先启用近距 1／1，有保存的 Wi-Fi 和中继参数时再尝试远程。Wi-Fi 取得 IP 后显示 Wi-Fi 图标，按信号强度显示档位。Wi-Fi 已连上、正在检查中继时，只显示 Wi-Fi 图标。MQTT 登记和 UDP 检查通过后，才额外显示绿色中继器图标。对端未就绪时，屏幕会单独提示。中继授予话权后才播放本机开口提示音和发送语音。

「对讲模式」右侧显示当前选择的近距或远距。选中后短按进入调整，FoloToy 用上下键选择，Watcher 转动旋钮选择，再短按确认。确认后返回设置主菜单，光标停在「对讲模式」。选远距后，菜单显示「远距」和「远距连接中」。中继登记和语音探活通过后，绿色中继图标亮起。如果连接失败，菜单恢复显示「近距」，并提示「远距连接失败」。缺少远距配置时，确认会留在编辑页并提示检查配置。选近距会回到射频信道 1、对讲频道 1，方便两台设备快速对齐。

启动时无 Wi-Fi、远距连接失败，或远距通话中 Wi-Fi、MQTT、UDP 链路失效时，设备使用近距射频 01、对讲 01。两端在射频覆盖范围内、使用相同的射频信道与对讲频道即可通话。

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

在 `Nationwide` 目录执行以下命令。请先在管理台为模拟设备创建专用账号，并将其加入待测组，以免顶掉真机的 MQTT 连接。

```sh
python -m pip install -r relay/requirements.txt
python simulate.py --host BROKER --device testpeer01 --send tone --receive received.wav --seconds 90
```

命令提示输入测试账号密码。内置 `tone` 提供 2 秒固定样音，`--send sample.wav` 接受 16 kHz、16 位单声道 PCM WAV。用任意音频播放器打开 `received.wav` 可回放收听结果。用 `--probe-only` 模拟只探测恢复的设备，用 `--no-udp-echo` 保持 MQTT 登录并模拟 UDP 回程未确认。

运行 `python -m unittest discover -s relay -v` 检查话权、回程、尾帧、新旧协议互通、SQLite 迁移及管理台的认证和 EMQX 失败处理。管理台测试使用模拟 EMQX 响应。
