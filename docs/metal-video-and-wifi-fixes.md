# Redmi K30 Pro (`lmi`) iOS 16.5 — B 站 / 抖音视频播放、Metal 渲染与 Wi-Fi 稳定性完整修复记录（主对话交接记忆）

本文档汇总截至目前围绕 **B 站、抖音视频播放/滤镜/偏色、全局图层混合、Wi-Fi 扫描与 OnePlus 13 热点排查** 的全部根因定位、源码改动、构建/打包要点、真机实测状态及已导出补丁位置，供主对话直接接续。

---

## 一、已完成并真机验证的修复

### 1. B 站（`tv.danmaku.bilianime`）视频播放 & OpenGL ES 渲染修复
- **改动位置**：`/root/work/hackios/userland/src/lmi_metal_inject.c`（编译产出 `/redwood/lib/liblmi-metal-inject.dylib`，已同步至仓库 [lmi_metal_inject.c](file:///E:/dsh/k30pro/k30pro-ios-por/patches/userland/lmi_metal_inject.c)）
- **核心机制（在非 `mrui` 第三方进程中通过 `setup_bili_gl()` + `lmi_install_crash_handler()` 启用）**：
  1. **VideoToolbox 拦截强制回退 FFmpeg 软解**：
     - 通过 Mach-O 符号重绑定在主 App 二进制中拦截 `VTIsHardwareDecodeSupported`（固定返回 `0`）与 `VTDecompressionSessionCreate`（固定返回 `-12910`），迫使 IJKPlayer 回退 FFmpeg 软件解码并输出 `CVPixelBuffer`。
  2. **`EAGLContext` -> `/redwood/lib/libOSMesa.8.dylib` ES 2.0/3.0 桥接**：
     - Hook `EAGLContext` 的 `initWithAPI:`、`initWithAPI:properties:`、`initWithAPI:sharegroup:`、`API`、`sharegroup`、`dealloc`、`renderbufferStorage:fromDrawable:`、`presentRenderbuffer:`、`setCurrentContext:`、`currentContext`，将 EAGL 上下文与 Sharegroup 映射为 `OSMesaCreateContextAttribs(..., OSMESA_ES_PROFILE)`。
     - `renderbufferStorage:fromDrawable:` 创建绑定到 `CAEAGLLayer` 尺寸的 `IOSurface`；`presentRenderbuffer:` 通过 `glReadPixels` 读回渲染缓冲并垂直翻转拷贝到 `IOSurface`（`bili_make_surface` / `IOSurfaceLock`）实现画面呈递。
  3. **`CVOpenGLESTextureCache*` 与 GL 符号动态重绑定**：
     - `_dyld_register_func_for_add_image(bili_rebind_image)` 遍历非系统库镜像的 `__la_symbol_ptr` / `__nl_symbol_ptr`，重绑定 `gl*`、`CVOpenGLESTexture*` 及 `_dlsym`（`bili_dlsym`）。
     - 桥接 `CVOpenGLESTextureCacheCreate` 与 `CVOpenGLESTextureCacheCreateTextureFromImage`，锁定 `CVPixelBuffer` 各平面并经 `glTexImage2D` 上传至 OSMesa 纹理（含 FBO 写回兼容支持）；同时注册 `SIGBUS`/`SIGSEGV` 崩溃回溯捕获（`lmi_install_crash_handler`）。
- **验证状态**：B 站客户端启动及视频播放/渲染正常。

### 2. 抖音（Aweme）全屏黑屏（仅声音/弹幕/控件、无画面，`layers=0x7`）
- **现象与根因**：全屏视频切换时，Layer 0 为两平面 `'420v'`（Limited Range）或 `'420f'`（Full Range）YCbCr `MiniIOSurface`（`planeCount == 2`, `plane0 bpe=1`, `plane1 bpe=2`），上层 UI 为带透明通道的 BGRA 图层。原 `MiniIOMobileFramebuffer.cpp` 仅处理 `bytesPerElement == 4 && planeCount == 0` 图层且直接 `memcpy` 覆盖，导致视频层被跳过或透明 UI 层黑底盖死画面。
- **改动位置**：`/root/work/hackios/xnu-src/xnu-8796.121.2/iokit/Kernel/MiniIOMobileFramebuffer.cpp`
  - 新增 `blendOver()` / `clampU8()` 及 `RowJob::alpha`：对 `layer > 0` 且非不透明格式（排除 `'BGRX'` / `'RGBX'` / `'XRGB'` / `'XBGR'`）执行预乘 BGRA `SrcOver` 混合。
  - 新增 `drawLayerYUV()`：支持 2-plane `'420v'` / `'420f'` NV12/YCbCr 表面按 BT.709 系数转 RGB 直接合入面板帧缓冲。
- **导出补丁**：[10-framebuffer-alpha-blend-and-yuv-layers.patch](file:///E:/dsh/k30pro/k30pro-ios-por/patches/kernel/10-framebuffer-alpha-blend-and-yuv-layers.patch)
- **验证状态**：抖音全屏与非全屏播放均正常出画面。

### 3. 抖音滤镜管线失败 & 全局视频偏紫/偏绿/发灰（缺 `Cb(U)` 通道）
- **根因 A — `FilterBase` / `Offscreen Render Pipeline` `constexpr sampler` `inttoptr` 编译失败**：
  - 问题：Metal `constexpr sampler` 在 LLVM AIR bitcode 中会通过 `inttoptr` 将 bit 63 置 1 的常量编码为 `addrspace(2)` sampler 指针（如 `0x8000000000000a49`），原 `air_to_nir.c` 拒绝该转换导致 `pro_lookup_512x512` 等滤镜着色器编译报错。
  - 修复：`/root/work/hackios/tools/mesa/metal/air/air_to_nir.c` 抽取 `add_inline_sampler(c, word, name)`，在 `eval_cast()` 中识别 `AIR_CAST_INTTOPTR` 且 `(val & (1ULL << 63))`、`dt->addrspace == 2` 时注册/复用内联采样器并返回 `AIR_PTR_SAMPLER`；同时在 `air_module.c` 和 `air_intrinsics.c` 补全旧版 AIR bitcode 记录（`GEP_OLD`、`STORE_OLD`、`METADATA_OLD_NODE`/`METADATA_OLD_FN_NODE`）及 `tex_ssa`/`tex_handle` 越界检查。
  - **导出补丁**：[01-air-frontend-old-bitcode-intrinsics-and-inline-sampler.patch](file:///E:/dsh/k30pro/k30pro-ios-por/patches/mesa/01-air-frontend-old-bitcode-intrinsics-and-inline-sampler.patch)
- **根因 B — Mesa 25.0.7 上游 `ir3` 预取采样器索引 Bug（偏色核心原因）**：
  - 问题：三平面 `yuv_rgb` 着色器对 `tex 0/1/2` 共用 `samp 0` 时，`src/freedreno/ir3/ir3_compiler_nir.c` 的 `get_tex_samp_tex_src()` 错误写出 `info.samp_idx = tex->texture_index;`，导致 `OPC_META_TEX_PREFETCH` 对 `tex 1`（`Cb/U`）使用了 `samp 1`。而 `air_metal.c` 对未绑定采样器槽位填入 `default_sampler`（`.unnormalized_coords = true`），使 `Cb(U)` 全程按像素坐标采样 `(0, 0)` 附近固定值。
  - 修复：改为 `info.samp_idx = tex->sampler_index;`，新增补丁 `/root/work/hackios/tools/mesa/metal/ir3-prefetch-sampler-index.patch`（`tools/mk-mesa-metal.sh` 会自动应用 `tools/mesa/metal/*.patch`）。
  - **导出补丁**：[02-ir3-prefetch-sampler-index.patch](file:///E:/dsh/k30pro/k30pro-ios-por/patches/mesa/02-ir3-prefetch-sampler-index.patch)
- **根因 C — APFS 固定时间戳导致持久着色器缓存不失效（"在正常和不正常之间来回切换"）**：
  - 问题：`ir3_disk_cache_init` 依赖 `libhakios.air.dylib` 的 `st_mtime` 生成 `/private/var/.../Library/Caches/hakios-mesa` 中的 `hakios-%08x` 目录。`mkapfs.py` 默认 `--time 1683900000` 固定不变，导致持久分区内旧版本损坏的 `yuv_rgb` 二进制持续命中。
  - 修复：打包脚本调用 `mkapfs.py` 时传入动态 `--time <now>`（[repack_metal.py](file:///C:/Users/27109/.gemini/antigravity/brain/f036d7d5-ee88-4cf0-a756-4a2094ae6da0/scratch/repack_metal.py) 已接入）。重打包验证后用户确认抖音播放颜色完全正常（`"正常了"`）。

### 4. Wi-Fi 扫描偶发丢网络修复 & OnePlus 13 热点排查结论
- **扫描修复（`/root/work/hackios/wifi/lx/src/lx_80211.c`）**：
  - 默认主动扫描单信道 dwell 提升至 `110 ms`（仅 `frequency_count` 为 `1..4` 且显式请求时允许短 dwell）；
  - 保留 `HEARD_KEEP_NS = 25s` 内听到的 BSS 缓存并在超过 `128` 个 AP 时淘汰最旧条目，避免短扫直接清空已有列表；
  - 对超过 `ELEMENTS_MOST`（`1024`）的 Beacon/ProbeResp 按完整 TLV 边界截断保留前部关键 IE。
  - **导出补丁**：[11-wifi-scan-dwell-and-bss-cache.patch](file:///E:/dsh/k30pro/k30pro-ios-por/patches/kernel/11-wifi-scan-dwell-and-bss-cache.patch)
- **OnePlus 13 热点排查定性**：
  - 同套驱动连接 `SDJZU`（5 GHz 开放）及 `10086`（2.4 GHz 信道 1 WPA2-PSK）均一次通过 Auth/Assoc/4-way 握手并正常获取 DHCP、收发数据包与 Block Ack。
  - 连接 OnePlus 13（开放与 WPA2-PSK 均测试）时，Auth、Assoc（`status 0`）乃至 WPA2 完整四次握手 `M1 -> M2 -> M3 -> M4` 全部成功，但只要客户端在 AP 侧进入 Authorized 状态后 **12~63 ms** 内（WPA2 严格在 M4 后 **15~19 ms**），OnePlus 13 热点侧主动发出 `DISASSOCIATE (reason 2)` + `DEAUTHENTICATE (reason 2)` 踢出客户端，用户确认属于热点侧原因。
  - *可改进细节点（未强制引入本次导出补丁）*：目前 `lx_80211.c` 在 `station_join()` 末尾未判断 `radio->answer == ANSWER_GONE`，AP 在关联后瞬间踢出时仍会打印已加入；后续需要时可补充检查并返回 `ECONNRESET`。

---

## 二、当前干净状态、构建注意点与后续方向

1. **已全部清理临时调试并实机二次验证**：
   - `MiniIOMobileFramebuffer.cpp`（移除 `layer_log_count`）、`air_metal.c`/`ir3_shader.c`/`fd6_*`、以及 `lx_80211.c`（移除微秒时序/帧十六进制调试打印）已全部还原为纯净改动；
   - 通过 `bash tools/mk-ath11k.sh` + `./xnu-build.sh -k -j$(nproc)` + `bash tools/make-kernel.sh --judge` + `repack_metal.py` 重新编译打包，并在 `169b5a81` 上执行最终 RAM boot 验证（[final_clean2.log](file:///C:/Users/27109/.gemini/antigravity/brain/f036d7d5-ee88-4cf0-a756-4a2094ae6da0/scratch/final_clean2.log)：11876 行，零诊断残留，正常进桌面）。
2. **构建与刷机约束备忘**：
   - 改动 `wifi/lx/src/*.c` 后必须先跑 `bash tools/mk-ath11k.sh` 更新 `ath11k.o`，再编内核。
   - 改动 `tools/mesa/metal/*` 后运行 `bash tools/mk-mesa-metal.sh`（自动应用 `tools/mesa/metal/*.patch`）。
   - APFS 打包务必带 `--time <now>`；对 `169b5a81` 保持纯内存 `fastboot boot` + `xnuloader oem run 64` 模式，不刷写分区、不删用户 `.ipa` / Android `/data`。
3. **后续建议可继续的任务**：
   - 排查 **《饥饿鲨》渲染问题**（当前 `alioth_metal.m` 内保留有 `diag-shark` 线索，如测试该游戏可结合日志继续定位）；
   - 按需补充 `lx_80211.c` `station_join()` 对 `ANSWER_GONE` 的提前返回处理。
