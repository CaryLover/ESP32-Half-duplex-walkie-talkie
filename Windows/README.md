# Windows 远距对讲客户端

客户端通过公网中继与对讲机通信，使用 Windows 默认麦克风和扬声器。在窗口内按住空格发言，松开空格收听。切换到其他窗口会结束当前发言。

## 启动

双击打包好的 `Talker.exe`。从源码运行时，在仓库根目录使用带 Tk 的 Windows Python 执行下列命令。

```powershell
python -m venv Windows\.venv
.\Windows\.venv\Scripts\python.exe -m pip install -r Windows\requirements.txt
.\Windows\.venv\Scripts\python.exe Windows\talker.py
```

客户端在连接时使用系统默认音频设备。需要换麦克风或扬声器时，断开连接，在 Windows「设置 → 系统 → 声音」更改默认设备，再连接。

## 远距

1. 在现有管理台为 Windows 单独登记一个设备 ID，设置 MQTT 密码，将其加入要通话的 ESP32 设备所在群组。每台设备使用自己的账号。
2. 让对讲机进入远距模式。在电脑端填写中继地址、端口、设备 ID 和密码，再点击「连接」。默认使用 `mqtt.liqihr.com`、MQTT `1883/tcp` 和语音 `40100/udp`。密码只保留在当前应用会话中。
3. 等待客户端显示远距就绪。按住空格，看到「正在发射」再说话。松开后，用 ESP32 对讲机向电脑回话。

## 打包

在已经安装客户端依赖的 Python 环境中执行下列命令。生成文件为 `Windows/dist/Talker.exe`。

```powershell
python -m pip install pyinstaller==6.22.3
powershell -ExecutionPolicy Bypass -File Windows\build.ps1
```

[协议和接口](../API列表.md)
