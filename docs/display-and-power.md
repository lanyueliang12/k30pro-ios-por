# 显示防撕裂、OLED 息屏、触控、CPU 调频、持久化与中文界面说明

---

## 一、Command-Mode 显示防撕裂与 OLED 息屏

对应源码与补丁：
- [patches/kernel/01-display-tearing-oled-sleep.patch](../patches/kernel/01-display-tearing-oled-sleep.patch)（修改 `hakios.display.c` 与 `MiniIOMobileFramebuffer.cpp`）

### 1. 解决滑动错位与撕裂
- **根因**：此前 `fb_scan=0`、`fComposeBase=NULL`，且多个渲染线程直接写入正在被 MDP DMA 扫描的物理显存 `0x9c000000`，同时旧 `wait_copy()` 的预算大于 `lmi` command-mode 空闲窗口导致持续丢帧。
- **修复**：
  1. 默认启用 `fb_scan=1` 与 `10,368,000` 字节 staging buffer（`fComposeBase`）；
  2. 新增 `hakios_display_panel_map()`（`ml_io_map_unmappable(..., 0x6)` 即 `VM_WIMG_WCOMB` 写合并映射），在 `MiniIOMobileFramebuffer` 中创建 `fPanelAlias`；
  3. 新增独立异步线程 `copier()` / `copierMain()` 与 `fCopyLock`：`show()` 只将多图层合成写入私有 `fComposeBase` 即完成回调，由 `copier()` 在 TE 空闲窗口（扩宽至下一个 TE 前 `350 us`）将整帧线性拷贝入 `fPanelAlias` 并执行 `dsb oshst`（实测稳态 `missed=0`）。

### 2. OLED 面板开关与息屏降频
- 在 `hakios.display.c` 中实现 DSI 命令 `0x28`（Display Off）/ `0x29`（Display On）控制面板息屏与亮屏，并配合空闲 200 ms VSync 降频以压低待机功耗。

---

## 二、触控修复（FT3518）

对应源码：[patches/kernel/touch-ft3518/](../patches/kernel/touch-ft3518/)（`lmi-touch.c`、`lmi-touch-shims.c`、`lmi-touch-record.c`、`lmi-touch-timing.h`）

1. **修复 80 秒后触控永久失效**：原诊断逻辑在 `lmi_touch_thread` 中写死了 `for (int tick = 0; tick < 4000; tick++)`（`4000 × 20 ms = 80 秒`）以及连续读错 64 次 / 8 次坏帧即 `break` 退出线程；已改为无限循环并在错误计数达到阈值时归零继续，仅在内核退出回加载器时结束。
2. **轮询延迟优化 & 去掉左下角诊断方块**：`hakios_blocks()` 改为受 `lmi_touch_blocks` 启动参数门控（默认 `0` 关闭），优化空闲期轮询间隔并移除每 32 tick 冗余帧缓冲写屏障。
3. 固件头文件 `hakios.focaltech_fw.h` 不随仓库上传，本地构建时自设备提取生成。

---

## 三、CPU 三集群动态 EPSS 调频

对应补丁：[patches/kernel/02-cpufreq-epss-and-input.patch](../patches/kernel/02-cpufreq-epss-and-input.patch)（`hakios.cpufreq.c`、`hakios.input.c`）

- 默认启用 `cpufreq`（无需外部 cmdline 传参），唤醒三集群 EPSS 调频线程 `cpufreq_gov_thread()`（4 小核 `1804 MHz` / 3 大核 `2419 MHz` / 1 超大核 `2841 MHz`）。
- 与 `hakios.input.c` 联动：触摸或按键唤醒时立即将各集群拉到 `boost_row`（`800 ms` 窗口），空闲后平滑降频以降低发热与功耗。

---

## 四、Native UFS + Journaled HFS+ 实时持久化与加载器修复

对应源码与补丁：
- [patches/kernel/hakios.ufs.c](../patches/kernel/hakios.ufs.c)、[patches/kernel/hakios.ufshc.c](../patches/kernel/hakios.ufshc.c)、[patches/kernel/06-ufs-flush-on-return.patch](../patches/kernel/06-ufs-flush-on-return.patch)
- [patches/kernel/hakios_hfs_compat.h](../patches/kernel/hakios_hfs_compat.h)、[patches/kernel/hakios_hfs_iokit.c](../patches/kernel/hakios_hfs_iokit.c)
- [patches/userland/01-userland-lmi-changes.patch](../patches/userland/01-userland-lmi-changes.patch)
- [patches/loader/01-loader-screenshot-fix.patch](../patches/loader/01-loader-screenshot-fix.patch)、[patches/loader/02-loader-lmi-full.patch](../patches/loader/02-loader-lmi-full.patch)

1. **实时读写持久化**：
   - 在 `darwin` 分区划出 `[16 GiB .. 64 GiB)` 给 `/dev/ufs_darwin_var`；`hakios.ufshc.c` 中的命令白名单 `hc_refusal()` 仅放行目标 LBA 区间内的 `WRITE(10)` 与 `SYNCHRONIZE CACHE(10)`，越界写操作在硬件队列前直接拦截。
   - 集成 Apple OSS Journaled Case-Sensitive HFS+（`hfs-627.100.6`），`init.c` 支持两阶段启动复用（检测到 `/private/var/.var_initialized` 后直接挂载并跳过旧快照覆盖），退出或返回加载器前由 `hakios_ufs_flush_on_return()` 刷盘同步。
2. **加载器关键修复**：
   - **截图防复位**（`01-loader-screenshot-fix.patch`）：`oem screenshot` 经 USB 上传 10 MB 帧缓冲期间，`usb_wait()` 持续调用 `block_poll()` 响应另一核的 UFS 请求，防止掉盘复位；
   - **纯内存 / 持久化双模**：`checkpoint 61` 纯内存零写入模式（不写分区，重启回 Android）；`checkpoint 64` 挂载 `ufs_darwin` + `var_hfs=1`；
   - **`clear_misc_bcb()`**：清除 Android `reboot recovery` 留在 `misc` 分区的 `boot-recovery` 标志，避免切回 Android 时循环进加载器。

---

## 五、简体中文界面本地化（构建参考）

参考 [Liquidation0619/hakios-thyme-mi10s](https://github.com/Liquidation0619/hakios-thyme-mi10s) 的经验，在自建 iOS 系统卷（`sysimage/select-system.py` 与 `unpack.sh`）时必须同时满足两项，否则无法显示中文或图标文字会变成方框：
1. `KEEP_LANG` 中保留 `'zh-Hans'`、`'zh-Hant'`、`'zh_CN'`、`'zh_TW'`；
2. 保留字体中的 **`PingFang Medium`** 字重（桌面图标名称使用 Medium 字重，缺了会显示豆腐块方框）。
