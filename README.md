# HakiOS on Redmi K30 Pro / Zoom (`lmi` / `lmipro`) — 移植修改与工具集

> 基于 [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel)（`xnu-8796.121.2`）在 **Redmi K30 Pro / 变焦版（`lmi` / `lmipro`，骁龙 865 SM8250 / Kona，Adreno 650，2400×1080 OLED）** 上的真机移植记录、内核/用户态源码补丁、无损分区方案与 Windows 刷机工具。
>
> **合规声明**：本仓库**仅包含自研代码、开源补丁、构建脚本与工程文档**。不包含任何 Apple iOS 系统镜像（`system.apfs` / IPSW）、`dyld_shared_cache`、高通/小米闭源固件（`fw-gpu`、`fw-wifi`、`fw-bluetooth`、`fw-audio`）、第三方 `.ipa` 或实机个人分区备份。iOS 系统文件与设备固件均需由使用者从 Apple 官方固件及本人设备自行提取。

---

## 一、实机功能与修改总览

以下改动均基于 `lmi` / `lmipro`（MIUI / Android 底座）在真机上定位与修复，按模块划分：

### 1. 显示、GPU 与亮度
- **Adreno 650 硬件渲染**：GPU 22 步完整启动，配合 Mesa Freedreno（`FD650`）完成硬件合成；移除会阻塞渲染队列的 `glwait=0`，恢复流畅预览与桌面动画。
- **Command-Mode 显示撕裂/错位修复**（`bsd/dev/hakios.display.c`、`iokit/Kernel/MiniIOMobileFramebuffer.cpp`）：
  - 默认启用 `fb_scan=1` 与 `10,368,000` 字节 staging buffer，利用 `VM_WIMG_WCOMB`（`0x6`）映射面板物理帧缓冲别名 `fPanelAlias`；
  - 新增独立 `copier` 线程并在 TE 空闲窗口（扩宽至 TE 前 `350 us`）整帧写入，解决滑动错位与撕裂。
- **OLED 息屏省电**：在 `hakios.display.c` 实现面板 `DCS 0x28` / `0x29` 熄屏控制与 200 ms 空闲 VSync 降频。
- **亮度调节与防软重启修复**：
  - 内核侧通过 `iokit/Kernel/hakios.backlight.cpp`（`AppleARMBacklight`）对接 `hakios_display_brightness()` 发送面板 DCS 调光命令；
  - 用户态 `userland/src/inject.c` 新增 `brightness_dictionary_fix()`，hook `-[CBDisplayModuleiOS copyPropertyForKey:]` 将 `"DisplayBrightness"` 标量包装为含 `"Brightness"` / `"Nits"` / `"NitsPhysical"` 的字典，修复拖动松开亮度滑块时 `backboardd` 触发 `SIGABRT` 软重启的问题。

### 2. Wi-Fi 与蓝牙（QCA6390）
- **Wi-Fi 启动与连网防卡死**：
  - `hakios.umi_wifi.c` / `hakios.wifi.c`：适配无属性设备树默认识别 Kona、默认启用 `wifi=1`、补全 `umi_files[]` 列表、修正 `FW_RESIDENT_OFFSET`（`0x01000000`）并放宽 `m3.bin` 长度校验（`size > size` 才报错）；
  - `wifi/lx/src/lx_bus.c`：将 `irq_group()` 无限拉包循环改为 NAPI 风格的**单轮 `DATA_BUDGET=64`** 并在 `lx_irq_runs()` 增加调度让出点，彻底解决连网大流量时 `wifi-irq` 锁死系统的问题。
  - *已知现象*：在无外网 IPv6 出口的特定路由器（如实测 `10086` AP）上，Safari 可能因 Happy Eyeballs 卡在加载阶段；手机热点等正常网络可用。
