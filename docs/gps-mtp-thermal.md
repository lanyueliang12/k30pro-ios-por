# 交接文档 · GPS / USB MTP / 温控映射调优

> 生成：2026-12-16 23:30 (CST)
> 设备：Redmi K30 Pro（lmi / PLK110 / SM8250 / SDX55M），ADB 序列号 `169b5a81`
> 交接对象：下一个 AI / 工程师
> 用户指定范围：**只做下面 3 项（2、3、4）**。资料、方案、实现都自己查、自己定；本文件只给入口和坑。

**编号说明**：这里的 2/3/4 是 2026-12-16 精简后的新表编号，和旧 TODO 的编号不同：
- 2 = GPS / GNSS（旧 TODO 的「任务 4」）
- 3 = USB MTP（旧 TODO 的「任务 5」）
- 4 = 温控映射调优（旧 TODO「任务 1」的后续小修）

**不要做**：Metal（用户已明确冻结；桌面保持 GL）；通话相关（已验收，任何改动都不要做）；旧表里的 5 距离感应、6 视频硬解、7 Apple 生态不在本次范围。

---

## 0. 交接时状态（2026-12-16 23:30）

- `fastboot devices`：`169b5a81 fastboot`（stock bootloader）；`adb devices` 空。**上机前先确认设备，不要假设还在 iOS。**
- 最近完成的合并候选：`E:\dsh\k30pro\test-alioth-usbtherm1.xnup`（USB CDC-ACM 串口 console + thermald + thermal_probe + plist；底座 `test-alioth-usbfinal3.xnup`；kernel sha `94503195…`）。22:51 真机验收 PASS，23:19 不开串口待机也未卡死。报告：`E:\dsh\k30pro\reports\merge-20261216\MERGE-ACCEPTANCE.md`。
- 已验收、不要回退：任务 1 温控桥接、任务 2 USB 串口 console、任务 J `/var/jb` 无根越狱。详见 `E:\K30Pro-iOS\TODO-HANDOFF-20261213.md` 顶部状态更新。
- `usbtherm1` 仍是 `test-*` 候选镜像，未并入 `sat186/cell-display-v11.xnup` / `test-alioth-gl.xnup` 日常基线。
- 另一个并行会话在做 `sat187`/`native-data*`（`hakios.lmi_mdm.c`）；文件在动，别覆盖它的工作树。与本交接的三项无关。

### 必读文件

| 文件 | 用途 |
|---|---|
| `E:\K30Pro-iOS\TODO-HANDOFF-20261213.md` | 总状态与旧任务细节（顶部 2026-12-16 23:20 状态更新） |
| `E:\dsh\k30pro\reports\merge-20261216\MERGE-ACCEPTANCE.md` | USB+温控合并镜像的构建、验证、已知边界 |
| `E:\dsh\k30pro\reports\usb-serial-20261215\FINAL-SUMMARY-USB-CONSOLE.md` | USB 串口 console 完整说明；`I4-final-acceptance.md` 是原始验收报告 |
| `/root/work/hackios/RECOVERY-METAL.md` | 极长的工作日志（约 4,800 行）。用 `grep -n` 找 `温控`、`thermal`、`越狱`、`MTP`、`GNSS`；别整读 |
| `E:\K30Pro-iOS\CHANGES-MEMORY.md` | `/private/var` 实时 HFS+、越狱与数据分区背景 |
| `E:\K30Pro-iOS\BASEBAND-AUTHORITATIVE.md` | 基带权威现状（GPS/GNSS 与基带相关） |
| `/root/work/hackios/userland/src/thermald.c`、`thermal_probe.c`、`userland/com.redwood.thermald.plist` | 任务 4 的现有实现 |

### 参考仓库（只是入口，具体文件/协议/寄存器自己查）

