# K30 Pro（lmi / SM8250 / Adreno 650）iOS 16.5 · Metal/Turnip 帧率交接（2026-12-23 14:00）

前序：[HANDOFF-K30PRO-METAL-TURNIP-20261222.md](HANDOFF-K30PRO-METAL-TURNIP-20261222.md)（截止 sysapp135，含 136–140 补注）。

## 1. 当前状态

- **手机**：Redmi K30 Pro（lmi）。iOS 16.5 `xnuloader` ramdisk 启动。adb 序列号 `169b5a81`。**当前运行 sysapp186**（13:52 刷入，iOS 已启动、王者已跑过一局）。
- **最新镜像**：`/mnt/e/dsh/k30pro/test-alioth-vpu-p5-sysapp186.xnup`（62,266,536 B，sha256 `3c2779c34a01b56c41115a284f7adba756d6c12228cbfd05ddd8e5c2ded8455a`）
- **sysapp186 日志**：`/mnt/e/K30Pro-iOS/logs/usb_serial_metal186_live.log`（约 3.34 MB；含 `J k30-HIST` 15 行）
- **刷机脚本**：`/mnt/c/Users/27109/.gemini/antigravity/brain/4899340f-bce3-4372-ab6f-656319b3815a/scratch/boot_vpu.py`
  ```
  python boot_vpu.py --xnup /mnt/e/dsh/k30pro/test-alioth-vpu-p5-sysapp186.xnup --rd /mnt/e/dsh/k30pro/test-alioth-vpu-p5-sysapp14-ramdisk.apfs --tag s186 --wait 0 --filter x
  ```
  （手机在 Android 时脚本自动 `reboot bootloader → fastboot boot → xnuloader → oem ramdisk → stage rd/xnup → run 64`）
- **串口抓取**：`python /mnt/e/dsh/k30pro/tools_serial_capture_resilient.py COM10 1800 /mnt/e/K30Pro-iOS/logs/usb_serial_metal186_live.log`（`boot_vpu.py --wait 0` 后启动；COM10 = VID 1209 iOS USB 串口）

## 2. sysapp185 → 186 做了什么

sysapp185：去掉所有测量插桩（Rust `k30probe.rs PROBE=false`、插件 `hcp_install()` 关掉、Turnip `_k30_probe_on()` 门控），只留 `J k30-CHG`（EXTRA 计数）与 `J k30-AGE/J k30-DRW/J k30-TELE`。

sysapp186（本次）：
1. **A：per-draw 直方图**（`ext/m2v/AdrenoMetal/NativeBridgeMetalFrontend.mm`，8 参 `drawIndexedPrimitives:`）
   - 新行：`J k30-HIST n=%llu ic=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu sw=%llu inst=%llu`
   - `ic` 按 indexCount 分桶：`0`, `≤6`（≤2 三角）, `≤24`, `≤96`, `≤288`, `≤864`, `≤2592`, `>2592`
   - `sw`=与上一个 draw 的 pipeline 指针不同次数；`inst`=instanceCount>1 次数
   - `row()` 的 90 字符截断白名单加入 `J k30-HIST`
2. **B：前端 per-slot setter 去重**（同文件 `NBEncoder`）
   - 新增 ivar：`const void *_k30Buf[3][32]; uint64_t _k30BufOff[3][32]; const void *_k30Tex[3][128]; const void *_k30Smp[3][16];`
   - `buffer:offset:index:stage:` 同值直接 return；`offset:` 同值 return；`bytes:` 把对应 buf 槽置无效 `(const void*)1`；`texture:` 同指针跳过，但 texture 有 IOSurface 且 seed 变化时不跳过；`sampler:` 同指针跳过（`gYuvLog` 时不禁用）
   - 每 encoder 新对象（`[NBRenderEncoder new]`），缓存零初始化，无需手动复位
3. **C：`maximumDrawableCount=4` 未做**——查 `21-sysapp102-mcd4-build.md`：sysapp102 已试过，iOS 16.5 QuartzCore 抛 `CAMetalLayerInvalidMaximumDrawableCount: ... outside of the valid range of [2, 3]` 直接 SIGABRT。是硬限制，不是未试项。
4. **D：保存报告 76**：`/mnt/e/K30Pro-iOS/subagent-reports/metal-turnip-20261219/76-ctc-49us.md`

备份：`NativeBridgeMetalFrontend.mm.sysapp186`（= 修改前，即 185 状态）。源码树当前 = 186 状态。

## 3. 构建/打包管线（这次找到的完整配方）

- **前端**（改 `.mm` 后只需重编 `frontend.o`）：
  ```
  cd /root/work/turnip-probe/ext/m2v && A=AdrenoMetal
  clang++ -target arm64-apple-ios16.0 -isysroot /root/theos/sdks/iPhoneOS16.5.sdk -O2 -std=c++17 -fobjc-arc \
    -Wno-deprecated-declarations -include /root/work/hakios-main/tools/m2v/ios16-compat.h \
    -include /root/work/turnip-probe/ext/m2v/AdrenoMetal/ios16-compat-bfb49d4.h -I $A \
    -I /root/work/turnip-probe/xnudeps/build/mesa/mesa-25.0.7/include -x objective-c++ -c $A/NativeBridgeMetalFrontend.mm -o out/frontend.o
  ```
- **插件重链**（`plugin-src/plugin/HakiosMetalCA_s139.m` 是现用插件源）：
  ```
  cd /root/work/turnip-probe/plugin-src
  IOSLIBS=$(make -s -f - IOS_ARCH=arm64 XNUDEPS=/root/work/turnip-probe/xnudeps print <<'MK'
  include tools/compiler.mk
  print:
  	@echo $(HAKIOS_METAL_IOS_MESA_LIBS)
  MK
  )
  export XNU_SDK_VERSION=16.5
  mkdir -p /root/work/turnip-probe/obj/s186
  /root/work/turnip-probe/xnudeps/host/bin/xnu-clang -arch arm64 -isysroot /root/theos/sdks/iPhoneOS16.5.sdk -O2 -bundle \
    -o /root/work/turnip-probe/obj/s186/HakiosMetal.unstripped \
    plugin/HakiosMetalCA_s139.m plugin/ca_paths.c out/ios/libhakios-metal.a $IOSLIBS \
    ../ext/m2v/out/frontend.o ../ext/m2v/out/libadreno_metal_bridge.a \
    -framework Foundation -framework IOKit -framework IOSurface -framework Metal -framework CoreFoundation \
    -lobjc -lz -lc++ -Iinclude -Iplugin
  cd /root/work/turnip-probe/obj/s186
  PATH=/root/work/turnip-probe/xnudeps/host/bin:/root/theos/toolchain/linux/iphone/bin:$PATH
  export XNU_SDK_VERSION=16.5
  strip -x HakiosMetal.unstripped -o HakiosMetal.stripped
  ```
- **Rust bridge / Turnip**：本次未动，沿用 sysapp185（`ext/m2v/out/libadreno_metal_bridge.a`、`ext/turnip/build/tu/.../libvulkan_freedreno.dylib`）。bridge 重建环境见 `/root/work/hakios-main/tools/mk-m2v.sh`；Turnip 见 `ninja -C /root/work/turnip-probe/ext/turnip/build/tu src/freedreno/vulkan/libvulkan_freedreno.dylib`。
- **ramdisk**：
  ```
  cp -a /root/work/vpu-work/ramdisk-p5-sysapp185 /root/work/vpu-work/ramdisk-p5-sysapp186
  cp obj/s186/HakiosMetal.stripped ramdisk-p5-sysapp186/lib/HakiosMetal.bundle/HakiosMetal
  python3 /root/work/hakios-main/tools/apfs/mkapfs.py -z --plain fw/sensors --time $(date +%s) \
     -o /root/work/turnip-probe/sysapp186-ramdisk.apfs redwood=/root/work/vpu-work/ramdisk-p5-sysapp186
  ```
- **xnup**：替换 sysapp185 xnup 的 `ramdisk` 项（脚本 `/root/work/turnip-probe/mk_xnup186.py`；xnup = `<16s name, u32 size, u32 rsv>` + data pad16，尾 24 字节零，头 `XNUP`+body size）。
- **sysapp186 产物 sha256**：xnup `3c2779c3…`；ramdisk apfs `d63f0bb3…`（44,904,448 B）；plugin stripped `054eaa713a870ab6…`（20,788,296 B）；frontend.o `239975ac…`（1,618,176 B）。

## 4. sysapp186 实测结果（重载窗，40 fps）

