# 硬件视频解码（IRIS2 VPU + VideoToolbox）归档记忆 · 2026-12-17

> 设备：Redmi K30 Pro（`lmi` / `PLK110` / SM8250 / SDX55M / Adreno 650），iOS 16.5，ADB `169b5a81`  
> 状态：**H.264 硬件解码（VPU Stage P5）已完成并真机验证通过**（`vpu_dec_test` 全项 PASS + Bilibili 720p 硬解流畅无抽帧 + 性能优化版本 `vpu_p5_t` 已开机自检 PASS）。

---

## 1. 交付产物与基线清单（已实查）

### 保留基线（未改动）
- `E:\dsh\k30pro\test-alioth-usbmtp3.xnup`（`65,858,968 B`，SHA-256 `8c8ac81733ec56c627518f62aace4bd6711b08b8372740e71409244f744310e1`）
- `E:\dsh\k30pro\test-alioth-usbmtp3-ramdisk.apfs`
- `E:\dsh\k30pro\test-alioth-compass2.xnup`

### Stage P5 产出镜像与内核/用户态文件
- **GL 桌面 + VPU 硬解镜像（当前已验证）**：
  - `E:\dsh\k30pro\test-alioth-vpu-p5.xnup`（`51,016,936 B`，SHA-256 `0aaa17b71d853aa1e0842f58e9d13afff2e8bacd41e975c19ab3bc061566ff45`）
  - `E:\dsh\k30pro\test-alioth-vpu-p5-ramdisk.apfs`（`33,710,080 B`，SHA-256 `3ae07865c5c184484bc70338f15f3e0883a84ef36e7d1371f96d811ac3dc46d5`）
  - `E:\dsh\k30pro\test-alioth-vpu-p4.xnup`（`65,877,224 B`，SHA-256 `31f5915f69f7fb59c820b574197318585ddf814ff491e64f40308e39f38c3d7f`，仅合入内核前的中间包）
  - cmdline（`130 B`）：`mdm_cc=1 mdm_msi=1 mdm_dma_cached=1 mdm_data=1 mdm_diag=1 voice_audio=1 voice_sat=1 voice_low_mbox=1 slpi=1 lmi_als=1 gpu=1 usb=5`（`usbserial=1`）
- **Metal 桌面（`camtl=1`）+ VPU 硬解测试镜像**：
  - `E:\dsh\k30pro\test-alioth-vpu-p5-camtl.xnup`（`51,016,920 B`，SHA-256 `1aa8679a7ca3ca58a3f2a0d0e53e994255110f39d166f6c9ae1cc45a11c828a6`；因 XNU `boot-args` 上限 607 B，去掉仅用于诊断通道的 `mdm_diag=1` 以容纳 `camtl=1`）
- **ramdisk 新增/更新文件（`/root/work/vpu-work/bin/`）**：
  - `/redwood/lib/libredwood-vpu.dylib`（SHA-256 `1e17ebb5c14e14a895ce6eff09b46302e8c5bf3435dc6b485b5d93f6a86be416`，由 `inject.conf` 注入 `mediaserverd *.app VTDecoderXPCService com.apple.WebKit.GPU`）
  - `/redwood/lib/liblmi-metal-inject.dylib`（`110,704 B`，SHA-256 `6b78b76cf79a5afb83354a9fa6729027d72663334246c318728d638ca88f0eb0`，含 `libhakios.air.dylib`）
  - `/redwood/bin/vpu_dec_test`（`70,096 B`，SHA-256 `acded7acb48ec57c877bd194147866fd7f4bdb7d2c9dd709283b224ca5716957`，随 `com.redwood.vpu_test.plist` 开机延迟 22s 运行）
- **XNU 内核**：
  - `/root/work/vpu-work/xnu/bsd/dev/hakios.lmi_vpu.c`（编译产物 `mach.development.bcm2837`，`17,213,360 B`）

---

## 2. 关键根因与核心修复

### 2.1 内核 VPU 驱动（`hakios.lmi_vpu.c`）
1. **`opb_in_fbd` 竞态修复**：增加 `opb_in_fbd[VPU_MAX_OPB_BUFS]` 状态位，防止已经产生 FBD 待取出的 OPB 缓冲区被 `vpu_queue_ftbs` 提前重新提交给硬件覆盖（此前 `vpu_p5_m` 及之后版本已彻底消除帧序污染/竞态）。
2. **解码序同步等待（`VPU_OPEN_DECODE_ORDER`）**：
   - 在 `vpu_sess_decode_locked` 中，针对 `VPU_OPEN_DECODE_ORDER` 会话将 `ebd_grace_ms` 上限设为 `25U`（display order 保持 `2U`），确保 ~4–6 ms 完成的硬件解码通过 `wakeup(&vpu.msg_wait_chan)` 即时同步返回该帧，避免 `sync_deferred` 错帧。
   - 在 `vpu_handle_seq_changed` 重配中同步重发 `HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER`，防止分辨率/端口重配把输出顺序重置回显示序。
3. **整平面 `copyout` 优化**：`vpu_copy_plane_out` 在源/目的 stride 均等于 `row_bytes` 时改为单次整块 `copyout`/`memcpy`，替代逐行系统调用。

