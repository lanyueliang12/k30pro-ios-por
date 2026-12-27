# K30 Pro (lmi) iOS 一键刷机工具

面向 **Redmi K30 Pro (`lmi`)** 的桌面端 Windows 一键刷机与局域网文件服务工具，支持：

1. **RAM 临时刷 — 纯内存零写入模式 (`oem run 61`)**
   - `system.apfs` (`md0`) 与 `preview-cam5-open.xnup` (`md1`) 全程运行在内存中。
   - **不改写 `darwin` / `recovery` / `boot` 分区**，关机或重启自动回到原厂 Android。
   - 自 2026-12-27：`system.apfs` 追加最新 `bin/sapd`、`bin/sapd-home`（CoreFP）与 `metallibs`，`sapd_runner` 启动时从 `md0` 读取并安装到 `/private/var/redwood-sapd`；`preview-cam5-open.xnup` 的 ramdisk 增加指向 `/private/var/redwood-sapd`、`/private/var/redwood-metallibs` 的符号链接与 `mtpprobe` plist，保持 64,041,576 B（受 loader 63 MiB 单次下载上限约束）。启动前自动 `oem set-time` 对时。纯内存 `/private/var` 每次全新，仍须在本次会话里手动连接一次 Wi-Fi。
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
6. **App Store 零虚拟机 FairPlay + 免费应用免密下载 + 路线 A 自动续期（2026-12-27 更新）**
   - 内置 `/dev/hakios_fp` + `redwood_fpdec` 零 VM 解密挂载、`lmi_anisetted` + `hakios_sapd` 认证桥接、未购买免费应用 `STDQ` 自动领票与 `DownloadDispatch` 下载、路线 A 端上自动刷新 Configurator 令牌与原生 6 位 2FA 弹窗（`/v1/store/refresh` + `/v1/store/2fa_poll` + `/v1/store/fail` HTTP 503 防死锁）。
   - 已包含 **QQ & 微信公众号闪退修复**（`liblmi-stealth.dylib`：per-class Metal swizzle、`MPSImage.framework` 60 类 no-op、`QuartzCore`/`CoreImage` metallib 回退）。
   - 已包含 **性能与伪装调优**：内核 `GPU_PUSH_AGAIN_MS=250 / gWrapAgainMs=500`（周期 cache flush **-88%**、单次 `submit()` **-79%**）、禁用 `com.apple.suggestd` 崩溃循环、**仅对第三方 App 伪装 6 核（2P+4E）**（系统进程与 `_COMM_PAGE_*` 保持真实 7 核不越界）。
   - 镜像保持**零私人凭据**干净分发：在 **「高级与维护」→「导入 Store 凭证 (ctx.json)」** 中导入个人 `ctx.json` 转换为 `cfg_store_ctx.plist`（或放入 `store_creds.plist` 供端上自动续期），通过局域网下载到手机或 MTP 放入「文件 → 我的 iPhone」即可生效。
   - **新账号提示**：全新注册、从未激活 iTunes Store 的 Apple ID 首次登录会触发 `ft=5001`（「检查」页可能白屏），需先在任意正常苹果设备或 Windows 微软商店版 iTunes / Apple Music 中登录一次完成「检查」并同意条款。
   - 完整脱敏源码、内核补丁 diff 与端到端复刻说明见 `docs/appstore-fairplay/README.md`。
    - 已包含 **储存空间显示修复（2026-12-28）**：Preferences 的 `libredwood-tweaks.dylib` 修复 `STStorageApp` 可见性，并绕过 `updateAppsWithPrevious:usageBundles:skipAppRecordBlock:` 对被注册为 `System + 不可删` 的第三方 App 记录的跳过，使微信、QQ、B站等重新归入「App」分类；离线内核 `0xc0284a20` 返回 `ENOTSUP`，让 `getattrlistbulk` 走真实大小统计。
7. **实时刷机日志与 iOS 调试**
   - 底部常驻彩色实时日志面板，同步保存至 `logs/`。
   - 临时刷（`oem run 61` / 快速调试 `oem run 64`）和永久刷（一键刷机 / 仅更新系统文件）启动 iOS 后，会在 iOS USB 串口出现时立即打开并**实时抓取 120 秒开机日志**再停止，保存为 `logs\usb_serial_boot_*.log` 并追加到 `usb_serial_timeline_*.log`，方便排查启动问题。
   - iOS 独立空间可选：24 / 32 / 48 / 64（推荐）/ 96 / 128 / 192 / 256 GB；若所选容量放不下现有安卓数据，会自动降到能放下的最大档位。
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