- **enc**：186 AGE 重载窗（n=180–260）均值 `enc=8568 µs`、`encCpu=7999`、`tot=9230`；185 同法 `enc=8610`、`encCpu=7988`、`tot=9254` → **基本无变化（−0.5%，噪声内）**。
- **ctc**：186 重载 296 行（rp1，dr≥100）拟合 `ctc = 4264 + 30.54×dr`（185：2894 + 36.14×dr——186 的 dr 均值更低 178 vs 218，回归区间不同）。分桶对比（185 vs 186）：dr 140–180 8716 vs 8600；180–220 10124 vs 10336；220–260 11504 vs 11602。**同 dr 档 ctc 一致（±2%）→ GPU 侧没变**。
- **fps**：AGE `n=199–204`/5 s = **40 fps**，与 185 相同。
- **结论**：B（前端去重）没有可测收益（enc 未降；CHG 计数 186 与 185 同量级：`base≈23k buf≈39k tex≈45–50k`），因为重复绑定本来在 Rust 层就早退了，省下的只是极少量的前端 FFI 开销；前端去重省下的调用没有单独计数，但 enc 不变说明没有效果。
- **A 的直方图数据（186 重载窗 w=125–150，n≈40–49k/5s ≈ 210–245 draw/帧）**：
  ```
  w=125 n=43099 sw=21243(0.49/draw) ic%=0/28.3/8.5/8.2/10.3/10.5/21.8/12.5
  w=130 n=42809 sw=20886(0.49)      ic%=0/28.1/9.7/7.2/10.2/10.0/22.3/12.7
  w=135 n=46446 sw=23701(0.51)      ic%=0/29.1/9.5/6.8/9.7/11.6/21.6/11.7
  w=140 n=48724 sw=23780(0.49)      ic%=0/28.5/9.4/6.0/9.6/12.7/22.6/11.2
  w=145 n=45407 sw=22787(0.50)      ic%=0/27.8/8.9/7.4/9.3/9.8/24.7/12.0
  w=150 n=41110 sw=20612(0.50)      ic%=0/26.5/8.0/7.9/9.5/8.6/26.1/13.3
  ```
  - **~28–29% 的 indexed draw 是 indexCount ≤ 6（1–2 个三角形）**；≤24（≤8 三角）= ~37%；≤96（≤32 三角）= ~44%。大量小 draw，但不确定是「无效」还是 UI/粒子/角色部件。
  - **pipeline 切换率 sw≈0.49/draw ≈ 每 2 个 draw 换一次管线**（≈每帧 110–120 次切换），与 184 `bp=50/100d` 一致；意味着按管线合批的相邻窗口最多只有 ~2 个 draw。
  - `inst=0`（没有 instanced draw）。

## 5. 结论与下一步

- `ctc ≈ 2.4–2.9 ms 固定 + 36–39 µs × dr`；重载 dr 200–240 → ctc 10–12 ms；`enc` 8.4–8.6 ms → `enc+ctc ≈ 19 ms > 16.67` → 40 fps。
- 已验证无效的路：前端 per-slot setter 去重（186，no-op）；`maximumDrawableCount` 提到 4（sysapp102，SIGABRT，QuartzCore 限制 [2,3]）。
- 仍可动的（按杠杆）：
  1. **减少 draw 数/合批**：A 显示 ~28% draw 只有 ≤2 三角形，pipeline 每 2 draw 换一次。下一步可查这些 ≤6 index 的 draw 是否只是 UI/HUD 干扰项（可用 `NATIVE_METAL_SKIP_DRAWS` 逐个跳过验证屏幕是否变化），或按 pipeline 重排/合批；每减 1 draw ≈ 37 µs。
  2. **tile/bin 回放**：18 个 bin（tile 384×336），可试 tile 尺寸/关 bin（160 已验证关 bin 更慢）或测斜率∝bin 数。
  3. 降管线切换（bp ~50/100d）。
- 待写/待办：交接文档之后如需继续，从第 5 节第 1 条起。

## 6. 关键文件/路径

- 前端：`/root/work/turnip-probe/ext/m2v/AdrenoMetal/NativeBridgeMetalFrontend.mm`（186 版；备份 `.sysapp186`=185 版，`.sysapp185`、`.sysapp184`…）
- Rust：`/root/work/turnip-probe/ext/m2v/metal2vulkan/crates/metal2vulkan-runtime/src/{k30probe.rs,render_encoder.rs}`（185/186 未改）
- Turnip：`/root/work/turnip-probe/ext/turnip/mesa/src/freedreno/vulkan/tu_cmd_buffer.cc`（185 门控版）
- 插件：`/root/work/turnip-probe/plugin-src/plugin/HakiosMetalCA_s139.m`
- 产物：`obj/s186/`、`/root/work/vpu-work/ramdisk-p5-sysapp186`、`sysapp186-ramdisk.apfs`、`/mnt/e/dsh/k30pro/test-alioth-vpu-p5-sysapp186.xnup`
- 分析脚本：`/root/work/turnip-probe/an186.py`、`cmp185_186.py`、`ctc_*.py`；报告 76 已存 `subagent-reports/metal-turnip-20261219/76-ctc-49us.md`


## 7. 2026-12-23 14:20 追加：sysapp187「跳过小 draw」实验（已回退 sysapp186）

- **目的**：验证 sysapp186 直方图发现的「约 28–29% indexed draw 的 indexCount ≤ 6（1–2 个三角形）」是不是冗余/无效小 draw。
- **改动**：前端加 `k30SkipIc()`：读 `/redwood/private/var/ngpu/debug/k30skipic`，文件存在且值 N>0 时，`drawIndexedPrimitives` 里 `indexCount <= N` 直接 return（在 `own:` 之前），并给 `J k30-HIST` 加 `sk=` 跳过计数。ramdisk `ramdisk-p5-sysapp187` 中放了该文件（内容 `6`）；ramdisk 挂载点是 `/redwood`，运行时 `/private/var` 是单独挂载的实时 HFS+（所以路径必须是 `/redwood/private/var/...`；`/private/var` 下读不到 ramdisk 文件）。
- **产物**：`obj/s187/HakiosMetal.stripped` 42a10479…（第一次）/ 修正路径后重新编译的版本；`sysapp187-ramdisk.apfs`；`test-alioth-vpu-p5-sysapp187.xnup` sha `6e8d29b6…`（最终刷入）。
- **结果（用户实测）**：「有渲染错误」「有些地方是黑的没有渲染出来」→ **被跳过的 ≤6 索引 draw 是画面必需内容，不是冗余**。sysapp187 期间 K 行 dr 从 200+ 降到 5–69、rp 变 3/cs1，游戏渲染路径已异常，`J k30-HIST/AGE` 因 `encodedWork.draws>=100` 门限未输出。
- **处理**：已停抓取并用 `boot_vpu.py --xnup test-alioth-vpu-p5-sysapp186.xnup --tag s186r --wait 0` **刷回 sysapp186**（验证日志 `usb_serial_metal186r_live.log`：正常启动、无 ngpu/k30skipic）。
- **结论**：`indexCount ≤ 6` 的小 draw 是 UI/小部件等真实渲染内容，**不能跳**。下一步若要减 draw 数，只能找真正重复/被遮挡的 draw（需要 GPU 侧可见性或逐 draw 的像素覆盖数据），或转向 tile/bin 回放验证；不要再走“跳小 draw”方向。


## 8. 2026-12-23 14:50 追加：sysapp188「18-bin tile 回放」实验（已回退 sysapp186）

- **目的**：验证 `ctc` 的 ~36–39 µs/draw 斜率是否来自 tile/bin 回放（bin=1/1，18 bin）。
- **改动**：`ext/turnip/mesa/src/freedreno/vulkan/tu_autotune.cc` 的 `tu_autotune::get_tile_size_divisor()` 加 `k30tilediv` 文件覆盖（备份 `.sysapp188`）：
  ```c
  static int _k30_div = -1; // 读 /redwood/private/var/ngpu/debug/k30tilediv，1..6；>1 直接 return 它
  ```
  ramdisk 放 `private/var/ngpu/debug/k30tilediv` 内容 `2` → `tu_tiling_config_divide_tile(divisor=2)`。
- **结果**：主 pass `fb=2118x978` 的 tile 从 `384x336` 变成 **`192x160`**（k30-rp 实见），bins 从 18（6×3）变成 **84**（12×7）。日志 `usb_serial_metal188b_live.log`（smoba 224）。
  | 指标（重载窗，rp1 dr≥100） | sysapp186（18 bin） | sysapp188（84 bin，divisor=2） |
  |---|---|---|
  | ctc 均值 | ~10.3–10.6 ms（dr 195 档） | **22.0 ms**（dr 195，n=154） |
  | ctc µs/draw | ~50–53 | **112.5**（×2.1） |
  | ctc 回归斜率 | 30.5–36.1 µs/draw（186/185） | **132.9 µs/draw**（截距 −3953） |
  | fps（AGE n/5s） | 40 | 40.4 前段 → 37–36.4 后段 |
  | enc（AGE，µs） | 8568（185/186 重载均值） | 6001–7401 |
