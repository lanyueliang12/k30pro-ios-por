# App Store（LMI / iOS 16.5）移植可行性结论

- 日期：2026-12-18
- 范围：仅 **App Store 下载软件**（ipatool 工具账号登录 + 下载 + FairPlay 解密 + 安装/启动）。
- 不包含：系统「设置」的 Apple ID、iCloud、APNs、付费购买。
- 依据：4 份子代理只读报告（见 §9）；原始证据在各报告同名 `-raw/` 目录。全程未改代码、未刷机、未动设备。

---

## 1. 结论摘要

1. **iOS 16.5 的 App Store 资产齐全，可离线取证**：`system.apfs` 内含 `AppStore.app`、`appstored`、`storekitd`、`itunesstored`、`amsaccountsd`、`accountsd`、`StoreKitUIService`；20F66 共享缓存含 AppStoreDaemon / StoreKit / StoreKitUI / AppleMediaServices / Accounts / iTunesStore / AppStoreKit(Internal) 等 dylib。缓存主文件与 `system.apfs` 内字节一致（SHA-256 `f0cbc6aa…`）。
2. **页面加载 ≠ 登录/下载**：LMI 目前仅靠 `sapd` + `CoreFP` + `libhakios-mescal` 已让 App Store 目录页加载；但 `ipatool`、`installerd`、`libhakios-storeget`、`unfairplay`、`enrollment.snapshot` 都还没有。
3. **16.5 与 26/27 的 AppStore/ASD 接口大体同族、局部漂移**：`ASDPurchaseManager`、`ASDPurchaseRequest -startWithCompletionBlock:`、`ASDApp`、`ASDAppQuery`、`ASDAppLibrary` 存在；16.5 采购入口更旧（只有 `processPurchase:withResponseHandler:` / `startPurchase:withResultHandler:`），没有 `processPurchases:`/`purchaseBatch*`；`ASDAppQuery` 没有 `-initWithConditionsData:` 和 `-_sendResultsChangedWithResults:`。
4. **AMS/storefront 层漂移最大**：`inject_store.c` 的 107 条 App Store 家族 hook 中 68 条命中、16 个类缺失、23 个 selector 缺失；整类 `AMSURLRequestDecoration` 缺失，JetEngine 的 `_TtC9JetEngine12AMSKitAMSBag` 不存在（16.5 只有 ProxyBag/OverriddenAMSBag/MescalBagContract）。16.5 的 Mescal selector 与现有 `libhakios-mescal` 完全对齐，这是页面能加载的直接原因。
5. **FairPlay 两条路线都不是现成可跑**：ios-hyper 的 `unfairplay + enrollment.snapshot` 是 Apple Silicon Mac 端生成凭据、手机端离线改 IPA，**不依赖内核 FairPlay/fairplayd**；nx789j 的 `credential.bin` 是设备内安装时解密，需 Intel macOS Sequoia VM + arm64e kbsync 中继，前置重得多。LMI 当前 md0 没有两条路线所需的工具和凭据。
6. **安装链要按 16.5 改写**：ios-hyper 的 `installerd` 只用 iOS 27 的两条 `registerContainerizedApplicationWithInfoDictionaries:…` / `registerApplicationForRebuildWithInfoDictionaries:…`，没有 16.5 的 `registerApplicationDictionary:`；LMI 已有 `ipainstall` 走 16.5 经典注册，但不能直接当完整 App Store 安装器。
7. **`inject_store` 不是这次的主要目标**：现有证据表明 16.5 页面加载的瓶颈在 Mescal 签名，不在 storefront/AMS bag；优先应做 **`storeget` 层（账号页 + Get→installer）**，`inject_store` 暂不需要整体移植。

---

## 2. iOS 16.5 App Store / ASD 接口事实

### 2.1 存在的关键类

- `ASDPurchaseManager`
- `ASDPurchaseRequest`（`-startWithCompletionBlock:`）
- `ASDApp`（82 个方法；`initWithBundleID:` / `status` / `isInstalled` / 进度与 bundle 字段）
- `ASDAppQuery`（`-executeQueryWithResultHandler:` / `-observer`）
- `ASDAppLibrary`（`+launchApp:` / `+launchApp:withResultHandler:`）

### 2.2 16.5 不存在的接口

- `ASDPurchaseManager -processPurchases:…`、`-purchaseBatch*`
- `ASDAppQuery -initWithConditionsData:`
- `ASDAppQuery -_sendResultsChangedWithResults:`
- 26/27 上的若干 activity/signpost/AMSURLProtocolHandler 方法

### 2.3 账号按钮 / AppState

- `AppStore.AccountButton` 在 16.5 只出现在 Swift 元数据 `_TtC8AppStore13AccountButton`（`__swift5_types`），不在 `__objc_classname`/`__objc_classlist`；`objc_getClass("AppStore.AccountButton")` 运行期是否返回 nil **未上机验证（Unknown）**。
- 16.5 的 `AppState.framework` 是 4096 B 空壳（0 个 ObjC 类）；真正做观察的是 Swift 类 `_TtC19AppStoreKitInternal24DeviceAppStateDataSource`。

