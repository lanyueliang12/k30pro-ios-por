# HakiOS on Redmi K30 Pro / Zoom (`lmi` / `lmipro`) — 移植修改与工具集

基于 **HakiOS（`xnu-8796.121.2` + iOS 16.5）** 在 **Redmi K30 Pro / Zoom（`lmi` / `lmipro`，SM8250 / Adreno 650）** 上的内核/用户态移植修复、无损分区方案、Windows 刷机工具与调试记录。

> **合规声明**：本仓库**不包含**任何 Apple 系统镜像（`system.apfs`）、`dyld_shared_cache`、闭源高通/小米固件（如 `aw8697_haptic.bin`、`board-2.bin`、`sbl1.mbn` 等）、第三方 `.ipa`、个人设备备份、序列号/IMEI 或个人通话日志；仅包含纯源码补丁、工具脚本与技术文档。

---

## 更新日期：2026-12-28

相比 2026-12-01 初版，本次全面同步了 12 月全部已实机验证进展（含 **Metal/Turnip、QUPv3 SE13 + GPI1 硬件触控、基带/VoLTE/短信/蜂窝数据、TFA9874 硬件通话音量与 HUD、去来电号码与通话记录、多运营商适配、内置「工具箱」与实时功耗、麦克风 `hakios.mic.c`、AW8697 线性马达、PM8150L 手电筒、IRIS2 H.264 硬解、GPS/GNSS、温控闭环、USB 串口/MTP、`cp61b` 纯内存模式修复、刷机工具升级**）。

2026-12-28 补充：**储存空间显示归因修复**（内核 `0xc0284a20 → ENOTSUP` + Preferences 中 `libredwood-tweaks` 的 App 记录过滤与可见性修复），并同步 Windows 一键刷机工具最新源码（32 项离线单元测试通过）。

---

## 一、实机功能与修改总览

### 1. GPU / Metal / Turnip 与显示合成
- **Metal 渲染栈**：`metal2vulkan (m2v) + Turnip (Vulkan) + Adreno 650`。
- **关键性能优化**（地铁跑酷锁满 **59.6–60.2 fps**，王者荣耀 **58–61 fps**）：
  - `presentDrawable:` 提前至 `addScheduledHandler`；encode 移到独立线程；
  - drawable IOSurface 首次出现标记 `HakiosGPUOnly`，移除每帧 `IOSurfaceLock(ReadOnly)`（以 `k30_mark_gpu_drawn` 替代）；
  - GL direct-mirror、跳过底部小白条 5-FBO 模糊、按层可见性绘制、跳过被遮挡离屏 draw/clear；
  - 内核 `fb_flip=2`（零拷贝翻页）、`fb_filter=0`（关闭 CPU 双线性缩放）、fb 三缓冲、DDR 带宽投票 42.75 GB/s；
  - Turnip 强制王者 GMEM、D32S8 `store=0`。
- **B 站视频黑屏修复**：`newLibraryWithSource:` 钳制 `-std=metal3.1` → `-std=ios-metal3.0` 并按序回退 `metal3.0 / ios-metal2.4 / metal2.4 / ios-metal2.2`。
- **显示基础**：Command-Mode TE 防撕裂、OLED 真息屏/亮屏（DCS `0x28`/`0x29`）、亮度与自动亮度、旋转。

### 2. QUPv3 SE13 + GPI1 硬件触控与按键
- **FT3518 硬件 I2C 触控**：由软件 bit-bang/轮询升级为 **QUPv3 SE13 + GPI1 GSI DMA + GIC 中断 316**；63 B 全包读取约 `1.63–1.78 ms`、`lmi-touch` CPU `< 0.5%`、`fail=0`（含 `GPIO39` 原生中断唤醒）。
- **物理按键**：电源键/音量键/锁屏唤醒；通话期间内核接管音量键调节 TFA9874 硬件通话音量（不改动媒体音量），到达最小/最大档继续按仍会触发 HUD 弹出。