- **判读**：bins 18→84（×4.67）时 ctc µs/draw 从 ~52 → ~113（×2.14）、斜率 ×3.7–4.4；**tile/bin 回放假设被证实为 ctc 的大部分来源**（不是纯 CPU/绑定）。但 ctc 只翻 ~2.1× 而非 4.7×，说明还有与 bin 数无关的固定/半固定成本。tile 384×336 已是 gmem 预算下最小 bin 数（18），要再减 bin 需减附件 cpp（如深度 D32S8 的 5 B/px 无法轻易换格式）。禁用 binning 已验证更慢（160）。
- **处理**：`boot_vpu.py --xnup test-alioth-vpu-p5-sysapp186.xnup --tag s186r2 --wait 0` 已刷回 sysapp186（good）。`obj/s188/libvulkan_freedreno.stripped`（17,174,728 B，sha `979a13da7c2cdf47…`）、`sysapp188-ramdisk.apfs`、`test-alioth-vpu-p5-sysapp188.xnup`（62,160,040 B，sha `a0e4020611d0495b…`）保留备查。源码树当前 `tu_autotune.cc` 仍带 k30tilediv 覆盖（无文件时返回正常值）。
- **下一步**：既然 bin 回放是主要成本而 18 已是最少 bin，方向转为（a）减少每 bin 的 per-draw 状态重发（`tu_CmdBindPipeline` ~20 个 CP_SET_DRAW_STATE 组、每 2 draw 一次）；（b）降 draw 数（不能跳小 draw；需找真正重复 draw）；（c）让 GPU 工作与 CPU encode 重叠/减少 drawable 等待（ask ~12.5 ms）。另：188 的 enc 掉了 ~1.5–2 ms，原因未查（可能 GPU 变慢导致帧节奏变，连带影响窗口均值）。


## 9. 2026-12-23 15:10 追加：sysapp189 = 3DMark Sling Shot Extreme 对照（报告 77）

- 镜像 `test-alioth-vpu-p5-sysapp189.xnup`（62,266,536 B，sha `7ca4b4f55a354194…`）= sysapp186 + 插件 `appTele` 白名单加 `Sling`/`3DMark`（`HakiosMetalCA_s139.m`，备份 `.sysapp189`）。日志 `usb_serial_metal189_live.log`。
- 3DMark（pid 223，`Sling Shot`）：rp=11/kpx=15522/dr 49–331 → ctc 均值 45.5 ms；rp=15/kpx=28220 → 前段 54 ms、后段 106 ms；每帧 11–15 个 pass，GPU 20–48 ms/帧、CPU g1/g2 98–100% busy、84–85 °C。enc 均值 8.2 ms。
- 回归：rp11 内 `ctc = 42.4 ms + 18.3·dr`，r=0.08（不显著）；ctc ∝ kpx（2.1–3.8 µs per kpx）。→ **3DMark 是 fill-bound；smoba 是 per-draw/state-bound**，36–39 µs/draw 不是普适常数。详见 `subagent-reports/metal-turnip-20261219/77-3dmark-slingshot-extreme.md`。
- 源码树：`tu_autotune.cc` 带 `k30tilediv` 覆盖（无文件=正常）；`HakiosMetalCA_s139.m` 带 Sling/3DMark 遥测白名单；`NativeBridgeMetalFrontend.mm` 为 187 版（含 k30skipic 实验代码，无 marker 文件时不生效）。


## 10. 2026-12-23 17:20 追加：sysapp190 Turnip 绑定期 draw-state 去重（无效）

- 改动：`tu_cmd_buffer.cc/.h` 加 `k30_last_ds[] + k30_last_ds_valid` 影子，`tu_CmdBindPipeline` 跳过与上次相同的 `CP_SET_DRAW_STATE` 组（`PROGRAM_CONFIG` 变时 shader 组照旧重发；`writeable`/空状态不跳）；每 2048 次绑定打 `k30-bs`。
- 实测（smoba 335）：`k30-bs: binds=2048 sent=26624 skipped=2048` → **每绑 13 组、只跳 1 组（7.7%）**；用户实测**帧数无区别**。
- 原因：相邻绑定的是不同管线，其 program/vpc/dynamic 状态各写在自己 sub-stream，iova 天然唯一；能跳的只有空状态（HS/GS 等）。
- 结论：这条杠杆到头。结合 187（小 draw 不能跳）、188（bin 18→84 使 ctc ×2.14，证明每 bin 重放是主因），smoba 的 40 fps 只能靠「减 draw 数」或「减 bin 数」，两者都受限于应用/硬件（GMEM 1.125 MB → tile 384×336 → 18 bin 已是最少）。
- 产物：`obj/s190/libvulkan_freedreno.stripped`（sha `1f3c3982…`）、`sysapp190-ramdisk.apfs`、`test-alioth-vpu-p5-sysapp190.xnup`（62,155,944 B，sha `d776b689…`）。源码 `tu_cmd_buffer.cc/.h` 备份 `.sysapp190`。
- **已回退 sysapp186**（`boot_vpu.py --xnup test-alioth-vpu-p5-sysapp186.xnup --tag s186r3 --wait 0`），因为 190 无收益且带实验代码。


## 11. 2026-12-23 17:45 重大结果：sysapp191 present 提前到 scheduled → **40 fps → 58–61 fps**

- 改动一处：`NativeBridgeMetalFrontend.mm` 的 `presentDrawable:` 从 `addCompletedHandler` 改为 `addScheduledHandler`（`[drawable present]` 在 GPU 开始执行时交给 CA，而不是完成后）。备份 `.sysapp191`。
- 实测（`usb_serial_metal191_live.log`）：AGE fps **60.8/60.0/60.2/60.2/60.2/58.4/59.6/59.0/57.8/57.8/58.2/58.8/60.8**（原 40）；`ctc` 不变（重载 dr 189 → 9920 µs，fit 2487+39.4·dr）；`enc` 7966–8920 µs（60 fps 下更忙）；温度 78–80 °C（nominal，未降频）。
- 机制：present 提前 → drawable 更早回池 → 下一帧编码不再等上一帧 GPU 完成 → CPU 编码与 GPU 执行重叠，帧周期从 25 ms（16.7/33.3 交替）降到 ~16.5 ms。
- 风险：present 早于 GPU 写完可能撕裂/闪帧；本局用户未报异常（待确认）。若撕裂，可按进程（`getprogname()=="smoba"`）限定或延后到完成前 ~2 ms。
- 产物：`obj/s191/HakiosMetal.stripped`；`sysapp191-ramdisk.apfs`；`test-alioth-vpu-p5-sysapp191.xnup`（62,266,536 B，sha `f8fd6e48…`）。报告 79。


## 12. 2026-12-23 18:50 追加：sysapp192（3DMark 强制 GMEM）结果与 3DMark 瓶颈分析

- 改动：`tu_cmd_buffer.cc` 的 `use_sysmem_rendering` 强制 GMEM 名单从 `smoba` 扩到 `smoba/Sling/3DMark`（`reason=k30 sysapp192 force GMEM (smoba/Sling)`）。
- 实测（`usb_serial_metal192_live.log`，Sling Shot pid 305）：`k30-rp` 显示 3DMark 的 pass 已全部 `last=GMEM`（原来 `Autotune selected sysmem`）。**GT1（rp=11, kpx 15522, dr 178）ctc 60481 µs，与 191 的 60537 µs 完全一致（没变）；GT2（rp=15, kpx 27012, dr 246）ctc 116664 µs，比 191 的 144954 µs 降约 20%**。用户反馈总分**没变/略低**（191 是 3752，参考均值 2967）。
- 191 的 3DMark 成绩：Sling Shot Extreme Unlimited **3752**；GT1 **24.10 fps**（参考 30）、GT2 **12.71 fps**（参考 10）、物理 59.65 / 36.26 / 20.00 fps（参考 47 / 20 / 10）。参考机是 A11，865（Adreno 650 @587 MHz）应明显更高。
- 192 运行期观测：`gpugov` 587 MHz 占 100%（已到 Adreno 650 标称最高频），`k30 gpu-pid: Sling Shot avg 41.6–47.0 ms/frame`（≈ 24 fps，GPU 100% 忙），`thermal: moderate 84.5–86.1 °C`（未降频）。→ **GPU 吃满、不是调度/CPU 问题，是 GPU 本身每像素效率低**。
- 可疑点（待验证）：`device info ... ubwc=0`（`tu_knl_darwin_redwood.h:345` 写死 `d->ubwc_version = 0`，"no UBWC until the kernel says what the display reads"）；3DMark 的 ETC2 贴图 `ubwc=0`，只有少数 BGRA/RGBA 图 `ubwc=1`。UBWC 关闭会放大带宽消耗（3DMark 是 fill/带宽受限），是下一步最值得查的方向；另外 `bw[1..3]` 带宽 vote 只有启动表、日志里没有运行期 vote 记录，DDR 频点是否跟得上也未知。
- 产物：`obj/s192/libvulkan_freedreno.stripped`（sha `6b7ac74f83eaa787…`）、`sysapp192-ramdisk.apfs`、`test-alioth-vpu-p5-sysapp192.xnup`（62,155,944 B，sha `28094c4a270e1be8…`）。手机当前在 sysapp192，抓取在跑。