---

## 3. AMS / 账户 / storefront 事实

- AppleMediaServices 16.5 有 483 个类；26/27 点名的 29 个 AMS 关键类中 28 个存在，只有 `AMSURLRequestDecoration` 整类缺失。
- 140 条 hook 对照结果：**88 存在、15 selector 在别处、20 selector 缺失、17 类缺失**（明细在 `appstore-ios165-ams-raw/hookcheck-16.5.tsv`）。
- 缺失集中在 26/27 的网络/装饰层：
  - `AMSURLSession performRequest:completion(BLock):`
  - `AMSBag +_bagForProfile:...loadURLOverlay:`（16.5 少一参）
  - `AMSURLProtocolHandler didCreateTask:...` / `reconfigure...compressRequestBody:...`
  - `AMSCookieService getCookiePropertiesForAccount:...`
  - `AMSDaemonConnection account/security/itfe/abcServiceProxySyncWithError:` 等
- `ISAMSBagShim` 实际在 `iTunesStore.framework`，不在 `appstored`。
- 16.5 的 URLSession task 类名为 `__NSCFLocalSessionTask` / `__NSCFLocalDataTask`，不是 `__NSCFURLSessionTask`。
- **Mescal 层与 16.5 对齐**：`-[AMSMescalSession signData:bag:error:]`、`+[AMSMescal signatureFromData:type:bag:error:]`、`-[AMSMescalFairPlay signData:error:]/exchangeData:error:/isComplete` 存在；没有 26/27 的 `signData:bag:`、`signaturePromiseFromData:type:bag:`、`initWithMescalType:logKey:error:`。
- `ACAccount ams_storefront` 等 4 个、`ACAccountStore ams_localiTunesAccount` 等、`AMSBagNetworkTask` 6/6 均存在；可作为「未登录时」的轻量兜底 hook。

---

## 4. FairPlay / 凭据事实

### 4.1 ios-hyper：`enrollment.snapshot` + `unfairplay`

- 生成端：**Apple Silicon Mac**，登录同一 Apple ID 的 App Store，运行 `sudo ./unfairplay export-enrollment --output enrollment.snapshot`。
- 文件格式：`UFENRS1\0` 30 B 头 + 版本串 + `SC Info.sidb`（首 4 B 必须 `0x0007000b`）；理论 ≤1,052,958 B，实际大小 Unknown；读取要求 `mode & 0077 == 0`。
- 手机落点：`/private/var/hakios/enrollment.snapshot`（0600）；首次 GET 时 `installerd` 调：
  `unfairplay setup --enrollment … --ipa … --model-dir /var/hakios/unfairplay`
  生成模型目录（0700），之后 `unfairplay decrypt --input … --output …`。
- 方式：**下载后、安装前离线改 IPA**；不需要内核 FairPlay 钩子，也不需要 `fairplayd`；上游 README 明确“native fairplayd daemon is never launched”。

### 4.2 nx789j：`credential.bin` + 设备内解密

- 16 字节 `credential.bin = modelKey XOR 0x30`；按 `user_id:key_id` 选择器索引。
- 提取前置：Intel `x86_64` macOS Sequoia VM（OpenCore 关 SIP、Music.app 登录同一 Apple ID、Xcode lldb）+ `lipo -thin arm64e` 取 CoreFP 等 5 个切片；手机端 `prepare_arm64e_relay.py` 产生 212 B `tx=2 kbsync`；VM 端 `vm_catch_swap.py` 4 硬件断点换 kbsync + 抓 904 B keybag + ~200 KB diversity-bag；回灌手机生成 864 B `arm64e SC Info.sidb`，最后 `probe_arm64e`（上游无此 cmd，需自建）解出 16 B。
- 安装时由 `installd` finalize 钩子 → `redwood_fpdec`，依赖 `hakios_fairplay.c` 内核页解密 + `inject_fp26`/`inject_store26` + `redwood_anisetted`。

### 4.3 对 LMI 的当前事实

`/root/work/vpu-work/ramdisk-p5-sysapp14-md0` 里：
- **没有** `unfairplay`、`ipatool` 可执行、`installerd`、`enrollment.snapshot`、`credential.bin`；
- 没有 `/private/var/hakios`、`var.skel` 无 hakios 项，无 `ldid`/`unzip`，无 `/usr/local/bin`；
- 已有的只有 `bin/sapd`（8,290,672 B）+ `sapd-home/…/apple-assets-v2/{CommerceCore,CommerceKit,CoreFP,CoreFP.icxs}`、`bin/ipainstall`（141,936 B）、`bin/openbundle`（66,608 B）、`apps/IPAInstaller.app`、421 个 LaunchDaemon（含 `com.redwood.sapd.plist`）。

---

## 5. ipatool / installerd / 安装链