### 3. 基带、VoLTE 通话、短信、蜂窝数据、通话记录与多运营商
- **SDX55M 六步启动**：PMX55 → PCIe2 → SMMU/BHI/MHI → Sahara → QRTR 正常就绪。
- **VoLTE 双向通话与原生界面**：`InCallService` LaunchServices 登记修复、冷启动首通来电原生横幅/全屏通话、通话计时。
- **去/来电号码与通话记录**：放开 `hk_tu_proxy_call()` 对去电（`outgoing == YES`）的 `handle` / `destinationID` / `callerNameFromNetwork` / `displayContext` / `remoteParticipantHandles` 填充；挂断时通过 `CallHistory.framework` (`CHManager addToCallHistory:`) 写入系统通话记录（方向、号码、时长、已接/未接）。
- **短信与蜂窝数据开关**：SMS 收发 + XPC 通知；蜂窝数据关闭走 QMI `WDS Stop Network Interface`（真拆 PDP），打开重建链。
- **多运营商适配**（⚠️ 目前仅中国电信 `460-11` 实卡验收，移动/联通/广电待真卡实测）：
  - 用户态 `hk_telephony.m`：按 `mcc/mnc` 动态映射国内四家名称（移动 `460-00/02/04/07/08`、联通 `460-01/06/09`、电信 `460-03/05/11`、广电 `460-15`）、CarrierBundle ID、`isoCountryCode` 及实时 `kSmsMobileCountryCode`，清除写死默认值并打印 `carrier:` 变化日志。
  - 内核 `hakios.lmi_mdm.c`：修复 `WDS[IMS]` 第 3 次重试无效枚举 `7 → 8`（`QMI_WDS_IP_FAMILY_UNSPECIFIED`）；仅对电信保留 `prof3gpp2=102` + 大写 `"IMS"`，其余运营商改发纯 3GPP + 小写 `"ims"`；`WDS[4G]` 首次被拒时自动回退 `cmnet`/`3gnet`/`ctnet`/`cbnet`。

### 4. 音频（TFA9874）、麦克风、ADSP 与线性马达（AW8697）
- **扬声器通路与功放**：`PRIMARY_MI2S_RX`（WEST tile GPIO `138/141/139/140`）+ `hakios.tfa.c` 驱动 NXP TFA9874（I2C `0x34`，`DEVICE_ID = 0x0c74`）。
- **TFA9874 硬件通话音量 + 通话音量条 HUD**：
  - 因未向 ADSP 注册 CVP 音量校准表导致 `VSS_IVOLUME_CMD_SET_STEP (0x112c2)` 返回 `ADSP_EFAILED (0x1)`，最终改走 TFA9874 硬件音量：通话中将 `AMPGAIN` 降至 `24 (0x431c)`，按反向衰减表 `TDMSPKG = {15(mute), 15, 12, 8, 4(默认), 0(最大)}` 调节，档位 `0` 使用 `SYSCTRL.AMPE=0` 硬静音，挂断恢复 `AMP=190 (0x57dc) / TDMSPKG=4 / AMPE=1`。
  - 内核导出只读 `sysctl kern.hakios.voice_vol_state`，SpringBoard（`hk_incoming.m`）绘制左侧竖向毛玻璃胶囊音量条（`0..5` + 扬声器/静音图标，`1.7 s` 自动隐藏）。
- **麦克风 (`hakios.mic.c`, `mic=4`)**：补充 `ensure_map()` 防护与 `mic_lmi` 分支，修正 `lmi` 的 TLMM 复位脚与 SoundWire 引脚数/寄存器读取路径，避免越界访问崩溃，录音与通话上行正常。
- **线性马达 (`hakios.haptic.c`)**：SM8250 `lmi` 独立适配 AW8697（WEST TLMM GPIO `135/134`），`UMI_HAPTIC_MAX_GAIN` `0x40 → 0x68`、升压 `BST_VO` 策略调整、`level==5` 静默日志。

### 5. 内置「工具箱」App（`HakiosTools.app`）与实时功耗 HUD
- 内核 `hakios-band.c` 新增可读写 `sysctl kern.hakios.hud_on`（`CTLFLAG_ANYBODY`，**默认关闭 `0`**，切开下一帧即生效并重置 FPS 计时）。
- `hakios.battery.c` 新增 `hakios_battery_power_mw()`，左上角浮窗第 4 行显示实时功耗 **`PWR x.xxW`**（黄）或 **`CHG x.xxW`**（绿）。
- 新增内置 App **「工具箱」**（`/redwood/apps/HakiosTools.app`，`com.hakios.tools`，由 `com.redwood.apps` 自动登记到桌面）：
  - 性能浮窗（FPS / CPU / GPU / PWR）实时开关 + 重启记忆偏好（`com.hakios.hud.plist`）；
  - 调试开关（实时读写 `kern.hakios.data_session` + `DebugFlag1`/`DebugFlag2` 预留位）；
  - 每秒刷新实时状态（`hud_on`、通话音量档位、功耗 `W / mV / mA`、电量/温度、蜂窝注册/信号）。