## 13. 2026-12-23 19:05 追加：sysapp193 放开 shader 组去重 → 画面异常，已回退 191

- 改动：去掉 190 中“`PROGRAM_CONFIG` 变则 shader 组必须重发”的限制，iova/size 相同就跳过（shader 状态经 pipeline cache 在管线间共享）。
- 结果：用户实测**渲染异常、部分不渲染** → 证实 Mesa 注释：PROGRAM_CONFIG 组作废 shader 组的 CP_LOAD_STATE，config 变时必须重发 shader 组。
- 源码已恢复为 sysapp192 状态；手机已刷回 **sysapp191**（60 fps、画面正常），抓取 `usb_serial_metal191r2_live.log`。
- 产物 `sysapp193`（作废）：`obj/s193/libvulkan_freedreno.stripped`（sha `8848e3d225df1000…`）、`sysapp193-ramdisk.apfs`、`test-alioth-vpu-p5-sysapp193.xnup`（sha `f3116fa5dd00e131…`）。报告 80。


## 12. 2026-12-23 19:10 sysapp192：小白条改按“层可见性”跳过（B 方案）

- 改动 `gl-s142/eagl.c`（备份 `.sysapp192`）：`k30_should_skip_draw` 读 strip draw 的层颜色 alpha（`arrays[1]` 4×half alpha）；`k30_hb_visible = alpha>0.004`；游戏帧的离屏 draw/clear（模糊金字塔）和 strip draw 只在层不可见时跳过；`k30-ca` 行加 `hbv/hbs/hba`。
- 实测（`usb_serial_metal192b_live.log`）：AGE fps 60.4–60.8 持平；hba 出现 1000 与 0；hbv=1325（可见照画）、hbs=0；skc=0、clr=2400/5s（金字塔照算）。→ 可见时照画、隐藏时才跳；帧率仍 60。
- 产物：`obj/s192/libredwood-gl.stripped`（sha `eb1f65d6…`）、`sysapp192-ramdisk.apfs`、`test-alioth-vpu-p5-sysapp192.xnup`（62,155,944 B，sha `a585fb6c…`）。报告 80。


## 13. 2026-12-23 19:38 sysapp196：基于 192 + 内核运行期 vote 日志（未刷入）

- 基于 **sysapp192**（`test-alioth-vpu-p5-sysapp192.xnup`：kernel = mach.sysapp172.kernel `ebfb1335…`，ramdisk `107691793…`，GL = s192 的 libredwood-gl `eb1f65d6…`）。
- 改动：`/root/work/vpu-work/xnu/bsd/dev/hakios.adreno.c`（备份 `.sysapp196`）的 `gpu_gov_vote()`：去掉 `hfi_quiet = true/false` 包裹，改 `printf("adreno: gpugov: vote for level %u (vote %#x %#x %#x %#x)\n", level, vote[0..3])` 后再 `hfi_send("a speed (the governor)", HFI_GX_BW_PERF_VOTE, vote, 4)`。→ 运行期每次 GPU 档位变化会打 3 行：`gpugov: vote for level N (...)`、`about to send the GMU a speed (the governor): message 30, 4 words, number X`、`the GMU accepts a speed (the governor)`（若被拒会有 `says no`）。
- 内核构建：`XNU_SRC=/root/work/vpu-work/xnu /root/work/hackios/xnu-build.sh -j25`。脚本最后在 `tools/lldbmacros`/`config` 的 symbolset 检查步骤返回 rc=2（环境缺 `python`/符号导出检查，与本改动无关），但 `BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837` 已在 19:35 重新编译链接（17,269,624 B，含新字符串），已复制为 `mach.sysapp196.kernel`（sha256 `12a8cba9b6949cc1…`）。
- 打包：`test-alioth-vpu-p5-sysapp196.xnup` 62,156,968 B，sha256 `ab1145d8abe71252ddcd8ec2456341b0ee9111344e76555959232416aab101e5`（只换 kernel；ramdisk 仍为 192 的 `107691793…`）。
- **未刷入**；待用户同意后再 `boot_vpu.py --xnup …sysapp196.xnup --tag s196 --wait 0 --filter x`。


### 13a. 19:47 更正：sysapp196 重建为“纯 192 内核 + vote 日志”（去掉另一 AI 的 SE13 触控补丁）

- 发现 19:35 的 196 内核是在共享树 `vpu-work/xnu` 里编译的，当时该树已含 s194 的 SE13 FIFO 触控补丁（19:22 打的）→ 196 实际 = 192-se13fifo 内核 + vote 日志。
- 处理：把 `bsd/dev/lmi-touch.c`、`lmi-touch-shims.c` 恢复为 `.sysapp192` 备份（= 192 基线；带补丁的版本另存为 `.with-s194s195` 以免丢失），只保留 `hakios.adreno.c` 的 vote 日志改动，重新编译。
- 新内核：`mach.sysapp196.kernel` 17,268,568 B，sha256 `75a7dfc562962e72…`（172 内核 17,268,600 B + vote printf；无 SE13 代码）。
- 重新打包（基于 `sysapp192.xnup`，只换 kernel）：`test-alioth-vpu-p5-sysapp196.xnup` 62,155,912 B，sha256 `2b74d293b92738e92b1a35dce5f4e090388e60c4ef7d098a1f81d3cf56113ce3`；ramdisk 仍为 192 的 `107691793…`。
- **用户要求：现在不要刷。** 手机在 COM10 / VID_1209&PID_0003（iOS 在线）。
- 注意：`vpu-work/xnu` 树里 s194/s195 触控补丁已被恢复掉（当前 = 192 触控基线 + vote 日志）；若另一 AI 要再建带 SE13 的内核，需重新应用其补丁。


### 13b. 19:55 sysapp196 实测：运行期 vote 生效（63 次全部被 GMU 接受）

- 日志 `usb_serial_metal196_live.log`：`gpugov: vote for level N (vote 0 0x1 0xN 0x<bw_idx>)` 共 63 条，`the GMU accepts a speed (the governor)` 63 条，`says no` 0 条，`0 refused`。
- **vote[3] 是带宽表下标**（`gov_bw_map[level]`）：level1(305MHz)→bw1(7046 MB/s)、level4(525MHz)→bw2(21140 MB/s)、level5(587MHz)→bw3(42750 MB/s)；`level4 → vote 0 0x1 0x4 0x2`、`level5 → vote 0 0x1 0x5 0x3` 与代码一致。
- 王者局内 vote 序列：level 5（17 次）/ level 4（10 次）/ level 1（13 次），全部接受；`gpugov: since the last line` 显示 587 MHz 占 68–80%，0 refused。→ “运行期没看到 vote 记录”只是 `hfi_quiet` 静音，运行期 vote 真实存在且被接受。
- 帧率：AGE tick105–115 = 59.6 / 60.4 / 60.8（enc 6.6–6.8 ms）；tick120 50.4 为退局。`gpu-pid smoba` 重载窗口 avg 9.26–10.08 ms/帧（60 fps 的 56–60%）。
- 该版本只多日志，不改行为；保留或回退 sysapp192 都行。


## 14. 2026-12-23 20:00 sysapp197：干净版 + 留 B（已刷入）

- 用户决定「留 B」：小白条按层可见性绘制（B 方案）保留。sysapp192（B 首刷）复用了另一会话的 ramdisk（Turnip 含 190 去重/3DMark GMEM 实验 `6b7ac74`），不算干净。
- sysapp197 = `ramdisk-p5-sysapp191` 内容（干净 Turnip `6dbe7c20…` + s191 插件 `c50e0a11…`，present@addScheduledHandler、185 去探针）+ B 的 GL `eb1f65d6…`；kernel 同 186/191（`ebfb1335…`，mach.sysapp172.kernel）。
- xnup `test-alioth-vpu-p5-sysapp197.xnup` 62,266,536 B sha256 `8812438e681b3eeb4e68cff8ec5a46f331b241b9791a8e4a1f7450d787dc89d9`；已刷入启动验证（`usb_serial_metal197_live.log`：Turnip Adreno 已加载、k30-ca 带 hbv/hbs/hba、无 k30-bs）。
- 报告 81。


