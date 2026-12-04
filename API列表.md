# API 列表

## Windows 客户端远距

Windows 端使用现有的全国对讲 v2 协议。MQTT 主题为 `talker/v1/{device}/up` 和 `talker/v1/{device}/down`，设备 ID、Client ID 和 MQTT 用户名一致。远距房间字段固定为 `1`，中继按管理台群组路由。UDP 包用于回程探测和语音转发。字段和状态转换见 [全国对讲协议](Nationwide/README.md#协议)。

## 管理台

现有管理台用途和部署方式见 [设备与群组管理台](Nationwide/README.md#设备与群组管理台)。

## 固件对讲模式

`nationwide::OnlineSelected()` 返回当前是否选择远距，包含等待连接和远距已就绪。连接失败回退或选择近距时返回 `false`。`nationwide::RelayConnected()` 表示远距链路已就绪，用于显示绿色中继图标。