- **蓝牙与蓝牙耳机音频**：
  - `hakios.umi_bluetooth.c` / `umi_pcie.c` 与 Wi-Fi 协同共存；
  - 补全 `com.apple.BTServer.le.plist` / `avrcp.plist` 并在 `SpringBoard` 就绪后重启 `mediaserverd` 建立 `com.apple.BTAudioHALPlugin.xpc` 连接（`BTAudioHALPlugin.driver` 需由用户从官方 iOS 固件自提），实机验证蓝牙耳机连接与出声正常。

### 3. 外放扬声器（`TFA9874` + ADSP）
- 修复 `bsd/dev/hakios.sound.c` 中 `afe_on()` 数据线错配（`lmi` DTS 为 `SD0 / gpio139`，原代码误用 `SD1 / gpio140` 导致锁相正常却无声）；
- `bsd/dev/hakios.tfa.c` 补齐 `tfa98xx.cnt` 关键寄存器配置与 `MANSCONF` 保序流程，关闭触发 `TDMERR` 的 TX IV-sense 槽位，实机恢复正常外放音量。

### 4. 触控、实体按键、电池与 CPU 调频
- **触控稳定性**：`bsd/dev/lmi-touch.c` 移除诊断遗留的 4000 tick（80 秒）有界退出循环及短暂坏帧退出逻辑，优化轮询间隔，并将屏幕左下角调试色块设为受 `lmi_touch_blocks` 门控默认关闭。
- **实体按键**：`bsd/dev/hakios.buttons.c` 将音量上键修正为 `lmi` 实机对应的 `pm8150@0 gpio6`（`0x0c5` / channel 25），解决误读导致音量上键锁死。
- **实时电池电量**：`bsd/dev/hakios.battery.c` 切换至 `PM8150B FG-Gen4`（`0x240` / `0x241`）与 `SMB5`（`0x213` / `0x210`），上报真实电量百分比、电压、电流与温度。
- **CPU 动态调频**：`bsd/dev/hakios.cpufreq.c` 与 `hakios.input.c` 默认启用三集群 EPSS 调频（4 小核 `1804 MHz` / 3 大核 `2419 MHz` / 1 超大核 `2841 MHz`）及触控唤醒升频、空闲降频。

### 5. 后置主摄相机（`IMX686` + `AK7377`）
- `bsd/dev/lmi_imx686_probe.inc` 接入 `AK7377` VCM 对焦马达（`0x0f`，`ldoc4 2800 mV`），实现自动对焦与点击对焦；
- 用户态 ISP 走定点化优化与 4 分片抓拍渲染，默认关闭实况（Live Photo）并改用 JPEG 快速出片，预览稳定 `27–30 fps`，成片渲染+编码压至 1 秒内（前摄升降、超广角、长焦未接入）。

### 6. 持久化存储、FileProvider 与中文界面
- **真·实时持久化（Native UFS + Journaled HFS+）**：
  - 在 `darwin` 分区划出 `[16 GiB .. 64 GiB)` 给 `/dev/ufs_darwin_var`，`hakios.ufshc.c` 带硬件 LBA 写保护白名单；
  - 集成 Apple OSS `hfs-627.100.6`（`bsd/hakios_hfs/`）与 `newfs_hfs`，实现 `/private/var` 实时异步读写落盘；修复 `loader_return()` / `lmi_ios_request_quiesce()` 关中断下持锁死锁问题。
- **FileProvider（「文件」App 显示与 Safari 下载）**：
  - 在 `hfs_readwrite.c` 显式应答 13 个 APFS `'J'` ioctl（同时保留 `default: return ENOTTY` 以兼容 `dyld` 探测），配合 `libfpfix`（`-[FPDVolume isEligibleForFPFS:]` 允许本地可写 HFS+），修复「我的 iPhone」显示为空及 Safari 下载项无法进入「下载」目录的问题。