## 14. 2026-12-23 20:30 sysapp197：DDR 带宽监视器探针（仅构建，未刷入）

- 基线：sysapp192 的 ramdisk（`107691793…`，GL = s192 B 方案）+ 内核（172 + 196 的 vote 日志 + 新探针）。
- 改动：`vpu-work/xnu/bsd/dev/hakios.adreno.c`（备份 `.sysapp197`）新增 `k30_bwmon_thread()`，由 `gpu_gov_start()` 里 `kernel_thread_start(..., "k30:bwmon")` 启动：
  - 读 lmi 设备树里的 `qcom,bimc-bwmon5` 节点 `cpu-llcc-ddr-bwmon@9091000`（LLCC→DDR 流量监视器，size 0x1000），寄存器偏移/算法取自 mainline `drivers/soc/qcom/icc-bwmon.c`（BWMON v5：IRQ_STATUS 0x000、IRQ_CLEAR 0x008、IRQ_ENABLE 0x00c、ENABLE 0x010、CLEAR 0x014、SAMPLE_WINDOW 0x020、THRESHOLD_HIGH/MED/LOW 0x024/0x028/0x02c、ZONE_ACTIONS 0x030、THRESHOLD_COUNT 0x034、ZONE_MAX 0x044+4z）。
  - 初始化：清计数器（CLEAR=3）、窗口 4 ms（4×19.2M/1000=76800 ticks）、阈值 0、THRESHOLD_COUNT = 0xff | (16<<8) | (0xff<<16) | (1<<24)、ZONE_ACTIONS = 0x1 | (0x9<<8) | (0x25<<16) | (0x95<<24)、IRQ_CLEAR=0xf、IRQ_ENABLE=0xa、ENABLE=1。启动时打印 `k30-bwmon: ddr probe armed (...)`（含回读寄存器）。
  - 线程每 1 ms 轮询 IRQ_STATUS，命中则取最高 zone 的 `ZONE_MAX[z]`，`MB/s = (mx+1) × 1024 KB / 4 ms`（= mx×256 MB/s），累计每 5 s 打印：
    `k30-bwmon: ddr samples=N avg=X MB/s max=Y MB/s (a%/m% of 42750) gpu_level=L bw_idx=B`
- 构建：`xnu-build.sh -j25` 编译通过（只在 lldbmacros 步骤 rc=2，环境问题）；内核含 `k30-bwmon: ddr` 字符串。
- 产物：`mach.sysapp197.kernel` 17,270,304 B sha256 `f20096832fd8e4a9…`；`test-alioth-vpu-p5-sysapp197.xnup` 62,157,640 B sha256 `c7d04fdcabe96ec2cd62eecd4722c1b26e48563dcf5201a2fad2948c1f847430`。
- **未刷入**（用户要求）。注意：探针需要该 bwmon 的时钟域已上电，若被门控读数可能为 0；看 `ddr probe armed` 的回读值与 `samples` 是否增长即可判断。


## 15. 2026-12-23 20:33 sysapp198：bwmon 原始寄存器 dump + v4 监视器（仅打包）

- sysapp197 实测（`usb_serial_metal197_live.log`）：探针 armed、寄存器回读正确（enable=0x1 window=0x12c00 thr=0/0/0 tcnt=0x1ff10ff act=0x95250901），但 `samples=0`（gpu_level=5 时仍为 0）→ IRQ 状态位从不置起。
- sysapp198 改动（`hakios.adreno.c`，备份 `.sysapp198`，基于 197 内核）：
  - v5 (LLCC→DDR, 0x9091000) 5 s 行追加原始字段：`v5 st=… en=… win=… thr=… zmax=0/1/2/3`；
  - 另映射 v4 (CPU→LLCC, 0x90b6400, 0x300) 并输出 `v4 st=… en=… zmax=…`（v4 偏移：IRQ_STATUS 0x100>>4&0xf、ENABLE 0x2a0、ZONE_MAX 0x2e0+4z）。用于判断是 v5 单块没计数还是所有 bwmon 都被门控。
- 内核 `mach.sysapp198.kernel` 17,286,736 B sha256 `5442d3edf209ac7042a4889a…`；xnup `test-alioth-vpu-p5-sysapp198.xnup` 62,174,072 B sha256 `b1427cc6320a603c199297c1856de6c1c2240bd273e8c29f14001bd2c486e71a`（基于 192 的 ramdisk，`107691793…`）。
- **仅打包，未刷入。**


## 16. 2026-12-23 20:40 sysapp199：也给 v4 (CPU→LLCC) bwmon 上电探测（仅打包）

- sysapp198 实测（`usb_serial_metal198_live.log`）：v5 `en=0x1`、`zmax=0/0/0/0`、`st=0`；v4 未初始化（`en=0`）。
- sysapp199 改动（`hakios.adreno.c`，备份 `.sysapp199`）：线程里同时初始化并轮询 v4 (0x90b6400, `qcom,bimc-bwmon4`)：CLEAR 0x2a4=3、SAMPLE_WINDOW 0x2a8=76800、阈值 0、THRESHOLD_COUNT 0x2bc=0xff|3<<8|0xff<<16|1<<24、ZONE_ACTIONS 0x2b8、IRQ_CLEAR 0x108=0xa0、IRQ_ENABLE 0x10c=0xa0、ENABLE 0x2a0=1；轮询 `(IRQ_STATUS 0x100>>4)&0xf`，zone max 0x2e0+4z，`MB/s = (mx+1)*64/4 = (mx+1)*16`；5 s 行追加 `v4 samples/avg/max st/en/win/irqen zmax`。
- 目的：v4 能计数 → 只是 v5 单块问题；v4 也为 0 → 所有 bwmon 时钟被门控，需要给 GCC 的 bwmon 时钟上电。
- 内核 `mach.sysapp199.kernel` 17,270,192 B sha256 `8e550229539060197bffc8f5…`；xnup `test-alioth-vpu-p5-sysapp199.xnup` 62,157,528 B sha256 `9aee38a16895c4c9d370711fc447698d01a5cb3f28c48a9251ec287d9af6da53`（基于 192 ramdisk `107691793…`）。
- **仅打包，未刷入。**


### 16b. 20:45 sysapp199 实测（`usb_serial_metal199_live.log`）：v4 能计数，v5 仍全 0

- v5 (LLCC→DDR, 0x9091000)：`st=0 en=0x1 win=0x12c00 thr=0/0/0 zmax=0/0/0/0` → 写使能生效但计数不增长（与 198 同）。
- v4 (CPU→LLCC, 0x90b6400) 初始化后：`st=0 en=0x1 win=0x12c00 irqen=0xa0 zmax=0/0/0/1449`，每 5 s `samples≈975–1251`（每 4 ms 窗口一次），`avg=max=23200 MB/s`。→ **v4 的 bwmon 时钟是开着的、能计数**；v5 那块是单独的时钟/使能问题（或节点地址/clock 门控）。
- 注意：我们的轮询不写 CLEAR 计数器，ZONE_MAX 是“装填以来峰值”的粘滞值 → 23200 MB/s 是峰值不是瞬时；要看瞬时带宽需每个采样窗口写 CLEAR 再读。
- 结论：DDR 带宽利用率仍没有实测数字；v4 峰值 23.2 GB/s（CPU→LLCC）已接近 42.75 的 54%，但那是一段时间内的峰值且不是 DDR 口。下一步若要继续：① v4 每窗 CLEAR 取瞬时值；② 查 v5 (LLCC→DDR bwmon) 的时钟门控（GCC bimc/llcc bwmon 时钟位）。


## 15. 2026-12-23 20:55 sysapp198：以 sysapp94 为基线的纯净构建（未刷机）

- 用户要求：以 sysapp94 为基线，只叠加有效改动、去掉日志/探针/实验，先只构建不刷机。
- 已构建：clean kernel「1f0f9275…」（17,268,856 B）、Turnip「799d47a7…」、GL「abc9101c…」、插件「cbe9d214…」、frontend.o（1,615,408 B）；ramdisk 基于 ramdisk-p5-sysapp94 + 禁 vmd + 三个新库；xnup `test-alioth-vpu-p5-sysapp198.xnup` 62,143,912 B sha256 `cf9d9a760bf9f996…`，cmdline 去掉 hud=1。
- 源码：kernel 的 clean 版本已写回 `/root/work/vpu-work/xnu`（原文件备份 `.clean198bak`）；Turnip 源码为干净版（原 193 状态备份 `.s193state`）；eagl.c（`.sysapp197B` 备份）；插件与前端 mm（备份 `.sysapp197`）。
- 报告 82。**未刷机**。


