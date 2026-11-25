# FoloToy AI Passport 烧录

以下步骤适用于 **ESP32-C3、8 MB Flash** 且分区表与 AI Passport Cyber Firmware v1.0.0 一致的设备。所需文件是本目录的 `passport_walkie.bin` 和 `flash_passport.py`。

1. 用 USB 数据线连接 FoloToy。关闭占用串口的终端或监视器。
2. 在 PowerShell 中进入本目录，准备 esptool 5.6 或之后的 5.x 版本。已有 ESP-IDF 6.1.1 Python 环境时，可直接把 `$flashPython` 设为该环境的 `python.exe` 路径，跳过下面的安装。

   ```powershell
   $flashEnv = Join-Path $env:TEMP 'passport-flash-env'
   python -m venv $flashEnv
   $flashPython = Join-Path $flashEnv 'Scripts\python.exe'
   & $flashPython -m pip install 'esptool>=5.6,<6'
   ```

3. 查询串口并烧录。将 `COM9` 替换成 FoloToy 的 USB Serial/JTAG 串口。

   ```powershell
   & $flashPython -m serial.tools.list_ports -v
   & $flashPython .\flash_passport.py --port COM9 --image .\passport_walkie.bin
   ```

脚本核对镜像、芯片、分区表和 OTA 槽，先在 `backups` 下保存原应用槽，再写入新镜像并重启。完成时会显示 `Verified application write`，或提示该镜像已在当前槽内。

如果需要恢复，复制脚本输出的原备份路径。保留原始备份文件名，替换以下示例路径和串口。

```powershell
& $flashPython .\flash_passport.py --port COM9 --restore .\backups\日期目录\ota_0-before-0x20000.bin
```
