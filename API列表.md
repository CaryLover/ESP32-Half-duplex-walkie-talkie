# API 列表

## 固件对讲模式

`nationwide::OnlineSelected()` 返回当前是否选择远距，包含等待连接和远距已就绪。连接失败回退或选择近距时返回 `false`。`nationwide::RelayConnected()` 表示远距链路已就绪，用于显示绿色中继图标。