### 6. 相机（IMX686）与手电筒（PM8150L）
- 后置 IMX686 预览/拍照多槽位环形缓冲（`LMI_RING_SLOTS`）、SOF 时序跟踪与晚帧丢弃，`camera_device.c` `HELD` `3 → 5`，支持闪光灯联动。
- 手电筒切换为 `lmi` 实机 **PM8150L**（SPMI SID5 `0xd300`，限流 125 mA、单次最长 30 s、电池 >45 °C 关断），`inject_sb.c` 暴露 `AVFlashlight` 给控制中心。
- 前置升降与副摄仅做了 `cam_popup_probe=1` 只读引脚探测。

### 7. 视频硬解（IRIS2 VPU H.264）、Wi-Fi / 蓝牙、GPS/GNSS 与温控
- **H.264 硬解**：`hakios.lmi_vpu.c` + `libredwood-vpu.dylib`，320×240 / 720p / 1080p `ALL PASS`，B 站 720p 满帧。
- **Wi-Fi / 蓝牙（QCA6390）**：国行板级校准、`umi_wifi_open_bt_gate()` 门控替代盲等 8 s、PCIe 重枚举 3 次重试、BT 音频输出。
- **GPS / GNSS 与 `locationd`**：QMI LOC + `kern.hakios.gnss_enable` + `lmi_gnssd` → `CLSimulationManager`（室内见星 55 颗，室外待测）。
- **CPU / 25×TSENS 温控**：EPSS 三集群动态调频；25 路 TSENS 温控闭环；`thermald` 映射 `{0,10,20,30,40}` 修复 Foundation 离散值判定。

### 8. 系统应用、持久化、越狱、USB 串口/MTP 与 Loader/刷机工具
- **Weather / Maps / App Store**：修复 Mica `.heic`、`RenderBox`/`VectorKit` `.metallib`、`MKMapSnapshotter`、Maps 拉伸/接缝；App Store 通过 `sapd` + `libhakios-mescal.dylib` 恢复页面与目录加载。
- **持久化与 `/var/jb` 无根越狱**：原生 UFS + 可写 HFS+ `/private/var`、13 项 APFS `'J'` ioctls、`ipainstall` 容器自愈、Procursus / Sileo / TrollStore。
- **USB 串口与 MTP**：USB 串口 Console + MTP 双卷读写（`Files` + `Mobile Data`）。
- **Loader `cp61b` 纯内存模式修复**：修复 `oem run 61` 跳过 `.xnup` `cmdline` 追加且缺少只读 `ufs=2 ufs_native=1` 的问题（不含 `ufs_write=1`，保持严格零写入），同步 I0 USB 交接、HUNG 恢复与 `usbserial`。
- **储存空间显示修复（2026-12-28）**：`STStorageDataManager -updateAppsWithPrevious:usageBundles:skipAppRecordBlock:` 的过滤 block 会在创建 `STStorageApp` 前跳过被 `ipainstall` 注册为 `System + 不可删` 的第三方 App；修复用始终返回 `NO` 的 block 保留全部 App 记录，并在 Preferences 中把非 `com.apple.*` 的第三方 App 覆盖为 `userVisible=YES` / `isSystemApp=NO` / `isUserApp=YES` / `isApple=NO`；内核 `0xc0284a20` 返回 `ENOTSUP` 以走真实 `getattrlistbulk` 统计。实机确认 26 个第三方 App（微信、QQ、B站、抖音、王者荣耀、DeepSeek 等）重新归入「App」分类并显示真实体积。
- **Windows 刷机工具 `flasher/`**：支持 `usb_console` / `usb_mtp` 识别、USB 模式截屏修复（`fComposeBase`）、Store 凭证导入与最新工作流，32 项离线单元测试通过。

---

## 二、当前不可用 / 未验证项

1. **App Store 登录 Apple ID、下载/解密/安装链**（`ipatool`、`installerd`、`unfairplay` 等未移植）
2. **系统 Settings 全局 Apple ID / iCloud / APNs**
3. **室外真实 GNSS 定位**（室内可见星，尚缺室外 fix 验证）
4. **指南针**（已可转动但速度慢、方向待校准）
5. **距离传感器**
6. **HEVC / 10-bit 硬件解码**
7. **前置升降摄像头与后置副摄切换**
8. **飞行模式（暂缓）**
9. **来电铃声**
10. **中国移动 / 中国联通 / 中国广电实卡验证**（无卡适配已完成，当前仅 `460-11` 中国电信实测）

---

## 三、仓库目录与源码边界