- **简体中文界面**：参考 [Liquidation0619/hakios-thyme-mi10s](https://github.com/Liquidation0619/hakios-thyme-mi10s)，在自建镜像脚本中保留 `zh-Hans`/`zh-Hant`/`zh_CN`/`zh_TW` 本地化及 `PingFang Medium` 字重（避免桌面图标文字变方框）。

### 7. 加载器补丁、无损双系统方案与刷机工具
- **加载器修复（`loader.c`）**：
  - `branch-shotfix-clean.patch`：修复 `oem screenshot` 上传 10 MB 显存期间 `usb_wait()` 饿死内核 UFS 磁盘请求导致手机复位的问题；
  - 支持 `checkpoint 61` 纯内存零写入模式（不碰手机分区，重启回 Android）与 `checkpoint 64` 持久化模式；
  - 修复 `misc` 分区残留 `boot-recovery` BCB 导致循环进加载器的问题（`clear_misc_bcb()`）。
- **无损 64 GiB 分区方案（应对 Android `baseband_guard`）**：
  - 针对第三方内核 `baseband_guard` 拦截 Android 用户态写 `/dev/block/sda` 的限制，使用静态 `f2fs-resize`（`F2FS_IOC_RESIZE_FS`）原地缩容后，生成校验双份 CRC 的 `GPTW` 包，通过 UEFI `EFI_BLOCK_IO_PROTOCOL` 安全写入/恢复 GPT（已实机验证双系统划区与无损还原 226 G `/data`）。
- **Windows 图形工具（`k30pro-ios-flasher`）**：集成三步式引导（临时试用 / 一键刷机 / 一键还原）、GPT 双快照校验、分块断线重试、实机实时日志/截图与局域网 HTTP 传包服务。

---

## 二、当前不可用 / 未实现项

- Apple ID 登录、iCloud、App Store、激活认证（无 SEP）
- 蜂窝通话、短信、移动数据
- Metal 渲染（多数重度依赖 Metal 的第三方 App 或自研播放器无法出画面，如 B 站客户端；Safari 网页播放与系统解码正常）
- 前置升降摄像头、后置超广角与长焦镜头

---

## 三、拟公开的仓库目录与源码边界

```text
.
├─ README.md                       # 本说明文档
├─ LICENSE                         # 自研工具与脚本协议（MIT）
├─ LICENSE.APSL                    # XNU 派生部分协议（APSL 2.0）
├─ NOTICE.md                       # 上游源码与第三方开源许可声明
├─ patches/                        # 内核、加载器与用户态源码补丁
│   ├─ kernel/                     # display / backlight / buttons / battery / wifi / bt / tfa / camera / ufs / hfs-j-ioctl / build wiring
│   ├─ loader/                     # screenshot 修复、cp61/cp64、misc BCB 清理、UEFI GPTW 写入
│   ├─ uefi/lmiPkg/                # lmi Project Mu / Silicium 平台纯文本配置（不含闭源 DXE 二进制）
│   └─ userland/                   # inject.c（亮度字典修复）、fpfix.c（FPFS hook）、ISP/AF 加速补丁、蓝牙启动工具
├─ tools/                          # userdata-carve.py、f2fs-resize.c、UEFI GPTW 打包脚本等
├─ flasher/                        # Windows 刷机工具源码（app.py、core/、ui/、tests/）
├─ docs/                           # 各模块详细原理、实机排障与构建指南
│   ├─ display-and-power.md        # 显示防撕裂、OLED 息屏、FT3518 触控、EPSS 调频、UFS/HFS+ 持久化与中文界面
│   ├─ wifi-bt-audio-notes.md      # Wi-Fi (QCA6390)、蓝牙音频与 TFA9874 外放详细说明及固件自提
│   ├─ battery-and-buttons.md      # PM8150B FG-Gen4 实时电量与 PM8150 按键修复说明
│   ├─ camera-imx686.md            # IMX686 + AK7377 对焦、快速 ISP/JPEG 与实况开关配置
│   ├─ fileprovider-and-brightness.md # FileProvider 13 个 'J' ioctl 与亮度防软重启说明
│   ├─ partition-carve-and-gptw.md # 无损 64 GiB 分区划分与 GPTW 格式说明
│   └─ uefi-gpt-write-baseband-guard.md # Android baseband_guard 拦截与 UEFI GPT 写回方案
```

### 绝对不随仓库分发的目录/文件（均已加入 `.gitignore`）
- `system.apfs`、`ios.img`、`cam-open.apfs`、`preview-*.xnup` 等任何包含 Apple 二进制/系统文件的镜像
- `fw-wifi/`、`fw-gpu/`、`fw-bluetooth/`、`fw-audio/`、`fw-haptic/` 及内嵌固件数组头文件
- 从本机 `xbl` 提取的闭源 DXE 二进制或合成后的 `SILICIUM_UEFI.fd`
- 个人设备的 `gpt-*.bin`、`boot.img`、`recovery.img`、`super` 等分区备份

---

## 四、详细文档索引

| 文档 | 内容摘要 |
|---|---|
| [显示、触控、调频与持久化](docs/display-and-power.md) | Command-Mode TE 防撕裂、OLED 息屏、FT3518 80 秒断触修复、EPSS 调频、UFS/HFS+ 持久化、截图防复位与中文界面 |
| [Wi-Fi、蓝牙音频与外放](docs/wifi-bt-audio-notes.md) | `compatible=D22AP`、`m3.bin` 校验、`irq_group` NAPI 改写、`BTAudioHALPlugin` 时序、`TFA9874` `SD0` 修复与固件自提 |
| [实时电量与实体按键](docs/battery-and-buttons.md) | `PM8150B FG-Gen4` SPMI 寄存器与换算、`PM8150` `0x0c5` 音量上键修复 |
| [相机移植与 ISP 优化](docs/camera-imx686.md) | `IMX686`、`AK7377` 对焦、`glwait=0` 移除、定点 ISP/AF 加速、`com.apple.camera.plist` 关闭实况/切 JPEG |
| [文件 App 与亮度滑块修复](docs/fileprovider-and-brightness.md) | FileProvider 13 个 `'J'` ioctl、`fpfix`、`512B` `inject.conf` 限制、亮度字典防 `backboardd` `SIGABRT` |
| [无损 64 GiB 划区与 GPTW](docs/partition-carve-and-gptw.md) | `F2FS_IOC_RESIZE_FS`、4096B LBA、双 CRC `GPTW` 格式与 `resize.f2fs` 扩容坑 |
| [baseband_guard 与 UEFI 写盘](docs/uefi-gpt-write-baseband-guard.md) | Android 整盘禁写排查、`EFI_BLOCK_IO_PROTOCOL` 写回与 `old_*` 实测校验 |

---

## 五、致谢与上游参考

本项目基于以下开源项目与社区成果构建，代码均保留原版权与适用许可证（APSL 2.0 / MIT / BSD）：
- [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) 与 `hackios-xnu-userland`（核心架构、XNU 补丁与构建体系）
- [JopangJovan/hackios-xnu-kernel-umi](https://github.com/JopangJovan/hackios-xnu-kernel-umi)（小米 10 `umi` SM8250 移植参考）
- [Liquidation0619/hakios-thyme-mi10s](https://github.com/Liquidation0619/hakios-thyme-mi10s)（小米 10S `thyme` 中文界面与 `PingFang Medium` 字体保留方案）
- [Fsasdddd/lmi-uefi-touch-gpu](https://github.com/Fsasdddd/lmi-uefi-touch-gpu)（`lmi` UEFI、触控、GPU 与异步显示架构参考）
- [dekefake/hackios-op8pro](https://github.com/dekefake/hackios-op8pro) 与 [Evsio0n/instantnoodle-xnu](https://github.com/Evsio0n/instantnoodle-xnu)（SM8250 外设、合规打包与固件分离规范参考）
- [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)、Mesa Freedreno、Linux `ath11k` 与 Apple OSS `xnu` / `hfs`