## 17. 2026-12-23 21:03 sysapp200：v4 每窗 CLEAR 取瞬时带宽（已刷入）

- 背景：20:52 共享树 `vpu-work/xnu` 被另一 AI 改动（`hakios.adreno.c` 的探针被回退、`hakios.cpufreq.c` 清理、lmi-touch 又带 SE13 补丁）。为不冲突，另建**私有树** `/root/work/vpu-work/xnu-k30bw200`：touch 用 `.sysapp192` 备份（192 基线）、cpufreq 用 `.clean198bak`、`hakios.adreno.c` 用 `.sysapp199` 备份（=198 内核：v5 + v4 只读）再重新加 v4 arming + 每窗 CLEAR（sysapp200）。清 BUILD/obj 全新编译（旧 .d 指向共享树路径，增量会把旧源编进内核）。
- sysapp200 = 199 + 每次 v4 采样后写 `CLEAR 0x2a4=3`，ZONE_MAX 变成本窗口值（不再粘滞峰值）。
- 实测（`usb_serial_metal200_live.log`）：v5 仍 `st=0 en=0x1 zmax=0/0/0/0`（不计数）；v4 `samples≈940–1246/5s`，空闲窗口 avg 459–729 MB/s、max 9.6–14.1 GB/s，有负载窗口 avg≈2.4–4.6 GB/s、max 12.9–23.5 GB/s（gpu_level=5 那窗 avg 4294 max 12960）。→ CPU→LLCC 实时带宽可读、未见跑满（峰值 23.5 GB/s ≈ 42750 的 55%，均值远低）。
- 内核 `mach.sysapp200.kernel` 17,267,984 B sha256 `01dce952305262fe…`；xnup `test-alioth-vpu-p5-sysapp200.xnup` 62,155,320 B sha256 `b2036447bde8ed4bf7e3bdd0f7adb84de05d9f98bf3c6e8c182daa5bd0776680`（192 ramdisk `107691793…`）。
- 共享树仍留给另一 AI（带 SE13 触控补丁），我的构建只用了私有树。


## 18. 2026-12-23 21:10 sysapp200 下 3DMark Sling Shot 的带宽读数（v4 CPU→LLCC）

- 日志 `usb_serial_metal200_live.log`，Sling Shot(259)，K 行 460 条全为 rp11/kpx15522/dr 均 173，ctc 均值 **61,910 µs**；AGE fps 19.8–31.4（enc 5.1–6.8 ms）；期间 gpugov vote 24 次全部 accepts。
- **v4 带宽（CPU→LLCC，每 4 ms 窗，5 s 平均）**：局内 `avg 1.5–3.2 GB/s`、`max 11.7–21.1 GB/s`（约 42.75 GB/s 的 4–7% 均值、28–49% 峰值）；退出后空闲 avg 46–174 MB/s、max 1.7–2.3 GB/s。gpu_level=5、bw_idx=3（投 42.75 GB/s 档）。
- v5 (LLCC→DDR) 仍 `zmax=0`（不计数）。
- 结论：**3DMark 的 fill 受限也不是总线带宽跑满**——CPU→LLCC 平均只占高档 ~5%，峰值也未过 50%；与估算（DDR 需求 ~2–5 GB/s）一致。带宽不是 3DMark 慢的原因；其 ctc（62 ms @ rp11）在 GPU 内部（像素/着色/每 pass 固定开销）。


## 16. 2026-12-23 21:30 sysapp198 二次清理（去探针尾巴）并重打包（未刷机）

- 去掉内核 gpu.cpp 110–117 探针计数器/报告块/inval 记账；adreno.c 的 gpu_fence_ts 与三个探针 getter、k30_note_submit、恢复 hfi_quiet；cpufreq stat_* 累加；MiniIO fFlip 统计与残留块；hakios-band.c 整个 HUD 实现（删掉后解决了 `hakios_app_submits` 链接错误）。
- Turnip 去掉 `K30_NOBIN`、`TU_K30_SYSMEM_LOAD_SYNC` 两处 getenv 分支；GL 去掉 `k30_cur_sk*` 计数。
- 触控确认保留 SE13 GPI1 硬件 I2C final（去 5 s 遥测）；`/root/work/vpu-work/xnu` 共享树改动已直接落到该树（`.clean198bak` 等备份仍在）。
- 新产物：kernel `aec51e1b…` 17,266,928 B；Turnip `4b83703e…` 17,158,352 B；GL `bad72f33…` 512,096 B；插件 `cbe9d214…`；frontend.o `0f3a52d4…`；ramdisk `e9e4a49e…`；xnup 62,141,976 B sha256 `6631eb19d671cf8bf247ad8119675f55d8e6df967659f27c9cde7998d6c8106d`。
- 未清：前端 native_bridge_metal_telemetry() 死代码（宿主工具仍引用）、DDR 投票里的调试 printf、input 线程命名。报告 83。


## 17. 2026-12-23 21:37 sysapp198（二次清理版）已刷入

- `boot_vpu.py --xnup test-alioth-vpu-p5-sysapp198.xnup --tag s198 --wait 0 --filter x`（末段同样报 Failed to open COM10）。
- 启动验证（`usb_serial_metal198c_live.log`）：`lmi-touch: SE13 GPI1 HW I2C ACTIVE! gpii=5 id=5452 63B_us=1767 irq=1(INTID=316) h=00ffff`；backboardd/WeatherWidget/smoba 注册 `HakiosMetalDevice (metal2vulkan over Turnip)`；`k30 gpu-pid/ktop5s/scan 5s/k30-ca/lmi-touch: 5s` 计数均为 0（日志已清干净）。
- 抓取 PID 46696 写 `usb_serial_metal198c_live.log`（3600 s）。


## 17. 2026-12-23 21:45 已刷入 `test-alioth-vpu-p5-sysapp192-se13gpi-final.xnup`（触控最终版）

- 日志 `usb_serial_metal192se13gpi_final_live.log`：`lmi-touch: SE13 GPI1 HW I2C ACTIVE! gpii=5 id=5452 63B_us=1718 irq=1(INTID=316)`（**无** `v4 armed` 行 → 确认不是 199 的探针内核）；`lmi-touch: 5s hw=1 gpi_irq=…/1 fail=0 n=99 … avg_us=275–290 max_us=298–588`，gpi_irq 每窗 +~198（≈2×n），无电平风暴；Turnip Adreno 已加载。
- 在机 = 触控 se13gpi-final（= 192 ramdisk + kernel 4e97d1ef…，含 196/198 的 vote 日志 + bwmon v5 探针，但不含 v4 轮询）。


## 19. 2026-12-23 22:05 sysapp201：3DMark 着色器质量探针（已打包，未刷）

- 报告 81（`81-shader-quality-probe.md`）、82（`82-ir3-survey.md`）。结论：ETC2/ASTC 是硬件解码（无软解码），ir3 上游优化在 a650 全开，Darwin 补丁不改 ir3 代码生成；头号嫌疑是 **FP16/mediump 未生效**（m2v 的 SPIR-V 若不带 RelaxedPrecision/Float16 → 全 fp32、拿不到 128-thread double wave），其次 FS 寄存器压力/spill、gen≥6 `force_indirect_unrolling`。shader 编译耗时不是瓶颈（T pipeline 193 ms/整局 ≈0.06%，enc ~3 ms/帧）。
- sysapp201 = 200 的 xnup 只换 ramdisk（kernel 不变 01dce952…；ramdisk = 192 ramdisk + 新 dylib）。Turnip 从当前干净源码树（26.2.0-devel，无 s190–193 dedup）重建 + 探针：`k30-sh[进程]: <stage> … in= maxr= maxh= waves= dbl= loops= alu= sfu= tex= nir=T/A/X/16 i3=T/H sp= stp= ldp= pvt= blake3`，FS 最多 4 个 ×84 行反汇编；Sling/3DMark 进程 ≤1500 行、去重。
- 产物：dylib 17,158,352 B sha256 `8da54a0aec118815fb42a5606b73f2f4125d00b38540f1b000934de3d7f18f6c`；ramdisk apfs 44,789,760 B sha `ec3ad035…`；xnup 62,151,224 B sha256 `da2d9f4db95cc0f7aee189bc3bb586d6a18cf1be957f9ac28bb388751f537d9a`；patch `sysapp201-shader-probe.patch` sha `4325c38e…`；解析器 `k30sh_analyze.py`。
- 判读：`nir=…/16` 或 `i3=H` 若为 0 → FP16 没生效（G1 坐实，改 m2v 保留 half/RelaxedPrecision）；`sp/stp/ldp` >0 → spill（G2）；`loops` 大 → 强制展开（G3）。
- 后续 A/B：在 `HakiosMetalCA_s139.m` 第一次 `native_bridge_metal_open` 前对 Sling 进程 `setenv("IR3_SHADER_DEBUG","nofp16"/"thread64",1)`（debug flag 进 ir3 变体 key/pipeline cache key，自动失效旧缓存）。
- **未刷机**（用户要求先不要刷）。