```text
.
├── README.md
├── LICENSE             # MIT（tools / flasher / loader / userland / docs）
├── LICENSE.APSL        # APSL 2.0（patches/kernel 内 XNU/HFS 衍生代码）
├── NOTICE.md
├── docs/               # 专题技术文档与变更总汇
├── flasher/            # Windows GUI 刷机工具纯源码
├── patches/
│   ├── kernel/         # 内核驱动与补丁（不含闭源固件）
│   ├── loader/         # xnuloader 补丁与构建脚本（含 cp61b）
│   ├── uefi/lmiPkg/    # Mu-Silicium lmiPkg 平台配置
│   └── userland/       # 守护进程、工具与 HakiosTools 源码
└── tools/              # 分区切分、f2fs-resize 与串口调试脚本
```

---

## 四、详细文档索引

| 文档 | 内容 |
|---|---|
| [`docs/ALL-CHANGES-20261224.md`](docs/ALL-CHANGES-20261224.md) | 2026-12-24 全部改动总汇 |
| [`docs/storage-visibility-20261228.md`](docs/storage-visibility-20261228.md) | 2026-12-28 储存空间显示归因修复（App 记录过滤与可见性） |
| [`docs/metal-turnip-adreno650.md`](docs/metal-turnip-adreno650.md) | Metal / Turnip 性能优化与 B 站黑屏修复 |
| [`docs/touch-qupv3-gpi1.md`](docs/touch-qupv3-gpi1.md) | FT3518 QUPv3 SE13 + GPI1 硬件触控迁移 |
| [`docs/baseband-call-volume-hud.md`](docs/baseband-call-volume-hud.md) | VoLTE 通话音量分析、TFA9874 方案与 HUD |
| [`docs/audio-mic-haptic-20261224.md`](docs/audio-mic-haptic-20261224.md) | 扬声器 TFA9874、麦克风 `hakios.mic.c`、ADSP 与 AW8697 马达 |
| [`docs/fastcharge-lmi-33w.md`](docs/fastcharge-lmi-33w.md) | USB-PD 3.0 PPS + TI `BQ25970` 2:1 快充（实测 19.4W / 9V 16.5W）、默认开关与安全边界 |
| [`docs/cellular-data-switch.md`](docs/cellular-data-switch.md) | 蜂窝数据开关（QMI WDS Stop） |
| [`docs/vpu-hwdecode-h264.md`](docs/vpu-hwdecode-h264.md) | IRIS2 VPU H.264 硬件解码 |
| [`docs/gps-mtp-thermal.md`](docs/gps-mtp-thermal.md) | GPS/GNSS、USB MTP 与 25×TSENS 温控 |
| [`docs/system-apps-weather-maps.md`](docs/system-apps-weather-maps.md) | 天气 / 地图系统应用修复 |
| [`docs/appstore-16.5-conclusions.md`](docs/appstore-16.5-conclusions.md) | App Store 16.5 调研结论与限制 |
| [`docs/compass-slpi.md`](docs/compass-slpi.md) | 指南针与 SLPI 传感器现状 |
| [`docs/display-and-power.md`](docs/display-and-power.md) | 显示与亮灭屏基础文档（初版） |
| [`docs/wifi-bt-audio-notes.md`](docs/wifi-bt-audio-notes.md) | Wi-Fi / 蓝牙 / 音频基础笔记（初版） |
| [`docs/battery-and-buttons.md`](docs/battery-and-buttons.md) | 电池与按键基础文档（初版） |
| [`docs/camera-imx686.md`](docs/camera-imx686.md) | IMX686 后置主摄基础文档（初版） |
| [`docs/fileprovider-and-brightness.md`](docs/fileprovider-and-brightness.md) | 持久化 FileProvider 与亮度 |
| [`docs/partition-carve-and-gptw.md`](docs/partition-carve-and-gptw.md) | 无损分区切分与 GPTW |
| [`docs/uefi-gpt-write-baseband-guard.md`](docs/uefi-gpt-write-baseband-guard.md) | UEFI GPT 写入与 `baseband_guard` |

---

## 五、致谢与上游参考

- `oosexgang/hakios-xnu-kernel`（HakiOS 核心）
- `JopangJovan/hackios-xnu-kernel-umi`、`Liquidation0619/hakios-thyme-mi10s`、`Fsasdddd/lmi-uefi-touch-gpu`、`dekefake/hackios-op8pro`、`Evsio0n/instantnoodle-xnu`
- `Project-Silicium/Mu-Silicium`
- Mesa **Turnip / Freedreno**、`metal2vulkan`
- Linux `ath11k`、`i2c-qcom-geni`、Qualcomm `venus/iris`
- Apple OSS（`xnu`、`hfs`）