| 路径 | 内容 / 对本任务有什么用 |
|---|---|
| `/root/work/gh-search/instantnoodle-xnu` | OnePlus 8 参考实现；GPS 首选入口：`tools/nf/modem/gnss_app_probe.m`（SDX55 同类平台） |
| `/root/work/op8-kernel` | LineageOS sm8250 内核；SM8250 下游驱动、时钟、modem/GNSS 线索 |
| `/root/work/nx789j-git` | GIT-LINCC/nx789j-hakios-ios26（红魔10 Pro，iOS 26，SM8750，60 MB）；有完整 `/private/var/mobile` USB MTP 实现、`usbcdc/`、`docs/`；MTP 首选入口 |
| `/root/work/gh-search/nx789j-hakios-ios26` | nx789j 文档子集 |
| `/root/work/jesvi-repo` | Jesvi-iOS（Exynos 990 / S20，iOS 16.5，78 MB）；`userland/src/thermald.c` 编码来源、`userland/src/inject_finder.c`（lockdownd 注入 / 本地文档令牌）、USB 参考 |
| `/root/work/usb-serial-work` | 已验收 USB 串口工作副本：`xnu/`（DWC3 + CDC-ACM + loader tap 内核，kernel `94503195…`）、`hackios/`、`pack-usb.py`；MTP 若要复用 USB gadget，从这里起步 |
| `/root/work/hackios` | 主树（`userland/src/` 温控源码；`RECOVERY-METAL.md`；参考；**另有会话在用，不要整树乱改**） |

---

## 1. 全局纪律（踩过的坑）

1. **改前备份**：`cp -a` 到 `/root/work/backups/<标签>_<HHMMSS>/`；一次只改一个变量；产物放独立目录/新 tag。
2. **不覆盖基线**：`test-alioth-usbfinal3.xnup`、`test-alioth-usbtherm1.xnup`、`test-alioth-gl.xnup`、`sat186/cell-display-v11.xnup`、`restore-sat186-ramdisk.apfs`、`test-incoming-sat172.xnup` 等都保留。新实验用新文件名。
3. **镜像链**：只用 `sat186/cell-display-v11.xnup` 自包含链；**绝不要用** `E:\K30Pro-iOS\images\cam-open.apfs`（10 月底座，会退回几周前的系统）。
4. **cmdline**：硬上限 608 B（可用 607）；必须保留 `mdm_cc mdm_msi mdm_dma_cached mdm_data mdm_diag voice_* slpi lmi_als` 等（缺了 SIM 会不识别）。`usbtherm1` 的 cmdline 是 129 B：`... gpu=1 usb=5`。打包前看 `tools/pack-metal-overlay.py` / `usb-serial-work/pack-usb.py` 的断言。
5. **绝不替换 `libredwood.dylib`**（sat186 版含本树没有的传感器子系统；替换会挂）。
6. **启动 `usbtherm1` 必须用** `E:\dsh\k30pro\output\boot-lmi-usbhandover-hungfix.img`（sha256 `a4cc8fca827dec703f3af83149b6b616c5ebf8faeec5f66ec695e8cd9a332a60`）→ `xnuloader` → `oem ramdisk` → stage `test-alioth-usbtherm1-ramdisk.apfs` → stage `test-alioth-usbtherm1.xnup` → `oem set-time <unix>` → `oem run 64`。普通 `boot-lmi-cam.img`/`live_test_runner.py` 的 loader 不认识 `usbserial`，不做 USB handover。
7. **串口 `return` 会结束运行**：内核把 USB 交还 UEFI、回到 `xnuloader`，屏幕停在最后桌面帧（这是正常收尾，不是卡死）。要留桌面就别发 `return`；要结束直接重启设备。`usbtherm1_run.py` 是自动验收脚本，最后会发 `return`。
8. **日志**：`E:\K30Pro-iOS\logs\auto_*.log` 是启动自动日志；`fastboot -s xnuloader oem log` + `get_staged` 历史上多次导致重启，谨慎。USB 串口打开时 UEFI USB（`oem log`）是停的；console 的 `sysctl` 只允许 `CTLFLAG_KERN` 项，`kern.hakios.thermal_pressure` 会返回 EPERM（用户态 thermald 读没有这个限制）。
9. **诚实标注**：没实测的不要当事实；结论要带日志/命令/退出码证据。别用 pid 判断进程身份（pid 每次启动变）。
10. **camera/基带/通话不要碰**；只做本文件的三项。

