# FileProvider（「文件」App）与亮度调节修复笔记

## 1. FileProvider / Safari 下载无法显示在「我的 iPhone」

### 症状
- 打开系统「文件」App →「我的 iPhone」显示“文件夹为空”，或 Safari 下载完成的 `.ipa` 无法在「下载」目录看到。
- `LocalStorageFileProvider` 日志出现：`can't resolve fid=130349 [25: Inappropriate ioctl for device]`，随后触发 `FP -1005` / `NSFileProviderErrorNonExistentItemIdentifier` 崩溃。

### 根因与修复
1. **卷类型判定**：`fileproviderd` 中 `-[FPDVolume isEligibleForFPFS:]` 默认只接受 `apfs`；通过用户态注入（见 [patches/userland/fpfix.c](../patches/userland/fpfix.c) 与 `inject.c`）对本地可写的 `"hfs"` `/private/var` 返回 `YES`。
2. **HFS+ 对 APFS `'J'` ioctl 返回 `ENOTTY`**：即使普通文件在补上 `0x40084a4a` / `0x40084a47` 后能出现，一旦访问 `Downloads` 这类 **目录（`VDIR`）**，`sub_1a0513914` → `_fpfs_pkg_dirstat` 会发出 `ffsctl(fd, 0xc0284a20, ...)`。该函数只把 `ENOTSUP(45)` 当不支持，遇 HFS+ 默认 `ENOTTY(25)` 直接报错崩溃。
3. **13 个 `'J'` ioctl 显式应答**（见 [patches/kernel/07-hfs-fileprovider-13-ioctls.snippet.c](../patches/kernel/07-hfs-fileprovider-13-ioctls.snippet.c)）：
   - 在 `bsd/hakios_hfs/core/hfs_readwrite.c` 的 `hfs_vnop_ioctl` 中显式处理 `0x40044a48`、`0x40084a4a`、`0x40084a47`、`0xc0084a5e`、`0xc0284a20`（`bzero((char *)a_data + 8, 32)`）、`0xc0204a5f` 等 13 个 `'J'` 命令；
   - **同时保留 `default: return ENOTTY`**，以免破坏 `dyld` 探测逻辑。
4. 注意 `etc/inject.conf` 存在 `512` 字节硬限制（`bsd/kern/kern_exec.c` `exec_inject_conf[512]`），编辑时不可超长。

---

## 2. 亮度调节导致 `backboardd` 软重启 (`SIGABRT`)

### 症状与根因
- 内核通过 [patches/kernel/hakios.backlight.cpp](../patches/kernel/hakios.backlight.cpp)（`AppleARMBacklight`）对接 `hakios_display_brightness()` 发送面板 DCS 亮度命令。
- 传统显示路径把 `DisplayBrightness` 存成标量 `CFNumber`，拖动并松开控制中心亮度滑块触发 `CBSliderCommitTelemetry` 时，CoreBrightness 对 `copyPropertyForKey:@"DisplayBrightness"` 的返回值直接调用 `-objectForKey:@"NitsPhysical"`，引发 `-[__NSCFNumber objectForKey:]` `SIGABRT`。

### 修复
- 在 [patches/userland/01-userland-lmi-changes.patch](../patches/userland/01-userland-lmi-changes.patch) 的 `userland/src/inject.c` 中加入 `brightness_dictionary_fix()`，hook `-[CBDisplayModuleiOS copyPropertyForKey:]`（按对应 iOS 16.5 DSC 偏移），当返回标量 `CFNumberRef` 时包装为包含 `"Brightness"`、`"Nits"`、`"NitsPhysical"` 的 `CFDictionaryRef`。
