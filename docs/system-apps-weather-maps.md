# 系统应用任务记忆

## 任务

任务 A（Apple 生态）相关：LMI（Redmi K30 Pro，SM8250，iOS 16.5）系统自带应用（天气、地图等）的可用化。

来源：`E:\K30Pro-iOS\TODO-HANDOFF-20261213.md`（任务 A）

## 当前机器状态（2026-12-17 14:25 实际检查）

- 当前停在 **Android**：`adb devices` 显示 `169b5a81 device`，`fastboot devices` 为空。
- `adb shell getprop ro.product.model` = `PLK110`；`sys.boot_completed` = `1`。
- 设备：Redmi K30 Pro（lmi / PLK110 / SM8250 / SDX55M），ADB 序列号 `169b5a81`。
- iOS 侧环境记录：iOS 16.5 / Darwin 22.5.0 / XNU `8796.121.2`。
- 最新已验证的全功能 iOS 候选镜像：`E:\dsh\k30pro\test-alioth-usbmtp3.xnup`（65,858,968 B，sha256 `8c8ac81733ec56c627518f62aace4bd6711b08b8372740e71409244f744310e1`）；当前没有运行它。
- 任务状态：未开始；截至 2026-12-13 的交接记录：Apple ID / App Store / iCloud 完全没有。
- 已有相关基础：任务 2（GPS / GNSS 与 locationd 桥接）已室内打通，室外真实卫星定位未测；任务 3（USB MTP，读写）已验收；温控映射调优已完成。
- 平台记录：iOS 桌面当前按用户决定走 GL 渲染器，Metal 冻结。

## 参考仓库 / 资料地址

- `E:\dsh\k30pro\reports\k90-system-apps.md`
- `E:\dsh\k30pro\k90-research\main` — https://github.com/iola1999/hackios-redmi-k90-annibale
- `E:\dsh\k30pro\k90-research\kernel` — https://github.com/iola1999/hackios-xnu-kernel
- `E:\dsh\k30pro\k90-research\userland` — https://github.com/iola1999/hackios-xnu-userland
- `/root/work/nx789j-git`
- `/root/work/jesvi-repo`
- `/root/work/hackios`
- `/root/work/op8-kernel`
- `/root/work/gh-search/instantnoodle-xnu`

## 子代理调研产出（2026-12-17 15:00–15:57，两轮，只读）

- 汇总索引：`E:/K30Pro-iOS/subagent-reports/SUMMARY-system-apps-20261217.md`
- 报告：`D-weather-ams-ios165.md`、`D2-sapd-deepdive.md`、`D3-weather-supplement.md`、`E-runtime-gap.md`、`E2-entitlements-amfi.md`、`F-lmi-inventory.md`、`G-web-refs.md`、`H-gpu-stack.md`（均在 `E:/K30Pro-iOS/subagent-reports/`）。

要点（每条详见索引与报告）：