### 构建（当前 USB 内核路径）

```bash
cd /root/work/usb-serial-work/hackios
PATH=/root/work/usb-serial-work/bin:$PATH XNU_SRC=/root/work/usb-serial-work/xnu ./xnu-build.sh -k -j8
# 退出码 2 是预期的（symbolset/check_all_exports）；看 mach 是否产出：
# /root/work/usb-serial-work/xnu/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837
```

打包参考 `/root/work/usb-serial-work/pack-usb.py`（注意它会从原件读 dylib 等，读它再决定改哪份副本）。

---

## 2. GPS / GNSS

### 目标
让 iOS 的 CoreLocation 能通过内核/基带拿到 GNSS 数据（或至少给出“哪里断了 + 最小可验证下一步”的诚实结论）。

### 现有证据
- `auto_sat185_readout_20261213_162334.log`：`com.apple.locationd.registration` 查找失败 **29 次**；全日志无任何 NMEA / fix 记录。
- 以前统计的“GPS 55 次命中”是误报（`gnss` 子串和 `graft`），不要当证据。
- 硬件：SDX55M 自带 GNSS 接收器；参考实现提到 SDX55 的 GNSS 是手机 GPS。

### 自己查的入手问题
1. 读 `/root/work/gh-search/instantnoodle-xnu/tools/nf/modem/gnss_app_probe.m`，弄清它用了哪条通道（QMI LOC？QRTR？DIAG/NMEA？），需要哪些服务/端口/PDU。
2. 查 LMI 的 GNSS 走哪条：**QRTR / NMEA over DIAG / QMI LOC**。在 `/root/work/op8-kernel`、`/root/work/nx789j-git`、设备日志里找 gnss/loc/qrtr/diag 线索。
3. 看我们的 `bsd/dev/hakios.lmi_mdm.c`、`hakios.nas.c`、`hakios.qmi.c`、`hakios.mpss.c` 是否已初始化 LOC 服务；`hakios.lmi_mdm.c` 目前被并行会话改（native-data 线），先 `git status`/备份，别写冲突。
4. iOS 侧 `locationd.registration` 为什么失败：是 GNSS 驱动没起来、QMI LOC 服务没注册，还是配置/权限问题？先在日志与代码里分层定位。
5. 参考 `E:\K30Pro-iOS\BASEBAND-AUTHORITATIVE.md` 的 modem 启动顺序与“不能碰”的约束。

### 边界 / 注意
- 不要为了 GNSS 改动通话/语音已验收路径；任何 modem 初始化改动都要回归 SIM/基带/来电。
- 先做只读 probe（查询/读寄存器/读 QRTR 服务列表）再考虑写/初始化，一步一个变量。
- 设备只有一台；关机/重启历史有风险，操作前确认状态。

### 交付 / 验收
- 调研结论 + 具体入口（函数/文件/服务号/通道）。
- 可运行的最小 probe 或补丁（在副本/新镜像里）。
- 日志证据：`locationd.registration` 不再失败 / 收到 GNSS 数据或 NMEA fix；做不到就给出排除路径和下一步，不要猜。
- 回归：SIM/基带/通话、USB 串口、桌面至少不退化。

---

## 3. USB MTP

### 目标
USB 主机（Windows/Linux）能通过 MTP 访问手机 `/private/var/mobile`（先只读也行），并走通 lockdownd 的本地文档授权链路。