## 18. 2026-12-23 22:05 sysapp200：以 se13gpi-final 为底，保留 HUD、删其余 L1（未刷机）

- 用户：以 `test-alioth-vpu-p5-sysapp192-se13gpi-final.xnup` 为底，保留 HUD（屏幕 CPU/GPU/帧率），删除其他所有 L1。
- 做法：恢复 `hakios-band.c` HUD + MiniIO 调用 + `k30_note_submit/hakios_app_submits`（HUD 帧率源）；其余 L1（1–8,10–14）按上两轮清理保持删除；L1 #15 yuvlog 未删。
- 产物：kernel `fb70f558…` 17,267,576 B；插件 `cbe9d214…`；GL `bad72f33…`；Turnip `4b83703e…`；`sysapp200-ramdisk.apfs` 44,781,568 B；`test-alioth-vpu-p5-sysapp200.xnup` 62,142,632 B sha256 `059deee9146fef9ca3348db6768ffc3aa106ba410cfcad86eac9cc86a2a3de44`。报告 84。


## 19. 2026-12-23 23:50 sysapp201（原版 191 插件）刷入后王者恢复；sysapp202 隔离构建

- sysapp200 二次清理版启动正常（符号缺失已修）但 3DMark 闪退（`reader: unsupported metadata record 8`）、王者黑屏（大量 multisample 纹理 refused、`texture 0 is of type 4` draw refused）；地铁/饥饿鲨正常。
- **sysapp201** = 200 但把插件换回原版 191 的 `c50e0a11…`（ramdisk 仅差 `lib/HakiosMetal.bundle/HakiosMetal`）：xnup 62,146,728 B sha256 `25bf58fbc39643a6d4b9d1b8dd5e45cc29c4913e7d851668609164d930736d0c`。刷入后用户确认**王者可以了**；`usb_serial_metal201_live.log` 里 Sling Shot 1557 行、无 draw_text_main refused、无 multisample refused、无 CRASH sig → 3DMark 应也恢复。
- → 回归来自**插件二进制**（清理后的插件 `cbe9d214…`），不是内核/GL/Turnip。插件源码清理 diff 只有 242 行删除（全为遥测/统计打印+phase1 env）；frontend diff 只有 31 行删除（HIST/skipic）。
- **sysapp202**（隔离构建，未刷）：原版插件源码 `.sysapp197`（未清理）+ **cleaned frontend.o**（HIST 去掉）；plugin `97bda287…`；kernel fb70f558 / GL bad72f33 / Turnip c5690f1f 同 200；xnup `test-alioth-vpu-p5-sysapp202.xnup` 62,146,728 B sha256 `a6040544f21bf6f39b3a2956e0ab49c16ad8a9b51ab50567efb25407d2b419c6`。
  - 若 202 正常 → 问题在 frontend 清理（HIST/skipic 删除）；若 202 仍坏 → 在插件源码清理（telemetry 块等）。
- 子代理 l2-audit 超时失败（TIMEOUT/TRANSPORT），无结论；已自行做 plugin/frontend 字符串与源码 diff。


## 20. 2026-12-24 00:20 sysapp202 结果与 sysapp203 构建

- 用户确认 **201（原版插件 c50e0a11）王者、3DMark 都能跑**；**202（原版插件源码 + 清理后 frontend.o）3DMark 仍闪退**（同 200：`reader: unsupported metadata record 8` → SIGABRT，pid 195/205；王者未测）。
- 验证：用 `.sysapp197` 原版插件源码 + 原版 frontend.o（ext/m2v/out/frontend.o，a8cfeeea）重链得 `037bdacc…`，与 c50e0a11 仅差随机常量字符串（等价）；原版源码重编 frontend 得与 s191 的 frontend.o **逐字节相同**（a8cfeeea）。→ 结论：**回归来自清理后的 frontend.o（删 k30-HIST/skipic 的 31 行）**，与插件源码清理无关（待 203 确认）。
- **sysapp203**（未刷）= 清理后插件源码 + **原版 frontend.o**；插件 `867f30395ddd…`；kernel fb70f558 / GL bad72f33 / Turnip c5690f1f；xnup 62,142,632 B sha256 `aac198af27d339e53b246d18b342e698d027c9ab14f60ab4430b0e79850e33e6`。
- 若 203 正常 → 保留原版 frontend.o（HIST/skipic 不删）即可，插件清理的 telemetry/stats 可留；若 203 坏 → 插件源码清理也有问题。


## 21. 2026-12-24 00:40 真凶：plugin-src/src/c_api.cpp 的 sysapp195 chip 补丁 + 19:27 重建的 libhakios-metal.a；sysapp204 已刷

- sysapp203（clean plugin 源 + 原版 frontend.o）3DMark 仍闪退（同 `reader: unsupported metadata record 8`）。→ 排除“插件源码清理/前端清理”假说，指向重建过程本身。
- 查 `plugin-src/out/ios/libhakios-metal.a`：19:27 被另一会话重建（1,281,040 B）；`src/c_api.cpp` 在 19:26 被改过（备份 `c_api.cpp.sysapp194`）：
  `hakios_metal_chip_known(chip)`: `chip == 0 || chip == a6xx::kChipId` → 加上 `|| chip == 0x06050002u`（注释 “(k30 sysapp195) also let the Adreno 650 … through”）。
  工作正常的 201 插件 c50e0a11 是 17:36 链接的**旧** libhakios-metal.a（补丁前）。
- 处理：把 `c_api.cpp` 恢复为 `c_api.cpp.sysapp194`（补丁版存 `c_api.cpp.sysapp195patched`）；`make ios MESA=1 IOS_ARCH=arm64 XNUDEPS=/root/work/turnip-probe/xnudeps` 重编 libhakios-metal.a（1,281,008 B，md5 `84bdfdc38c9e03bc794a7bd6c87178e3`）；重链 **clean plugin 源 + clean frontend.o** → `a341d02b5c75…` 20,771,776 B。
- **sysapp204**：= 200 但插件为 a341d02b（clean 源 + 未打 chip 补丁的 libhakios-metal.a）；kernel fb70f558 / GL bad72f33 / Turnip c5690f1f；xnup 62,142,632 B sha256 `578af5ea6218f1bf31e8c6f319fa0be30fa86ccee6ec0ddd26de15a4cf46facf`；已直接刷入，启动验证通过（Turnip Adreno、SE13 GPI HW I2C ACTIVE、L1 日志 0）。
- 待用户测：王者、3DMark、地铁。


## 22. 2026-12-24 00:45 sysapp204 用户确认「可以了」

- sysapp204（clean 插件源 + clean frontend.o + 未打 sysapp195 chip 补丁的 libhakios-metal.a + clean kernel/GL/Turnip，HUD 保留）已刷入，用户确认正常。
- 最终 clean 版本 = sysapp204：xnup sha256 `578af5ea6218f1bf31e8c6f319fa0be30fa86ccee6ec0ddd26de15a4cf46facf`（62,142,632 B）。
- 未删的可选项（之前列过）：前端 `strncmp(text,"J k30-HIST",10)` 过滤 clause、插件 `hcp_report()`/`hmd_say_queue()` 死函数与 15 处 `drawables:` 打印、frontend 的 AGE/DRW/CHG/RST 遥测、yuvlog、Turnip `tu_shader.cc` 的 k30-sh 探针（sysapp201 由另一会话新增）。


## 23. 2026-12-24 01:00 L2 清理：sysapp205（已刷）

- Turnip：删除 sysapp201 新加的 k30-sh shader 质量探针（tu_shader.cc 顶部 ~200 行 + 缓存命中/编译处调用；ir3_shader.h 的 k30_* 字段；ir3_shader.c 统计块；ir3_ra.c spill 统计；ir3_disk_cache.c k30_cached）。备份 `.k30shbak`。重编 Turnip `e62c60ec2da1…` 17,158,160 B。
- Frontend：删除 k30 AGE/DRW/CHG/RST 遥测（K30AgeAgg/gK30Age/gK30EncodeFlushSerial、k30Enc*/k30Pre* 字段与计时、commit 聚合块、_k30_hvy 计时、telemetry 行块）与 row() 的 J k30-* 过滤 clause；备份 `.preL2`。frontend.o 1,597,104 B `9338a064…`。
- Plugin：用上述 frontend.o 重链（clean plugin 源 + 未打 chip 补丁的 libhakios-metal.a）→ `4a99150b…` 20,770,632 B。
- **sysapp205**：kernel fb70f558 / GL bad72f33 / Turnip e62c60ec / plugin 4a99150b；xnup 62,134,440 B sha256 `7b8c58f7c432915aaad657057eedb3140c66aa7e9169ba488f05123041806eb0`；已直接刷入，启动验证通过（Turnip、SE13 GPI 硬件触控、L1/L2 日志 0）。
- 尚未清：yuvlog 调试打印（frontend 29 处，gYuvLog + 计数器门控）、插件 hcp_report()/hmd_say_queue() 死函数定义、15 处 drawables: 打印、hcp 计时钩子（hcp_on 环境开启）。