- 系统 App 二进制在本机 `E:/K30Pro-iOS/images/system.apfs`（2.8 GB，/Applications 176 项）：Weather.app、Maps.app、WeatherWidget/WeatherPoster appex、weatherd、geod、gpsd、navd… 都在；DSC 在 `/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/`（43 分片 2.6 GB）。唯缺原版 /usr/libexec/locationd → lmi 用 locationd_wrap（usbmtp3 已带 com.redwood.locationd plist）。
- 较早日常镜像的启动日志里 WeatherWidget[125]、WeatherPoster[146] 已被拉起并查询 XPC（等 com.apple.locationd.synchronous 时 failed lookup）；但 Weather.app 主程序 0 次、weatherd 0 次 spawn。
- usbmtp3 overlay 420 个 LaunchDaemon 里 weatherd/geod/nsurlsessiond plist 都没有 LaunchEvents/RunAtLoad/KeepAlive（`mkjobs --rest` 把 LaunchEvents 整段 pop）→ 需为 weatherd 保留 `com.apple.nsurlsessiond-events`。inject.conf 9 行无 Weather/Maps/weatherd/geod。
- AMFI：Weather/Maps 等都是 CS_ADHOC 嵌入式签名；lmi 的 adhoc→PLATFORM_BINARY 规则下 SpringBoard 能跑 → 系统 App 预期能过签名门；缺 CS_ENTITLEMENTS_VALIDATED/CS_DEBUGGED。Weather/Maps 有 container-required=true → 容器是关键风险。
- 16.5 的 Mescal selector 面：有 `signData:bag:error:`、`signatureFromData:type:bag:error:`（同步）、`initWithMescalType:error:`；没有 `signaturePromiseFromData:type:bag:`、`signData:bag:`、`initWithMescalType:logKey:error:`。上游 ca471628（12-14）已加同步 hook，但未上机验证。16.5 Weather 二进制无 com.apple.weather.fallback 字样 → K90 的 CloudKit 兜底在 16.5 很可能没有。
- sapd 能在本机 WSL 构建：theos + iPhoneOS16.5 SDK + ld64 + ldid + clang 21 + cmake/ninja 在位，缺 Go（装 1.25.5）、ipatool 源码、Unicorn 2.1.4 tar、4 个 Apple 资产（均需联网取，未实际构建）。
- GPU：16.5 Weather/Maps 依赖 Metal（WeatherUI/WeatherMaps/VFX/VectorKit/CoreImage + libswiftMetal）。**usbmtp3 缺 /lib/libhakios.air.dylib（gl 基线才有）** → app 级 Metal 建不了管线；先补回 AIR dylib/解冻再试，按 H 报告顺序移 K90 修复。
- 外部：无 lmi 的 hackios 公开仓；上游 legacy-16.5 分支无 sapd/mescal；K90 v0.3.3（12-16）无 FairPlay/sapd 新进展。

下一步建议顺序（未执行）：A 实机只读基线（ls /Applications、launchctl、openbundle com.apple.Weather/Maps）→ B 补回 libhakios.air.dylib → C weatherd LaunchEvents 保留 → D 容器验证 → E 构建 sapd 并接 16.5 selector 转发。详见索引与 F §6.3、H §8、E §7.3、D2 R2.5。

---

## 最终完成与实机验证结果（2026-12-18 15:42）

- **纯净最终发行版**：
  - `md1` 内核与注入包：`E:\dsh\k30pro\test-alioth-vpu-p5-sysapp19.xnup`（`51,078,440 B` / `48.71 MiB`，`sha256=07556bb155bb7426fbafc1bf2b8d14e6ec6298245f43afe0e09c6955cf79b57e`）
  - 配套 `md0` 数据 ramdisk：`E:\dsh\k30pro\test-alioth-vpu-p5-sysapp14-ramdisk.apfs`（`67,403,776 B` / `64.28 MiB`，`sha256=569c891e994a56094b06b7828bfafcdc84243a71b3704afc30f276c276e3b62a`）
  - 保持 `/root/work/hackios` 上游源码树与全部历史基线镜像（`test-alioth-usbmtp3*`、`test-alioth-vpu-p5.xnup`、`test-alioth-vpu-p5-compass*`、`test-alioth-vpu-p5-e3*`）原样未改；`locationd` 未注入 `libhakios-mescal.dylib`；桌面保持 GL 渲染。

