# Redmi K30 Pro（lmi）iOS 16.5 全部已改动内容总汇

- 生成：2026-12-24 17:54 CST
- 范围：`E:\K30Pro-iOS`、`E:\dsh\k30pro`、`E:\K30Pro-iOS-clean-20261224` 及相关日志/报告（排除系统与应用安装目录等无关内容）。
- 依据：`CHANGES-MEMORY.md`、`MASTER-CHANGELOG.md`、`HANDOFF-K30PRO-METAL-TURNIP-20261223.md`、`TOUCH-HARDWARE-SE13GPI-HANDOFF-20261223.md`、`CALL-VOLUME-STATUS-20261224.md`、`SUMMARY-CLEAN-REBUILD-20261223.md`、`SUMMARY-FINAL-USEFUL-20261223.md`、`E:\K30Pro-iOS-clean-20261224\image-manifest.json` 及各验收报告、日志。
- 生成时设备未连接主机：`adb devices`、`fastboot devices` 为空，`VID_1209` 设备不存在。

---

## 0. 当前最新交付（2026-12-24）

- **clean 发布目录**：`E:\K30Pro-iOS-clean-20261224\`
- **clean 压缩包**：`E:\K30Pro-iOS-clean-20261224.zip`（3,087,436,366 B，15:07）
- **刷机工具**：`E:\K30Pro-iOS-clean-20261224\K30Pro-iOS-Flasher.exe`（31,022,203 B）
- 清单：`E:\K30Pro-iOS-clean-20261224\image-manifest.json`（15:02 生成）

| 产物（clean 目录 `images/` 下） | 大小 | SHA-256 | 说明 |
|---|---:|---|---|
| `preview-cam5-open.xnup` | 62,160,360 B | `9e60071768acc146e7c431bf4de68b0d5c41c9f36ad23e5cec7ebcdbe0635dd0` | 标注 `bili212-tfa12-pwr`：Metal 修复 + GPI1 硬件触控 + TFA9874 音量 + 通话 HUD + callerID/CallHistory + 多运营商 + HakiosTools + PWR |
| `boot-lmi-cam.img` | 1,609,728 B | `9dc5ff2101821f625bda39e8b8a7deaf08f7d22e9fcbe108be1bb615ec7c07ae` | I0 + HUNG resume + cp61 只读 `ufs=2 ufs_native=1` + extra cmdline |
| `cam-open.apfs` | 44,797,952 B | `a15f967ec95234d23452110004f44490d035fe39fcaf8052bb5602851671ee48` | 与 preview 配套的 ramdisk |
| `system.apfs` | 2,821,009,408 B | `c2cd24b0ee7abd1ccc119e5a7dd713a0cf0f3ecf88099cd785991e7ca738c32b` | 原版 iOS 系统镜像 |

注：早先的 `test-alioth-vpu-p5-bili212-tfa13-cp61.xnup` 误改了 `.xnup` 内 `loader.efi`（`xnuloader` 不执行该条目）；真正生效的 `cp61b` 修复已编入上述 `boot-lmi-cam.img`（`9dc5ff21…`），故 clean 清单快照即完整最新。

---

## 1. 引导、Loader 与离线双系统

- 离线双系统引导槽（`oem write-boot` / `oem run-offline`），仅在 recovery 分区写入引导；可保留 Android 数据。
- Loader 动态 payload 装填与统一 cmdline；动态 `darwin` 分区适配（按分区名/类型/大小，而非固定 GUID/LBA）。
- 日志缓冲 32 KiB → 128 KiB；修复 `oem log` 丢内核日志；UFS 超时期间穿插 `block_poll()`。
- 12-24 新引导镜像：`boot-lmi-usbhandover-hungfix-cp61b.img`（I0 + HUNG resume + cp61 只读 + `ufs=2 ufs_native=1` + extra cmdline）。

## 2. 存储、持久化与越狱

- UFSHC 原生有限写通道（LBA 白名单写 `WRITE(10)` / `SYNCHRONIZE CACHE(10)`）。
- 实时可写 **HFS+ `/private/var`**：`/var/jb`、已装 App、偏好与登录状态跨重启保留；`var_store` / `apply_disk_filesec()` 修复。
- 系统设置中存储容量显示修正。
- **`/var/jb` 无根越狱**：Procursus、Sileo、apt/dpkg、sudo、sshd-keygen-wrapper、TrollStorePersistenceHelper；`dpkg status` 3,277 行；内置 TrollStore。
- IPA 本地安装、ad-hoc 重签能力；`ipainstall` 容器注册自愈；`IPAInstaller.app`。

## 3. 显示、亮度、触控与按键

- 显示：命令模式、双线程拷贝合并、接近无撕裂、真息屏/亮屏、面板亮度/自动亮度、旋转。
- 显示合成优化：`fb_flip=2` 零拷贝翻页；`fb_filter=0` 关闭 CPU 双线性缩放；行零跳过/不透明 4 像素展开；大幅降低 `kernel_task`。
- 按键：电源键/音量键/锁屏唤醒/组合键进入菜单；原生电源键处理。
- **触控最终版**：FT3518 从软件 bit-bang / 轮询改为 **QUPv3 SE13 + GPI1 GSI DMA + GIC 中断 316** 的原厂硬件 I2C 路径；63 B 全包读；`hw=1`；63 B 读取约 1,631–1,777 µs；`lmi-touch` CPU <0.5%；`fail=0`；`gpi_irq` 约每传输 2 次中断。
- 之前也做过 `GPIO39` 原生中断唤醒与单次 MMIO / 18 tick 的 bit-bang 提速；最终 clean 版使用 GPI1 硬件触控。

## 4. CPU、性能与温控

- EPSS CPUfreq 三集群动态调频；触摸/唤醒 Boost；待机降频。
- 25 个 TSENS 传感器温控闭环、被动降频、115 °C 紧急保护。
- 温控桥接：`kern.hakios.thermal_pressure` → `thermald` → `notify_post("com.apple.system.thermalpressurelevel")` → `NSProcessInfo.thermalState`。
- 映射调优：Foundation 仅识别离散值 `0/10/20/30/40/50`；`thermald` 默认 `{0,10,20,30,40}`，修复 level 1 过激、level 2 直接 critical、level 4 误报 nominal。
- 性能主攻（12-19 至 12-24）：禁用 `com.apple.voicemail.vmd` 空转、显示 copier 降负、触控降 CPU、DDR 带宽投票 42.75 GB/s、CA/GL direct-mirror、present 提前到 scheduled、GOMM/drawable 优化等。

## 5. GPU / Metal / Turnip（12-19 至 12-24 重点）

- 当前路线：**metal2vulkan（m2v）+ Turnip（Vulkan）+ Adreno 650**；最终 clean 版为 `sysapp206` 基线的功能链（后续加入 tfa/HUD 等）。
- 关键有效改动（约 19 项）：
  - `presentDrawable:` → `addScheduledHandler`（王者 40 → 58–61 fps 的关键）
  - encode 移到独立线程
  - drawable IOSurface 首次出现设 `HakiosGPUOnly`
  - 移除每帧 `IOSurfaceLock(ReadOnly)`；`k30_mark_gpu_drawn` 替代 lock/unlock
  - GL direct-mirror、跳过小白条 5-FBO 模糊、按层可见性绘制、跳过被遮挡离屏 draw/clear
  - 内核 `fb_filter=0`、`fb_flip=2`、DDR 带宽投票（42.75 GB/s）、fb 3 缓冲
  - Turnip 强制王者 GMEM、D32S8 `store=0`
  - 去测量插桩、L1/L2 清理
- 实测成绩：地铁 59.6–60.2 fps（锁满）、王者 58–61 fps、backboardd GPU 1.69–1.83 ms/帧、局内总 CPU 明显下降；`sysapp204/206` 用户确认「可以了」，王者/3DMark/地铁/饥饿鲨正常。
- **B 站视频黑屏修复（12-24）**：
  - 根因：`newLibraryWithSource:` 生成 `-std=metal3.1`，iOS 16.5 MTLCompiler 不支持 → nil → pipeline nil → 黑屏
  - 修复：钳到 `-std=ios-metal3.0`，并依次回退 `metal3.0 / ios-metal2.4 / metal2.4 / ios-metal2.2`
  - bili212 用户确认视频正常；bili213（clean 版）保留 `-std` 修复
- 明确的无效/有害实验已回退：跳小 draw（黑块）、tile 减半、绑定期 state 去重、UBWC 渲染目标、关 HW binning、smoba store=0、3DMark 强制 GMEM、cpufreq 拉满等。

## 6. 音频、马达、通话音量与 HUD

- TFA9874 扬声器功放、PRIMARY_MI2S_RX、ADSP、麦克风、AW8697 线性马达；媒体音量、收音、播放正常。
- **通话音量（12-24）**：
  - 早期 sysapp210/211 尝试 `VSS_IVOLUME_CMD_SET_STEP`（CVP）每次回 `w1=0x1`，听感无变化。
  - 最终改走 **TFA9874 硬件音量**：通话中音量键被内核接管、不再改媒体音量；档位 0–5 映射 AMPGAIN / TDMSPKG / AMPE；挂断恢复默认。
  - 日志：`tfa: vol step 5 -> ... ok=1`、`voice: call volume step=4 -> TFA9874 hw ok=1`、`buttons: volume down -> call volume step 4`。
- **通话 HUD**：`hk_hud` 创建窗口显示 `call vol N/5`；性能浮窗 `kern.hakios.hud_on` 开机默认关闭（`0`），由 `HakiosTools`（桌面「工具箱」）实时开关并持久化到 `com.hakios.hud.plist`。
- 新 **HakiosTools.app**（约 90 KB）：HUD 控制。
- HUD 新增 **PWR/CHG**：用 `hakios_battery_power_mw()` 显示电池功率/充电状态。

## 7. 相机与手电筒

- 后置 IMX686 预览/拍照流水线、闪光灯联动、PM8150L 手电筒（电流/温度限制）。
- 前置升降摄像头与后置副摄切换仍只做只读引脚探测，未完成。

## 8. Wi-Fi 与蓝牙

- QCA6390 Wi-Fi：国行板级数据/校准（`bd_j11.elf` / `regdb_j11.bin`），2.4/5 GHz 扫描与稳定连接，空载退避省电。
- 蓝牙：启动时序、HCI、音频输出（耳机）、键盘/手柄支持基础。

## 9. 基带、通话、短信与蜂窝数据

- 基带六步：PMX55 → PCIe2 → SMMU/BHI/MHI → Sahara → QRTR；SDX55M 正常。
- VoLTE 双向通话、来电/拨出、通话计时、冷启动首通来电原生界面、来电号码、原生全屏通话；`InCallService` 登记修复。
- SMS 收发 + XPC 通知；用户实测收到短信。
- 蜂窝数据开关：关闭走 QMI WDS Stop（真正拆 PDP），打开重建链；用户验收。
- **Caller ID / CallHistory（12-24）**：`ring170 caller valid=1`；`callhist: saved method=addToCallHistory`。
- **多运营商（12-24）**：
  - `hk_telephony.m` 增加中国移动/联通/电信/广电的显示名、CarrierBundle 映射；
  - `hakios.lmi_mdm.c` 增加 `cmnet/3gnet/ctnet/cbnet` APN 回退，保留电信 IMS 配置差异；
  - 实机日志目前只验证 460-11 中国电信；移动/联通/广电未实卡验收。

## 10. GPS / GNSS 与 locationd

- QMI LOC + mdm_cc 共存；`kern.hakios.gnss_enable`（绕开 cmdline 607 B 限制）；原生 `locationd` 由 `locationd_wrap` 按 `com.redwood.locationd` 拉起；`lmi_gnssd` → `CLSimulationManager`。
- 实机：`com.apple.locationd.registration/simulation/synchronous` 均 `kr=0`，`state=3 eng=1 sats=55`；SIM/4G/VoLTE 共存。
- 室内能见星但无 fix；**室外真实卫星定位待测**。

## 11. 视频硬件解码

- H.264 硬解：IRIS2 VPU + VideoToolbox；内核 `hakios.lmi_vpu.c`；用户态 `libredwood-vpu.dylib`；
  - OPB 缓冲环防覆盖、`ebd_grace_ms` 上限 25 ms、显示序重发、stride 整块拷贝；
  - `vpu_dec_test: SUMMARY ALL PASS`（320×240 / 1280×720 / 1920×1080）；
  - B 站 720p 满帧无抽帧。
- 当前记录为 H.264；HEVC/10-bit 未验收。

## 12. 系统应用与 Apple 生态

- **Weather**：实时温度/预报、详情背景、10 日温标、空气质量地图；修复 Mica `.heic`、`RenderBox`/`VectorKit` `.metallib`、`MKMapSnapshotter` 快照服务。
- **Maps**：浏览/缩放/卫星图/缩略图；修复 4:1 拉伸与接缝（`HAKIOS_METAL_TILE_RESOLVE=0`）。
- **App Store**：页面/目录加载恢复；`sapd` + `CoreFP.framework` + `libhakios-mescal.dylib` 提供 AMS Mescal 签名。
- **未做**：App Store 登录 Apple ID + 下载/解密/安装、系统 Settings Apple ID/iCloud/APNs。仍有 16.5 与 26/27 类/selector 差异、安装器注册、FairPlay 凭据等问题（详见 `APPSTORE-16.5-CONCLUSIONS-20261218.md`）。

## 13. 指南针与其他传感器

- 指南针已能转动（SLPI 磁力计/陀螺仪出数、`libredwood-compass.dylib`），但速度慢、方向不对；`compass3` 诊断版 `locationd` 崩溃，待抓 `CLCompass6` 数值修正。
- 距离传感器、前置升降摄像头/副摄仍未接入。

## 14. 其它已修

- 抖音偏色：`mkapfs.py --time <now>` 修复旧 `ir3_disk_cache` 命中损坏 `yuv_rgb`。
- 刷机工具：识别 `usb_console` / `usb_mtp`，自适应日志/截屏/停止按钮；22 项单测；USB 模式截屏修复（改读 `fComposeBase`）。
- USB MTP：`Files (On My iPhone)` + `Mobile Data` 双卷读写；容器注册自愈。
- USB 串口 Flash/资源/越狱相关清理：语言版本回退、L1/L2 日志与探针清理。
- `/private/var` 持久化、自动重新注册容器 App、APFS 旧缓存等已处理。

## 15. 仍未完成 / 未验证

1. App Store 登录 Apple ID、下载安装链（`ipatool`、`installerd`、`unfairplay`、`enrollment.snapshot`、`libhakios-storeget` 等未移植）。
2. 系统 Settings 全局 Apple ID / iCloud / APNs。
3. 室外真实 GNSS 定位（`done_fixes > 0`、真实坐标）。
4. 指南针方向/速度、硬磁校准。
5. 距离感应。
6. HEVC / 10-bit 硬解。
7. 飞行模式（暂缓）。
8. 来电铃声未验证/未完成。
9. 移动/联通/广电实卡验证。
10. 稳定基线合并：成果分散在 `test-*`/clean 发布物中，尚未统一回 sat186 常驻基线。

## 16. 关键文档

- `E:\K30Pro-iOS\MASTER-CHANGELOG.md`（内容止于 12-18）
- `E:\K30Pro-iOS\CHANGES-MEMORY.md`（已补到 12-18）
- `E:\K30Pro-iOS\HANDOFF-K30PRO-METAL-TURNIP-20261223.md`
- `E:\K30Pro-iOS\TOUCH-HARDWARE-SE13GPI-HANDOFF-20261223.md`
- `E:\K30Pro-iOS\CALL-VOLUME-STATUS-20261224.md`
- `E:\K30Pro-iOS\SUMMARY-CLEAN-REBUILD-20261223.md`
- `E:\K30Pro-iOS\SUMMARY-FINAL-USEFUL-20261223.md`
- `E:\K30Pro-iOS\SUMMARY-94-TO-197-20261223.md`
- `E:\K30Pro-iOS\MEMORY-APPSTORE-20261218.md`
- `E:\K30Pro-iOS\APPSTORE-16.5-CONCLUSIONS-20261218.md`
- `E:\K30Pro-iOS-clean-20261224\image-manifest.json`
- 旧验收报告：`E:\dsh\k30pro\reports\{thermal,gps,mtp,usb-serial,flasher,merge}-2026...\`
