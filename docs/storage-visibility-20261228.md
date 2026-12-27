# 储存空间显示归因修复（2026-12-28）

## 现象

「设置 → 通用 → iPhone 储存空间」中，第三方 App（微信、QQ、B站、抖音、王者荣耀等）的占用被整体归入「系统数据」，App 列表只显示少量系统 App 与个别已放行应用。

## 根因

1. `ipainstall` 把经容器安装的第三方 App 注册为 `ApplicationType = System` + `IsDeletable = NO`。
2. `+[STStorageDataManager updateAppsWithPrevious:usageBundles:skipAppRecordBlock:]` 会对每条 App 记录调用 `skipAppRecordBlock`：
   - 当 `developerType != 3`、`isDeletable == NO`、`isSystemPlaceholder == NO` 时返回 `YES`（跳过该记录）。
   - 因此第三方 App 在创建 `STStorageApp` 对象之前就被过滤，后续 `STStorageApp -userVisible` 根本不会被调用，占用被归到「系统数据」。
3. `STStorageApp -userVisible` 对 `System + 不可删` 的应用返回 `NO`；这类已创建对象同样会被归入「系统数据」。
4. HFS+ 的 `hfs_vnop_ioctl` 对 `0xc0284a20`（`_fpfs_pkg_dirstat`）曾以 `total_size = 0` 返回成功，`STMSizeOfFileTree` 快速路径直接信任该值，使 App 容器大小为 0 字节。

## 修复

### 内核（`bsd/hakios_hfs/core/hfs_readwrite.c`）

- `0xc0284a20` 返回 `ENOTSUP`（保留 `a_data == NULL → EINVAL`），让 `STMSizeOfFileTree` 回退到 `getattrlistbulk` 慢路径做真实大小统计。
- 补丁：`patches/kernel/12-hfs-pkg-dirstat-enotsup.patch`；`07-hfs-fileprovider-13-ioctls.snippet.c` 同步更新。

### 用户态 `libredwood-tweaks.dylib`（仅注入 Preferences）

- 替换 `+[STStorageDataManager updateAppsWithPrevious:usageBundles:skipAppRecordBlock:]` 传入的 block 为始终返回 `NO`，让所有 App 记录都能创建 `STStorageApp`。
- `STStorageApp -userVisible`：若原实现为 `NO`，且对象 bundleIdentifier 不属于 `com.apple.*`（或 bundle 路径位于 `/private/var/containers/Bundle/Application/`、`/var/containers/Bundle/Application/` 下）、`forceHidden == NO`、name 非空，则返回 `YES`。
- `STStorageApp -isSystemApp` → `NO`、`-isUserApp` → `YES`、`-isApple` → `NO`（对上述第三方 App）。
- 不修改 `isDeletable`，保留 `ipainstall` 的 `System` 注册保护机制。
- 完整源码：`patches/userland/inject_tweaks.c`；对原始版本的补丁见 `patches/userland/inject_tweaks_storagefix_final.patch`。

## 验证

- 最终版 Preferences 日志确认 `app visibility hooks installed`、`app-record skip hook installed`。
- `redwood: storage app visible:` 输出 **26 条**，覆盖微信（`com.tencent.xin`）、QQ（`com.tencent.mqq`）、B站（`tv.danmaku.bilianime`）、抖音（`com.ss.iphone.ugc.Aweme`）、王者荣耀（`com.tencent.smoba`）、DeepSeek（`com.deepseek.chat`）等。
- 实测大小示例：QQ `static=941850624 dyn=157179904`；Qwen `static=557867008 dyn=137359360`；Subway Surfers `static=399847424 dyn=37859328`。
- 最终版在实机打开「设置 → 通用 → iPhone 储存空间」后显示正常，第三方 App 重新归入 App 分类。

## 镜像

`image-manifest.json` / `README.md` 中对 `cam-open.apfs` 与 `preview-cam5-open.xnup` 的条目已同步为包含本修复的版本；仓库按源码边界不托管镜像二进制。