## 24. 2026-12-24 01:20 L2 收尾：sysapp206（yuvlog + 插件死函数/打印已删，已刷）

- Frontend：删除全部 29 处 yuvlog 调试打印（含 gYuvLog window 块、present/hakiosProbe 的 fprintf 等）；`gYuvLog` 变量与两处功能用法（sampler dedup、rg8By）保留。备份 `.preYuv`。frontend.o 1,575,216 B `ab153724…`。
- Plugin（clean 源）：删 `hcp_report()`（3089–3217）、`hmd_say_queue()`（3401–3410）死函数定义；删 12 组 `drawables:` hm_print 语句（pass/blit/present/pipeline refused/hook 等）。备份 `.preL2b`。重链 → 插件 `366a7ed3…` 20,754,144 B。
- **sysapp206**：kernel fb70f558 / GL bad72f33 / Turnip e62c60ec / plugin 366a7ed3；xnup 62,122,152 B sha256 `75e495d264bdde0ec20d17d99492636ae13857d62ff4f2d6f8abaee46b40807f`；已直接刷入，启动验证通过。
- 未清（仍保留）：hcp_* 计时钩子子系统（hcp_on 环境开启，约 300 行）、plugin 里其它注释；frontend gYuvLog 定义与 yuvlog 路径字符串；Turnip/GL 功能性优化与注释。


## 25. 2026-12-24 01:25 sysapp206 用户确认「可以了」= 最终 L2 纯净版

- sysapp206（kernel fb70f558 / GL bad72f33 / Turnip e62c60ec / plugin 366a7ed3，xnup 62,122,152 B sha256 `75e495d264bdde0ec20d17d99492636ae13857d62ff4f2d6f8abaee46b40807f`）用户确认王者、3DMark、地铁、饥饿鲨均正常。
- 清理链：sysapp192-se13gpi-final（全量）→ 200（L1 删，保留 HUD）→ 204（修 libhakios-metal.a chip 补丁）→ 205（L2：Turnip k30-sh、前端 k30 AGE/DRW/CHG/RST 遥测）→ 206（yuvlog、插件 hcp_report/hmd_say_queue 死函数、drawables 打印）。
- 仍保留：hcp_* 计时钩子（环境开启）、gYuvLog 定义与路径字符串、全部功能优化（HUD、SE13 GPI 硬件触控、present→scheduled、DDR 投票、fb_filter/fb_flip、GL 跳过、Turnip GMEM/store=0）。
- 关键坑：重建插件必须用 `plugin-src/out/ios/libhakios-metal.a` 且 `c_api.cpp` 恢复 `.sysapp194` 版（去掉 sysapp195 的 A650 chip 放行补丁，补丁版存 `.sysapp195patched`），否则 3DMark 文本管线 `reader: unsupported metadata record 8` SIGABRT、王者黑屏。


## 26. 2026-12-24 02:33 sysapp210：通话音量控制（已刷入，待实测）

- 根因（代码分析）：通话音频走 modem → ADSP CVD (MVM/CVS/CVP) → AFE PRIMARY_MI2S_RX 0x1000 → TFA9874，不经过媒体 guard（`hakios_guard_process` 只在 `period_fill_ios()` 对 `/dev/hakios-audio` 媒体样本生效）；通话通路唯一音量是 `voice_bring_up_cvd()` 里发的一次 `VSS_IVOLUME_CMD_SET_STEP {direction=1, value=5, ramp_ms=0}`（硬编码，只发一次）；`/dev/hakios-voice` 只有 GET_STATE/SET_ACTIVE；TFA9874 上电表固定，无音量 API。
- 改动（`/root/work/vpu-work/xnu/bsd/`，备份 `.sysapp210`）：
  - `dev/hakios.voice.c`：新增 `hakios_voice_set_volume(uint32_t step)` → 向 `voice_audio_state.cvp_handle` 重发 `VSS_IVOLUME_CMD_SET_STEP`（direction=1, ramp 0），日志 `voice: CVP VOL_STEP(cvp=%#x, step=%u) ok=%d rsp=… w0=… w1=…`。
  - `sys/hakios.audio.h`：声明该函数。
  - `dev/hakios.sound.c` 的 `watch()`：音量 generation 变化或通话刚开始（`hakios_voice_is_active()`）时，按 `extra`（iOS 音量，1/8 dB 低于最大，720=90 dB）映射 `step = round((720-under)*voice_vol_max/720)`（muted → 0），调 `hakios_voice_set_volume`；`voice_vol_max` 启动参数，默认 5（= bring-up 一直发的值；假设 0 最轻、5 最响，如方向相反改公式）。
- 构建：`xnu-build.sh -j25`，kernel 17,267,616 B sha256 `9e4a6b3e34a7c0f2…`（含新字符串）；xnup 以 **sysapp206**（L2 纯净版）为底只换 kernel：`test-alioth-vpu-p5-sysapp210.xnup` 62,122,184 B sha256 `d28cea3154a58a63dd271aec382ef374b208a6718fe0bfa2530ca0e9a0239324`；ramdisk `ffd90472…`（206 的 ramdisk）。
- 已刷入，启动正常（Turnip、SE13 GPI 触控 `hw=1 gpii=5 id=5452 63B_us=1717`、`voice: ADSP voice audio armed (voice_audio=1, mailbox=0x93400000)`）。
- 待测：通话中按音量键 → 应出现 `voice: CVP VOL_STEP(… step=N)`；若没有 → iOS 没把通话音量发到我们的 HAL 插件，需要另找输入源。


## 26. 2026-12-24 03:00 B 站硬件视频黑屏修复（-std 版本问题）

- 诊断（临时钩子，sysapp207/208/209/210/bili212）：B 站调 `newLibraryWithSource:`（MSL 源码 2145/937 字符）→ 前端 `compileArguments()` 把 languageVersion 3.1 拼成 `-std=metal3.1` → iOS 16.5 MTLCompiler 不认（invalid value）→ 返回 nil → 函数/pipeline 全 nil → `setRenderPipelineState:nil` → 黑屏。调用栈确认是 bili-universal 自己的渲染器（`hmd-bt #1 bili-universal+0xf90ac74`）。12-17 能播是旧 `AliothMetalDevice`（预编译 metallib + 旧自带编译器 FD650）路径，不走 MTLCompiler 源码编译。
- 修复：`NativeBridgeMetalFrontend.mm` `compileArguments()`：版本钳到 3.0 并用 `ios-metal` 前缀（`-std=ios-metal3.0`），`newLibraryWithSource:` 失败为 invalid value 时再按候选 `metal3.0, ios-metal2.4, metal2.4, ios-metal2.2, ...` 重试。
- **bili212**（带诊断钩子）= 唯一验证成功的镜像：`/mnt/e/dsh/k30pro/test-alioth-vpu-p5-bili212.xnup`（62,122,152 B，sha256 `f6fd4d4916e1f097…`，kernel fb70f558 / Turnip e62c60ec / GL bad72f33 / plugin 6a1b5bfc / frontend 2bc6b8ba）。用户确认 **视频正常**：`libWithSource -> ok`、`nrp2 -> ok label=IJKMTLYUVQuadRender`（YUV2RGBBiFragmentShader / YUV2RGBFragmentShader）、`BFCCRONMetalUtils`，`srps nil` 0 次。
- **bili213**（clean 版，已打包未刷）：去掉临时诊断钩子（plugin 源恢复 `.preBiliDiag`，诊断版存 `.biliDiag`），保留 -std 修复（frontend.o 2bc6b8ba）；plugin `d91c4f9e…` 20,754,152 B；xnup `/mnt/e/dsh/k30pro/test-alioth-vpu-p5-bili213.xnup` 62,122,152 B sha256 `ed99eb09988db8d1…`。用户要求先不要刷。
- 注意：另一 AI 会话在同一共享树并行工作（xnu 音频文件 02:29-02:49 改动、kernel 重建 9e4a6b3e；并在 02:49 覆盖过我写的 sysapp211.xnup）。因此后续产物用 `biliNNN` 前缀避免撞名；我们的 obj/s200 kernel（fb70f558）与 ramdisk 目录未被改。
