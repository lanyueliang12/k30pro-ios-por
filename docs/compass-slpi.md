# 指南针任务记忆 · 2026-12-17

## 当前机器与镜像状态（2026-12-18 02:25 更新）

- **设备当前正在运行 iOS**（临时 RAM 引导）：`COM10`（`USB VID:PID=1209:0003`，USB 串口 + MTP 模式）；`adb devices` 与 `fastboot devices` 为空。
  - **刷机前提提醒**：当前不在 Android，后续重编后再刷镜像仍按既定流程先回 Android 再刷（`boot_vpu.py` 可自动通过 `COM10` 通知 `xnuloader` 回安卓并完成 `fastboot` 引导）。
- **当前运行镜像**：`E:\dsh\k30pro\test-alioth-vpu-p5-compass3.xnup`（`51,016,936 B`，SHA-256 `ff4e329f9e5fc754dbaaee84d292a3098680dbe0bddcac475a6566cbc21f53c9`）+ `E:\dsh\k30pro\test-alioth-vpu-p5-compass3-ramdisk.apfs`（在 `compass2` 基础上新增 `loc_diag` 诊断日志挂钩）。
- **原有基线未改**：`E:\dsh\k30pro\test-alioth-usbmtp3.xnup`、`test-alioth-compass2.xnup`、`test-alioth-vpu-p5.xnup`、`test-alioth-vpu-p5-compass.xnup`、`test-alioth-vpu-p5-compass2.xnup` 完整保留；`libredwood.dylib` 原件未替换。
- **启动方式**：`E:\dsh\k30pro\output\boot-lmi-usbhandover-hungfix.img` → `xnuloader` → `oem ramdisk` → `stage test-alioth-vpu-p5-compass3-ramdisk.apfs` → `stage test-alioth-vpu-p5-compass3.xnup` → `oem set-time <epoch>` → `oem run 64`。

---

## 问题根因（为什么此前指南针一直不动）

1. **缺少 `locationd` 与 `CoreMotion` 的 SPU 融合位旁路（参考 `E:\dsh\k30pro\sat179\jesvi-notes\SHIPPING.md#L789-L823`）**：
   - `locationd` 默认按 iPhone X 能力表等待 SPU 协处理器融合流（HID page `0xFF0C`），不会去打开 `backboardd` 暴露的裸磁力计 HID 服务（`LMI magnetometer`，`0xFF00/0x0A`）。
   - 同时 App 进程内的 `CoreMotion` 也有独立缓存字，不清除 SPU 位则不会向 `locationd` 请求 `CMDeviceMotion`。
2. **45 秒保活窗口后底层磁力计自动关停（`E:\dsh\k30pro\sat179\motion.h#L131-L134`）**：
   - 开机阶段 SLPI 磁力计正常出数（20 Hz，`kern.hakios.mag`）；但 `ticks > 2250`（约 45 秒）后，只有收到客户端 `ReportInterval > 0` 请求，`backboardd` 才会继续续租 `kern.hakios.mag_lease`。
   - 因 `locationd` 从未订阅 `0xFF00/0x0A`，`s->report_us` 始终为 `0`，45 秒后内核打印 `slpi: the magnetometer off, 0 readings a second`，计数永久冻结。

---

## 本轮已实现并合入 `compass2` 的改动

- **独立源码与编译产物**（WSL）：
  - `/root/work/compass-work/inject_compass.c`（备份拷贝：会话 `scratch/inject_compass.c`）
  - `/root/work/compass-work/libredwood-compass.dylib`（`84,376 B`，SHA-256 `6662b4ef6aa6ca32c65be645c5892b6027c17af435b24daeda83759c1c1f8d5d`）
- **ramdisk 增量**（相对 `usbmtp3`，仅改动以下两项）：
  - 新增 `lib/libredwood-compass.dylib`（权限与 `libredwood-finder.dylib` 一致）
  - 更新 `etc/inject.conf`，追加行：
    `/redwood/lib/libredwood-compass.dylib locationd backboardd SpringBoard *.app Compass`
