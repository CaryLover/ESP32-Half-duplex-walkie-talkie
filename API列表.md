# API 列表

## Windows 客户端远距

Windows 端使用现有的全国对讲 v2 协议。MQTT 主题为 `talker/v1/{device}/up` 和 `talker/v1/{device}/down`，设备 ID、Client ID 和 MQTT 用户名一致。远距房间字段固定为 `1`，中继按管理台群组路由。UDP 包用于回程探测和语音转发。字段和状态转换见 [全国对讲协议](Nationwide/README.md#协议)。

客户端通过 `Remote.state` 读取 `RadioState(phase, detail)`。连接阶段返回 `connecting`，就绪后根据群组对端返回 `ready` 或 `alone`。按键申请、获准发射和接收语音分别使用 `requesting`、`tx` 和 `rx`，拒绝或超时通过 `notice` 说明原因。`Remote.status` 提供同一状态的文字说明。空格键按下和松开的指示由本地输入驱动。

客户端的 `read_settings()` 和 `save_settings(settings)` 读写当前 Windows 用户的本机登录资料。成功完成中继与语音链路登记后保存，启动时读取并发起连接。设置面板的开合由用户操作控制。

Windows 本地接口 `Preferences.load()` 和 `Preferences.save()` 读写当前用户的主题、播放设备、麦克风、播放音量和输入增益。`devices("input" | "output")` 将该方向的设备名称映射到可用音频后端的当前索引列表。设备偏好保存名称，空字符串使用系统默认设备。播放和采集使用 16 kHz 单声道 PCM，试麦电平的计算在本机完成。

`Preferences.ptt_sounds` 控制本机 PTT 提示音，默认值为 `true`，旧版设置缺少该字段时沿用默认值。提示音在实际发射开始和结束时进入本机播放流，使用当前播放音量。中继协议与语音编码格式沿用原值。

## 管理台

现有管理台用途和部署方式见 [设备与群组管理台](Nationwide/README.md#设备与群组管理台)。

## 固件对讲模式

`nationwide::OnlineSelected()` 返回当前是否选择远距，包含等待连接和远距已就绪。连接失败回退或选择近距时返回 `false`。`nationwide::RelayConnected()` 表示远距链路已就绪，用于显示绿色中继图标。