### 现状
- 当前没有 MTP，只能靠日志和 APFS 解包看文件。
- nx789j 有完整 `/private/var/mobile` USB MTP 实现；可用它做主要参考，但 **SM8750 寄存器层不能照搬**。
- USB DWC3 gadget + CDC-ACM 已在 `/root/work/usb-serial-work` 打通（`usb=5`，内核 `94503195…`），MTP 可能可复用当前 gadget/USB 基础（端点、配置、composite 要自己核）。

### 自己查的入手点
1. 在 `/root/work/nx789j-git` 搜 `MTP`/`mtp`/`/private/var/mobile`/`redwood_mtpd`，弄清它的组成：内核 gadget/MTP 驱动？用户态 MTP daemon？lockdownd / usbmuxd 注入？主机侧工具？
2. 读 `/root/work/jesvi-repo/userland/src/inject_finder.c`：它注入 `lockdownd`、用令牌文件 `/var/root/Library/Lockdown/jesvi-local-documents.token`（内容 `Jesvi local documents v1; no escrow keys:`），开关 `/var/mobile/Library/Preferences/org.jesvi.finder-local.disabled`。注释明确「loaded into lockdownd only; account/activation daemons retain real state」——**保持这个边界**，别碰账号/激活守护进程。
3. 我们的注入机制：内核 `kern.exec_inject` sysctl + `/etc/inject.conf`（见 `bsd/kern/kern_exec.c`，旧 TODO 给的行号约 5696，自己 grep 确认）；按 basename 精确匹配进程名。
4. MTP 协议栈可参考开源 libmtp；但要先确认 iPhone 侧 MTP 是标准 PTP/MTP 还是 Apple 私有变体（nx789j 的代码会告诉你）。
5. USB 组合：MTP 需要 bulk IN/OUT、interface/descriptor；现有 CDC-ACM 的端点/配置不一定够；考虑“单独 MTP 镜像/模式”还是 composite，一次只改一个变量。参考 `usb-serial-work` 的 `hakios.usb.c`、`hakios.usb_sm8250.c`、`hakios.usb_acm.h`。

### 交付 / 验收
- 设计说明：MTP 协议栈放哪、lockdownd 注入怎么做、授权令牌怎么来。
- 可运行实现或最小 probe；主机端能看到 MTP 设备并可列目录/读文件（先只读）。
- 验证日志与命令；回滚方案。
- 不得破坏：USB 串口（`usb=5`）、桌面 GL、基带/SIM、通话；call/来电路径绝不碰。

---

## 4. 温控映射调优

### 目标
把 `kern.hakios.thermal_pressure` 的 0..4 档映射到 iOS `NSProcessInfo.thermalState` 的 `nominal/fair/serious/critical`，避免当前“level 2 直接 critical”、以及 level 4 映射为 0 的问题。

### 现有实现与已测
- 源码：`/root/work/hackios/userland/src/thermald.c`（守护进程，`notify_set_state` + `notify_post` `com.apple.system.thermalpressurelevel`）。
- 已编译产物：`/root/work/airsw/thermald`（66,456 B，sha `802c9ff6…a624`）；plist：`/root/work/hackios/userland/com.redwood.thermald.plist`。
- 当前默认编码（jesvi 实测）：`static const uint64_t jesvi[] = { 0, 20, 30, 40, 0 };`（`--scale=port` 可切到 `0,1,2,3,4`）。
- 已实测（`auto_mprobe3_20261214_111602.log`、`auto_therm3_20261214_124824.log`、`auto_thermjb_20261214_125602.log`）：
  - 内核 level 0 → notify 0 → Foundation `nominal`
  - 内核 level 1 → notify 20 → Foundation `serious`
  - 内核 level 2 → notify 30 → Foundation `critical`
  - 候选值 1/2/3/4 直接 post 时 Foundation 读回 nominal（`thermal_probe` 在 mprobe3 只打了前几个，完整表需重测）
  - **40/3/4 的映射并未被完整实测**，不要假设。