- **关键实机发现与细节**：
  1. 实机运行的 rootfs 共享缓存为 **`20F66`**（`token=0x1e20a7288`、`word=0x1e20a7290`，指令 `{0xa9bf7bfd, 0x910003fd, 0xf0283808, 0xf9414508}`），而离线提取的 IPSW Cryptex 为 **`20F75`**（`token=0x1e207f288`、`word=0x1e207f290`，第 3 条指令 `0xf02836c8`）。`libredwood-compass.dylib` 已同时兼容 `20F66` 与 `20F75`；`compass1` 因仅匹配 `20F75` 导致 `CoreMotion` 未注入，`compass2` 已修复。
  2. `/redwood/share/locationd.xz` 解压出的 `locationd` 与 `20F66` 地址完全一致（`CLPlatformInfo::motionCaps()` `0x1003b5734`、token `0x101cdf358`、word `0x101cdf360`、`dispatch_once` GOT `0x101b3f7f0`）。
  3. **陀螺仪单位差异**：K30 Pro 的 `hakios.slpi.c` 与 `sat179/motion.h` 输出给 `IOHIDEventCreateGyroEvent` 的本身就是 **rad/s**（而 Jesvi S20 注入器输出 deg/s），因此 `locationd` 内默认**不做** `deg->rad` 缩放（避免缩小 57.3 倍）；保留了 `loc_gyro_rad=1` 启动参数开关供排查。
  4. **校准开关**：默认写入 `CompassIgnoreCalibration=1`（因 Qualcomm SEE `"mag"` 流为 `status=3` 校准微特斯拉，若与苹果内建未校准偏置表叠加可能产生大偏置）；保留 `loc_magcal=1` 启动参数开关供对比测试。
  5. **总开关**：启动参数 `loc_swfusion=0` 可关闭全部指南针/CoreMotion 注入逻辑。

---

## 已验证与待测试项

### 已通过启动日志验证（`E:\K30Pro-iOS\logs\usb_serial_compass2_20261217_152133.log`）
- `redwood: CoreMotion (backboardd, 20F66): motion caps 0x1216014dfa30c46, device motion from locationd`
- `redwood: CoreMotion (locationd, 20F66): motion caps 0x1216014dfa30c46, device motion from locationd`
- `redwood: CoreMotion (SpringBoard, 20F66): motion caps 0x1216014dfa30c46, device motion from locationd`
- `redwood: locationd: motion caps 0x1216014dfa30cfe -> 0x1216014dfa30c46: software compass and device motion`
- `redwood: locationd: gyro native rad/s pass-through`、`CompassIgnoreCalibration=1`
- `locationd` 本次全程运行稳定、0 崩溃。

### 2026-12-18 `test-alioth-vpu-p5-compass` 实机验证记录
- **启动日志**（`E:\K30Pro-iOS\logs\usb_serial_vpu_p5_compass_20261218_012438.log`）：`locationd`、`backboardd`、`SpringBoard` 均正确加载 `libredwood-compass.dylib`，`vpu_dec_test: SUMMARY ALL PASS`。
- **指南针实时日志**（`E:\K30Pro-iOS\logs\compass_live1.log`）：
  - `Compass[199]` 拿到 `motion caps 0x1216014dfa30c46`。
  - `slpi: the magnetometer on, 20 readings a second` 重新唤醒（`mag=584->1184`、`gyro=1738->3082`、`acc=5964->7310`）。
  - 首次拉起后 `locationd[12]` 出现一次 `exit(0)` 并由 `launchd` 自动拉起为 `locationd[200]`（重写 `CompassIgnoreCalibration=1` 与 `motionCaps`），随后发出 `"IOHIDCompasssResetDAC" = true`。