### 2.2 VideoToolbox 硬解插件（`lmi_vt_decoder.c`）
1. **Bilibili 往前抽帧根因与修复**：
   - `bili_diag_16..20.log` 实证 `bili-universal`（`VTDecompressionSessionCreate` 回调 `bili-universal+0x10f91130`）在调用 `VTDecompressionSessionDecodeFrame` 时：
     - 传 `decodeFlags = 0`（**未设置** `kVTDecodeFrame_EnableTemporalProcessing`）
     - `CMSampleBuffer` 内 `pts = -1 (kCMTimeInvalid)`
     - 每次复用**同一个可变 `sourceFrameRefCon`**（内含更新后的 `dts`/`pts` 双精度字段，供回调读取并由内部 min-heap 自排显示序）。
   - 若后端按显示序缓存 B 帧并在后续帧触发 `sync_deferred` 输出，回调读到的永远是“当前喂入帧的 PTS”，导致 PTS 与像素帧错位、min-heap 把未来帧与过去帧重排（肉眼“往前抽帧”）。
   - 修复：`lmi_vt_start_session` 默认以 `VPU_OPEN_DECODE_ORDER` 打开 VPU 会话，保持 1-in -> 1-out 同步解码序；若第 0 帧调用显式携带 `kVTDecodeFrame_EnableTemporalProcessing`，自动重开会话切回显示序（`flags = 0U`）。
2. **解码侧缓冲与诊断开关**：复用会话级 `raw_buf` 消除逐帧 `malloc`/`free`；逐帧日志、`lmi_sample_yhash`、`lmi_pb_ios_id` 仅在 `kern.bootargs` 含 `vpu_diag=1` 时开启。

### 2.3 客户端 GL/Metal 注入优化（`lmi_metal_inject.c`）
针对 `bili_diag_20.log` 定位到的最大渲染瓶颈（FBO `writeback`：`fin_us` ~1.4–7.7 ms、`read_us` ~8.9–26.1 ms）：
1. **去掉 `glReadPixels` 前冗余 `glFinish()`**，并在 `bili_sync_fbo_why` 中运行时探测 `GL_BGRA`（`0x80E1`）+ `GL_PACK_ROW_LENGTH`（`0x0D02`），支持时直接读入 `CVPixelBuffer`。
2. **ARM64 NEON SIMD 通道交换**：新增 `bili_swap_rb_row`（`<arm_neon.h>` `vld4q_u8`/`vst4q_u8` 16 像素/轮），用于 RGBA/BGRA 转换回退及 `presentRenderbuffer`。
3. **复用 `__thread` 缓冲 + 门控热路径诊断**：`CVOpenGLESTextureCacheCreateTextureFromImage` 改用 `__thread` 缓冲；所有逐帧 `say()` / `bili_sample_hash` / `dladdr` 均门控在 `vpu_diag=1` 下，默认零 `/dev/console` 串口阻塞。

---

## 3. 真机验证记录

- **`vpu_p5_s`（解码序修复首发，开启日志）**：
  - 开机自检（[usb_serial_vpu_p5_s_20261217_221208.log](file:///E:/K30Pro-iOS/logs/usb_serial_vpu_p5_s_20261217_221208.log)）：`vpu_dec_test: SUMMARY ALL PASS`（320x240 / 1280x720 / 1920x1080 ioctl & VT 全过，`irqs=274 faults=0 decoded=26`）。
  - Bilibili 实时抓包（[bili_diag_20.log](file:///E:/K30Pro-iOS/logs/bili_diag_20.log)）：`start_session sid=10 1280x720 ps=42 fr=0 dec_ord=1`，`in=420 out=420 def=0`（另一个视频 `sid=12 1280x720` 同样 `in=180 out=180 def=0`），稳态 `avg_dec_us` 约 `4.2–5.4 ms/帧`（满 30 FPS），用户实测不卡无抽帧。
- **`vpu_p5_t`（NEON + GL_BGRA 直读 + 整块 copyout + 默认静默日志优化）**：
  - 开机自检（[usb_serial_vpu_p5_t_20261217_222945.log](file:///E:/K30Pro-iOS/logs/usb_serial_vpu_p5_t_20261217_222945.log)）：`vpu_dec_test: SUMMARY ALL PASS`（`irqs=282 faults=0 decoded=26`），`en0` 正常就绪。
- **`vpu_p5_camtl3`（`camtl=1` Metal 桌面 + VPU 硬解）**：
  - 开机自检（[usb_serial_vpu_p5_camtl3_20261217_224819.log](file:///E:/K30Pro-iOS/logs/usb_serial_vpu_p5_camtl3_20261217_224819.log)）：`redwood: camtl=1: registered AliothMetalDevice=ok`、`aliothmetal[backboardd 22]: CoreAnimation pipeline library loaded: 451 shader variants, 986 pipelines`、`en0` 就绪、`vpu_dec_test: SUMMARY ALL PASS`。

---

## 4. 构建与启动命令速查

```bash
# WSL 编译用户态 + 内核（build_vpu.sh 末尾 check_all_exports 返回 2 属已知预期）
bash <scratch>/build_p5.sh
cp <scratch>/hakios.lmi_vpu.c /root/work/vpu-work/xnu/bsd/dev/hakios.lmi_vpu.c
bash <scratch>/build_vpu.sh
python3 <scratch>/pack_vpu_xnup.py -o /mnt/e/dsh/k30pro/test-alioth-vpu-p4.xnup
python3 <scratch>/pack_p5_ramdisk.py
```

```powershell
# 启动（当前若在 iOS 会先发 return\r 切回 Android 再 fastboot boot xnuloader）
python <scratch>\boot_vpu.py --xnup E:\dsh\k30pro\test-alioth-vpu-p5.xnup --rd E:\dsh\k30pro\test-alioth-vpu-p5-ramdisk.apfs --tag vpu_p5_t --wait 58
```
- 需要开启逐帧诊断日志时，可在打包 `--cmdline-append "vpu_diag=1"`。
