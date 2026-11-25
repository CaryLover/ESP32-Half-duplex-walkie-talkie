# SenseCAP Watcher 烧录

以下步骤适用于已经具有本项目所用 OTA 分区布局的 **ESP32-S3、32 MB Flash** Watcher。所需文件是本目录的 `watcher_walkie.bin` 和 `flash_watcher.py`。

1. 用 USB 数据线连接 Watcher **底部 USB 口**。关闭占用串口的终端或监视器。
2. 在 PowerShell 中进入本目录，使用 Python 3.13 和 esptool 4.13.0。已有 ESP-IDF 5.5 Python 环境时，可直接把 `$flashPython` 设为该环境的 `python.exe` 路径，跳过下面的安装。

   ```powershell
   $flashEnv = Join-Path $env:TEMP 'watcher-flash-env'
   python -m venv $flashEnv
   $flashPython = Join-Path $flashEnv 'Scripts\python.exe'
   & $flashPython -m pip install 'esptool==4.13.0'
   ```

3. 查询串口并烧录。将 `COM14` 替换成拔插 Watcher 时出现的编程串口。

   ```powershell
   & $flashPython -m serial.tools.list_ports -v
   & $flashPython .\flash_watcher.py --port COM14 --image .\watcher_walkie.bin
   ```

脚本核对镜像、分区表和 OTA 槽，备份工厂数据和本次覆盖的应用范围，再写入当前应用槽并重启设备。完成时会显示 `Verified application write`，或提示该镜像已在当前槽内。请将 `watcher-backup-*` 留在本机。