- **用户实机结果（2026-12-18 01:51–01:55）**：指南针已可以转动，但**“转动十分缓慢，转了一圈才转四分之一”**。
- **二轮修复镜像（2026-12-18 02:02 已刷入开机，已实测）**：
  - `E:\dsh\k30pro\test-alioth-vpu-p5-compass2.xnup`（`51,016,936 B`，SHA-256 `50bc37a60f9c2290a7a3cd3b8e7b8d66964221483c1296519d0ba45284b62b67`）+ `...-ramdisk.apfs`
  - 修复点：`libredwood-compass.dylib`（`84,432 B`，SHA-256 `afd9a032cafa6288e6c94e8cc37603af53ae2a91327e2e40821fa310e9bd97a0`）默认启用 `locationd` 陀螺仪 `deg/s -> rad/s`（`loc_gyro_rad=0` 可关），并默认显式设置 `CompassIgnoreCalibration=0` 启用苹果原生校准（`loc_magcal=0` 可关）。
  - 启动日志验证（`E:\K30Pro-iOS\logs\usb_serial_vpu_p5_compass2_20261218_020231.log`）：`locationd` 全程 0 退出，打印 `gyro deg/s -> rad/s conversion enabled`、`native Apple compass calibration active (CompassIgnoreCalibration=0)`、`motion caps 0x1216014dfa30cfe -> 0x1216014dfa30c46`、`Compass` 拿到 `0x1216014dfa30c46`、HID 收到 `"IOHIDCompasssResetDAC" = true`，`vpu_dec_test: SUMMARY ALL PASS`。
  - **实测结果（02:06）**：[compass2_live1.log](file:///E:/K30Pro-iOS/logs/compass2_live1.log) 确认陀螺仪 `50 Hz` 唤醒、磁力计 `mag status 3` 模长 `159.5–163.4 µT`；但手机实机表现为**无 8 字校准提示、仍然转得很慢（约 1/4 圈）且方向完全不对**。

### 2026-12-18 02:11–02:25 `compass3` 诊断挂钩排查与明日接续点
- **静态分析补充结论（`locationd` 与 `libredwood.dylib`）**：
  - `libredwood.dylib`（`_lmi_tick`）常数核实：`0xa3c0 = -9.80665`（加速度计做符号取反）、`0xa3c8 = 57.29577951308232`（陀螺仪 `rad/s -> deg/s`）、磁力计直通原始 SLPI `µT` 浮点（无轴交换/取反）。
  - `locationd` 内部：`CLCompassCalibrator`（`0x1006e6cec`、`0x1006e75e8`）检查 `CompassIgnoreCalibration`（`0x101732321` -> `[x19+0x10]`）和模长上限 `250 / 500 µT`（`160 µT` 未超上限）；`CLCompass6::onMagnetometerData`（`0x1003dc8b8`）与 `CLDeviceMotion`（`0x100d03b88`）通过 `0x1001b0aa4(0x5f, 2)` -> `0x1001b09f0` -> 回调槽 `0x101cdbf70` 输出完整调试行（含 `magneticHeading`、`magneticField.x/y/z`、`bias.x/y/z`、`level`、`CLGyro` 状态）。
  - 段属性核实：`0x101cd94d0`（logger 单例指针，位于 `__DATA,__common`）与 `0x101cdbf70`（回调槽，位于 `__DATA,__bss`）均为 RW（`initprot=3`）。
- **`compass3` 实机抓包与崩溃定位**：
  - `E:\dsh\k30pro\test-alioth-vpu-p5-compass3.xnup`（`51,016,936 B`，SHA-256 `ff4e329f9e5fc754dbaaee84d292a3098680dbe0bddcac475a6566cbc21f53c9`）已刷入开机。
  - 日志文件：
    - 刷机与开机全量串口（110 s）：[usb_serial_vpu_p5_compass3_20261218_022140.log](file:///E:/K30Pro-iOS/logs/usb_serial_vpu_p5_compass3_20261218_022140.log)（`2,649,359 B`，26,670 行）
    - 补抓实时串口（8 s）：[usb_serial_vpu_p5_compass3_live_20261218_022449.log](file:///E:/K30Pro-iOS/logs/usb_serial_vpu_p5_compass3_live_20261218_022449.log)（`411,753 B`，4,216 行）
  - 问题定位：`install_location_log_tap()` 在 `location_dispatch_once()` 内直接调用 `get_logger()`（`0x10072ec80`）触发异常，导致 `locationd` 在打印 `motion caps` 后立即退出（首次 `SIGBUS`，后续循环 `SIGILL`，连续重启 29 次），尚未走到 `diagnostic log tap active`。
- **明日第一步操作计划**：
  1. 修改 `scratch/inject_compass.c`：移除 `location_dispatch_once()` 内对 `0x10072ec80`（`get_logger()`）的直接调用；改为在 `redwood_location_fixes(slide)` 保存 `location_slide` 并写入 `*cb_slot = location_log_cb`（`0x101cdbf70 + slide`），待 `*(uint8_t **)(0x101cd94d0 + slide)` 非空后再设置 `logger[0xa0] = 1`（或用 GOT/hook 仅放行模块 `0x5f`），避免 `0x10072f0f4` 对非指南针模块触发断言。
  2. 重编打包刷入后抓取真实的 `CLCompass6` / `CLCompassCalibrator` / `CLGyro` / `CLDeviceMotion` 实时日志，根据实测 `magneticField` / `bias` / `level` / `gyro` 判断需要修正的是**磁力计硬磁偏置/轴向极性**、**`CLGyro`/`CLDeviceMotion` 就绪状态**，还是改用/对照 `kern.hakios.rotv`。
