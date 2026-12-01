# K30 Pro (lmi) iOS 一键刷机工具

面向 **Redmi K30 Pro (`lmi`)** 的桌面端 Windows 一键刷机与局域网文件服务工具，支持：

1. **RAM 临时刷 — 纯内存零写入模式 (`oem run 61`)**
   - `system.apfs` (`md0`) 与 `preview-cam5-open.xnup` (`md1`) 全程运行在内存中。
   - **不改写 `darwin` / `recovery` / `boot` 分区**，关机或重启自动回到原厂 Android。
2. **RAM 临时刷 — 快速调试模式 (`oem run 64`)**
   - 复用 UFS `darwin` 分区系统，仅通过 USB 推送 `cam-open.apfs` + `preview-cam5-open.xnup`（数秒级）。
3. **储存长期刷 — 离线双系统写入**
   - 自动检测机型 (`lmi`)、Bootloader 解锁状态与 `darwin` 分区就绪情况。
   - 刷写前自动通过 `adb shell su` 备份 `boot` / `recovery` / `dtbo` 到 `backups/`。
   - 使用 `boot-lmi-cam.img` 执行 `oem write-darwin` (`system.apfs`) 与 `oem write-boot` (`cam-open.apfs` + `preview-cam5-open.xnup`)，并将 `boot-lmi-ios-offline.img` **仅刷入 `recovery` 分区**（不动 Android `boot` 与 `dtbo`）。
   - 支持单独 **仅更新启动载荷 (`oem write-boot`)** 与安装 `ksu-hakios-switch.zip`。
4. **还原原厂 Recovery**
   - 从 `backups/latest/recovery.img` 或默认备份路径恢复原厂 Recovery。
5. **一键局域网文件服务**
   - 内置多线程 HTTP 服务（支持 `HTTP 206` 断点续传、UTF-8 中文文件名、手机端暗色检索页面、`.ipa`/`.deb` 标识与手机反向上传至 `_uploads/`）。
6. **实时刷机日志与 iOS 调试**
   - 底部常驻彩色实时日志面板，同步保存至 `logs/`。
   - 支持 `oem log`、`oem screenshot` 抓屏查看与保存 PNG、`oem stop` 安全回退与重启。

## 目录结构

- `app.py`：GUI 主入口
- `core/tool_paths.py`：ADB/Fastboot/镜像自动发现与 `config.json` 配置持久化
- `core/lan_server.py`：局域网 HTTP 文件与上传服务
- `core/device_ops.py`：实时命令执行、设备检测、刷机工作流与截图解码
- `ui/main_window.py`：桌面图形界面
- `启动刷机工具.bat`：一键启动脚本
- `build_exe.bat`：PyInstaller 单文件打包脚本
- `tests/test_flasher.py`：离线自动化测试套件

## 快速启动

双击 `启动刷机工具.bat`，或运行：

```bat
python app.py
```