### 5.1 ipatool

- 参考实现固定 `majd/ipatool` commit `3b02b4c55576562f2a55284cda9db9a4411d3067`，版本串 `2.8.1-hakios`。
- `GOOS=ios GOARCH=arm64` 交叉编译；静态链接 **Unicorn 2.1.4（aarch64 guest）**；ad-hoc 签名追加 `dynamic-codesigning`（JIT 需要）。
- 补丁：`--password-stdin`、静态 storefront 表、120/180 s 超时 + `MaxConnsPerHost=1`、下载并发 4→1。
- 本机未实际构建：`external/ipatool` 只有 build.sh + patch（源码未拉取）；Go 为 1.25.5，脚本要求 1.26.8；`$XNUDEPS`/`xnu-clang` 缺失。

### 5.2 installerd

- 命令协议：`INSTALL / GET BUNDLEID SIZE / ACCOUNT / LOGIN BASE64 / KICKSTORE`，经 `/var/run/com.ioshyper.installerd.sock` 单行通信，peer 仅 SpringBoard / AppStore。
- `install()` 使用 iOS 27 的 `registerContainerizedApplicationWithInfoDictionaries:…` / `registerApplicationForRebuildWithInfoDictionaries:…`；**没有** 16.5 可用的经典 `registerApplicationDictionary:`。
- LMI 的 `ipainstall`（141,936 B，MD5 `975ab2e7…`）走 16.5 的 `registerApplicationDictionary:` / `unregisterApplication:`，并含 `heal_container_apps()`；但**不是**通用 App Store 安装器。

### 5.3 LMI 现有安装能力

- 已有：`ipainstall`、`IPAInstaller.app`（`com.anzupop.com.ios.installer`）、系统镜像内 TrollStore（`TrollStore.tar` / PersistenceHelper）、`/var/jb`。
- 缺：`ipatool`、`unfairplay`、`installerd`、`libhakios-storeget`、`enrollment.snapshot`、`libhakios-fullfsync`、`ldid`。
- App Store 侧现有 `sapd` + `libhakios-mescal` 只能让页面/目录加载，**不能下载**。

---

## 6. 后续落地的必要适配（按依赖顺序）

1. **16.5 的 `storeget` 层**：按 16.5 的实际 selector 改写 `hakios_get.m`（旧采购入口、`ASDAppQuery` 初始化/推送方式、`ASDApp` 状态位），账户页可按 16.5 AppStore 视图结构另行处理；`AppStore.AccountButton` 的 ObjC hook 需先上机验证或改视图扫描。
2. **安装器**：以 LMI 的 `ipainstall` 的 16.5 经典注册路径为基准，补 `installerd` 的安装职责（解包、ad-hoc 重签、容器、LaunchServices 注册），不要把 iOS 27 的注册调用直接搬。
3. **ipatool**：拉取源码并按 `GOOS=ios` 构建（Go 1.26.8 + Unicorn 2.1.4 aarch64），确认 `dynamic-codesigning` 与登录/2FA/下载可用；`libhakios-fullfsync.dylib` 需一起提供。
4. **FairPlay 后端**：若用 ios-hyper 路线，先在 Apple Silicon Mac（或云 Mac）生成 `enrollment.snapshot`，再接入 `unfairplay setup/decrypt`；nx789j 的 `credential.bin` 路线前置更重，不建议作为首选。
5. **路径映射**：`/hakios` → `/redwood`、`/var/hakios` → `/private/var/redwood`、socket/label 按 LMI 命名调整。
6. **镜像策略**：新建独立 `sysapp21-ramdisk.apfs` 测试；保持 `sysapp14-ramdisk.apfs` 与既有基线不动。

---

## 7. 未确定 / 需要实机验证

- 16.5 的 dyld_v1 relative method list 指向全局 selector 池，本轮未跑通池基址，因此「某类是否实现某 selector」的类级绑定为 Unknown；报告中的 selector 证据是镜像级（`__objc_selrefs` / `__objc_methname`）。
- `AppStore.AccountButton` 运行期 `objc_getClass` 是否返回对象：Unknown。
- `ipatool` 在 LMI 16.5 的 `PROT_EXEC` / JIT / keychain 实际运行边界：Unknown（未构建、未上机）。
- `enrollment.snapshot` 的实际文件大小、16.5 IPA 的兼容性：Unknown（未生成/未测）。
- `installerd` 改 16.5 后的容器注册与启动稳定性：Unknown。

---

## 8. 报告索引

- `E:\K30Pro-iOS\subagent-reports\appstore-ios165-vs26-20261218.md`
- `E:\K30Pro-iOS\subagent-reports\appstore-ios165-ams-20261218.md`
- `E:\K30Pro-iOS\subagent-reports\appstore-fairplay-route-20261218.md`
- `E:\K30Pro-iOS\subagent-reports\appstore-ipatool-install-20261218.md`
- 原始证据：各报告同目录 `-raw/`。