- 内核档位语义（`bsd/dev/hakios.thermal.c`）：0 nominal / 1 moderate / 2 heavy / 3 trapping / 4 sleeping。

### 自己查的入手点
1. 读 `thermal_probe.c`：它通过 `notify_register_check` + `notify_set_state`/`notify_post` 注入候选值，再用 `[NSProcessInfo processInfo].thermalState` 读回；用它把 0/1/2/3/4/10/20/30/40… 等候选值的映射重测完整（一次一个值、记日志）。
2. 设计新映射：保证 0→nominal；1/2/3/4 各自落到合适的 fair/serious/critical（如果 Foundation 只认 20/30 这类值，就按实测可用值排；不要硬抄 jesvi）。特别避免：level 4（sleeping）映射成 0、level 2 直接 critical。
3. 修改 `thermald.c` 的 `encode()`（两套表都在里面）；评估是否需要 `--scale` 还是直接改默认。重新编译（参考 `RECOVERY-METAL.md`：需要 `-x objective-c`，链 Foundation/CoreFoundation）并生成新测试镜像（不要覆盖 `usbtherm1`）。
4. 上机用 `thermal_probe read`/完整 probe + 日志验证；可以 `rc.jobs` 里跑 probe；注意 `thermald` 由 `LaunchDaemons/com.redwood.thermald.plist` 常驻拉起（在 `usbtherm1` 已验证），不必同时用 rc.jobs 起第二份。
5. 注意 `usbtherm1` 里的 `thermald` 是 LaunchDaemon：改二进制后重新打包，或者用更新后的副本构建新 tag；测试完把 `thermal_probe` 行去掉（不要长期留在日常镜像）。

### 交付 / 验收
- 新映射表 + 修改后的 `thermald.c` / 二进制 / 新镜像（新 tag）及日志。
- 真机证据：内核 level 与 Foundation `thermalState` 的对应表（至少覆盖 0/1/2；若能在实机造到 3/4 更好）；没有崩溃/卡顿/过热降频异常。
- 说明 level 3/4 无法实测的部分；不要写“已完成”超出证据。
- 保持：USB 串口、GL 桌面、基带/SIM、通话不受影响。

---

## 5. 建议执行方式 / 交付格式

- 建议顺序：**4（最小、可独立闭环）→ 2（GPS 先调研+只读 probe）→ 3（MTP，工作量最大）**。用户指定三项都做，顺序你可按实际调整。
- 先写调研笔记（每个任务一个文件，放在 `E:\dsh\k30pro\reports\<task>-20261216\` 或类似新目录），再改代码；每个实验一个新 tag 镜像，改前备份。
- 每个任务最终要有：结论（Observed/Inferred/Unverified 分清）、改动清单（文件/哈希）、复现命令、日志证据、回滚方法、未解决问题。
- 更新 `E:\K30Pro-iOS\TODO-HANDOFF-20261213.md` 顶部状态（追加，不覆盖已有记录），并写清下一棒要做什么。
- 不要在没授权的情况下刷机/改设备；本机有多会话共用设备，上机前跑 `fastboot devices` / `adb devices`，确认没人在用。

---

## 6. 交接时设备与文件

- 设备状态（2026-12-16 23:30 检查）：`169b5a81 fastboot`；`adb devices` 无。若要在 iOS 上测，按 USB 串口文档的 hungfix loader 启动链。
- 关键镜像：
  - `E:\dsh\k30pro\test-alioth-usbtherm1.xnup` + `test-alioth-usbtherm1-ramdisk.apfs`（USB+温控合并候选）
  - `E:\dsh\k30pro\output\boot-lmi-usbhandover-hungfix.img`
  - `E:\dsh\k30pro\reports\merge-20261216\MERGE-ACCEPTANCE.md`（合并报告）
- 用户偏好：先讨论/给方案再执行；不确定的事先问；不要碰通话、Metal。