- **定位并修复的问题链**：
  1. **Weather 数据 / App Store 连接与 Mescal 签名**：构建并在 `md0` 内置 `sapd`（`127.0.0.1:8099`）+ `CoreFP.framework` + `libhakios-mescal.dylib`（由 `/etc/inject.conf` 注入 `Weather`、`WeatherWidget`、`weatherd`、`com.apple.weatherkit.authservice`、`appstored`、`itunesstored`、`amsaccountsd`、`AppStore`），配合 `weatherd` `LaunchEvents` 保留。`Weather` 主页实时温度/预报与 `AppStore` 页面加载恢复正常（`sysapp11`/`sysapp13` 实机+截图确认）。
  2. **Maps 4:1 拉伸与 3 条接缝**（`sysapp11`/`sysapp13` 已验收）：根因系 `fd6_resolve_tile`（`ALIOTH_TILE_DIRECT`）直接向线性 `IOSurface` 写入时发生排布/拉伸问题；在 `libhakios.metal.dylib` 新增 `HAKIOS_METAL_TILE_RESOLVE` 环境变量门控，并为 `Maps`（以及 `Weather`、`com.apple.MapKit.SnapshotService`）设置 `HAKIOS_METAL_TILE_RESOLVE=0`。
  3. **Weather 主界面 `SIGTRAP` 闪退及无法显示温度**（`sysapp12`→`sysapp13` 已验收）：`select-system.py`（`SKIP_EXT`）裁剪掉了系统框架内全部 `.heic` 资源，导致 `WeatherUI` Mica 动画加载 `Background-Glow-Day.heic` 等资源时 `CGImageSourceCreateImageAtIndex` 返回 `NULL` 后 `CFRetain(NULL)` 触发 `SIGTRAP`（`WeatherUI + 0x15058`）。从原包 `096-04088-082.dmg` 提取 `WeatherUI.framework/Mica/*.heic`（99 个文件，`2.5 MiB`）入 `md0` `/redwood/metallibs/WeatherUI.framework/Mica/`，更新 `sapd_runner` 持久化门控及 `liblmi-metal-inject.dylib` `NSBundle`/`NSFileManager` `.heic`/`.HEIC` 回退。
  4. **Weather 空气质量地图初始 `RenderBox` `SIGABRT` 闪退**（`sysapp14`→`sysapp15` 已验收）：`RenderBox.framework/default.pipelinelib` 与 `VectorKit.framework/iphoneos.pipelinelib` 镜像目录缺少同框架 `/private/var/redwood-metallibs/<framework>/*.metallib` 符号链接，导致 `MTLReportFailure`（`MTLLibraryErrorDomain Code=6`）。已更新 `alioth_metal_sysapp.m` 的 `newPipelineLibraryWithFilePath:error:` 自动链入对应框架全部 `*.metallib`。
  5. **Weather 主页嵌入式空气质量卡片提示“无法显示地图。”（`sysapp16`→`sysapp18` 已验收）**：实机全屏交互地图可正常显示，而主页卡片调用 `MKMapSnapshotter` 返回 `MKErrorDomain Code=2`（`MKErrorServerFailure`）。根因系 `MKMapSnapshotter` 实际交由系统 XPC 服务 `com.apple.MapKit.SnapshotService`（`/System/Library/Frameworks/MapKit.framework/XPCServices/com.apple.MapKit.SnapshotService.xpc/com.apple.MapKit.SnapshotService`）离屏调用 `VectorKit` + `Metal` 渲染，而该进程未在 `/etc/inject.conf` 与 `liblmi-metal-inject.dylib` 的 `is_sysapp` / `HAKIOS_METAL_TILE_RESOLVE=0` 白名单中。加入注入与 `.metallib` 回退后，`SnapshotService` 成功加载 `AlloyCommonLibrary.metallib` 与 `VectorKit.framework/default.metallib`，`MKMapSnapshotter` 返回 `err=none`，实机确认嵌入式空气质量地图卡片正常显示。

- **纯净回归验证（`sysapp19`）**：
  - 移除 `com.redwood.mtpprobe.plist`（关闭开机 25 秒后自动 `openbundle` 前台拉起《饥饿鲨》与 `LMIReadout`，保留 `redwood_mtpd` MTP 主服务）与 `com.redwood.sysapp_probe.plist`。
  - 引导日志 [usb_serial_sysapp19_noautolaunch_20261218_154117.log](file:///E:/K30Pro-iOS/logs/usb_serial_sysapp19_noautolaunch_20261218_154117.log) 确认：`vpu_dec_test: SUMMARY ALL PASS`、`sapd: signer ready`、`SpringBoard` 保持 GL 桌面、`WeatherWidget` / `com.apple.MapKit.SnapshotService` 均正常注册 `AliothMetalDevice`、`CRASH` 0 次、无 `mtp_probe`、无 `wmap_diag`、无前台自启 App。