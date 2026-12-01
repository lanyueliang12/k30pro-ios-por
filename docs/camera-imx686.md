# 相机（后置主摄 `IMX686` + `AK7377` 对焦 + 快速 ISP/JPEG）修改说明

---

## 一、支持范围与边界

- **可用**：后置主摄 `IMX686` 在 iOS `Camera.app` 下的实时预览（约 **27–30 fps**）、点击对焦 / 自动对焦（`AK7377`）、静止拍照（约 **0.73 秒**出片）。
- **未接入**：前置升降摄像头（需步进电机 + 霍尔限位控制与前后摄热切换）、后置超广角、后置长焦。
- **未上传文件**：由设备原厂 `com.qti.sensormodule.lmi_sunny_imx686_wide_mp_st.bin`（`RWCTAB02`）提取的 505 条传感器初始化表 `lmi_imx686_tables.h` 不随仓库分发，需使用者自设备提取生成。

---

## 二、内核侧修改：`IMX686` + `AK7377` + 3-Slot 预览环

对应源码：
- [patches/kernel/camera-imx686/lmi_imx686_probe.inc](../patches/kernel/camera-imx686/lmi_imx686_probe.inc)
- [patches/kernel/camera-imx686/lmi_imx686_frame.inc](../patches/kernel/camera-imx686/lmi_imx686_frame.inc)
- [patches/kernel/camera-imx686/lmi_imx686_preview.inc](../patches/kernel/camera-imx686/lmi_imx686_preview.inc)
- [patches/kernel/08-lmi-rpmh-and-mhi.patch](../patches/kernel/08-lmi-rpmh-and-mhi.patch)（`umi_rpmh.c`）

### 1. 电源轨投票与时钟树校准
- `lmi_imx686_probe.inc`：早先 ARC 投票档位 `64` 会导致 `CamCC` 欠压；根据实机工作采样改投 **`mmcx.lvl = 128`（`SVS_L1`）** 与 **`cx.lvl = 256`**，并按 `VANA` / `CUSTOM1` / `VDIG` / `VIO` 四位掩码分路控电。
- `lmi_imx686_frame.inc`：配置 `slow_ahb`（80 MHz）、`camnoc_axi`（300 MHz）、`cphy_rx`（400 MHz）、`csi0phytimer`（300 MHz）、`ife_lite_csid` / `ife_lite`（400 MHz）及全部分支门控；按 `lmi` 模组校准 **`LMI_SETTLE = 0x0e`**（不同于 Mi 10 / 一加 8 的 `0x22`），走 `CSIPHY0` + `IFE-lite0`（`0x0acd9000`）+ `CSID`（`0x0acd9200`）。

### 2. 自动对焦驱动：`AK7377`（VCM 马达）
- 在 `lmi_imx686_probe.inc`（第 154–302 行）接入 `AK7377`（主地址 7-bit `LMI_AK7377_SLAVE = 0x0f`，保留 `DW9800` `0x0c` 回退），通过 `umi_rpmh_camera_vreg` 开启 `ldoc4 2800 mV`：
  - 上电写 `0x02 = 0x00` 激活；
  - `lmi_imx686_set_focus(pos)` 将目标焦距写入 12-bit DAC（`reg 0x00..0x01`，`pos << 6`）；
  - 下电写 `0x02 = 0x40` 进入待机。

### 3. 3-Slot 有界预览环与关机防死锁
- `lmi_imx686_preview.inc` 采用 `LMI_FREE` / `LMI_WRITING` / `LMI_READY` / `LMI_READING` 三槽状态机：正在被 DMA 写入的槽位绝不交给用户态 `uiomove()`，避免花屏与竞争。
- **30 fps 缓存维护优化**：`lmi_prime_slot()` 在 iOS 实时模式下不再每次 `memset` 并清理整个 `3.8 MB` 帧缓冲，只写 16 条哨兵行和尾部 `0x5a` 保护区并对载荷区做 `dcache_inv`。
- **退出回加载器防死锁**：在 `lmi_ios_request_quiesce()` 检查 `(__builtin_arm_rsr64("DAIF") & 0xc0) != 0`；当 `loader_return()` 已停核并关闭中断时，仅原子设置 `lmi_leaving = true` 直接返回，解决核心 `400` 死锁与二次热启 PSCI `ALREADY_ON` 报错。

---

## 三、移除 `glwait=0` 修复对焦/大范围移动卡顿

对应文件：[patches/loader/02-loader-lmi-full.patch](../patches/loader/02-loader-lmi-full.patch)

- **根因**：此前 `checkpoint == 64` 命令行带了 `glwait=0`，`backboardd` 不等待帧完成就持续往 Mesa Freedreno / Adreno 650 塞渲染命令，触发 `redwood-gl` 的 `glFlush` 阻塞 **313–727 ms**，预览掉到 `0–13 fps`。
- **修复**：在 `loader.c` 的 `cp64` 命令行中**去掉 `glwait=0`**，保留 `fb_queue=1` 与 `vblur=0`。提交阻塞耗时降至 `0.3–2.4 ms`，`PrimaryScaler` 稳在 `27–30 fps`。

---

## 四、用户态 ISP 定点优化与默认关闭实况 / JPEG 出片

对应补丁：[patches/userland/02-camera-isp-and-af-fast.patch](../patches/userland/02-camera-isp-and-af-fast.patch)

1. **`camera_isp.c` 提速**：
   - `render_line()` / `full_line()` 在无复杂 LSC 时走 **`Q12` 定点矩阵乘法**与 Bayer cell 缓存；
   - `isp_render_still_nv12()` 静止抓拍缩放改用 **`Q16 / Q8` 定点双线性插值**；
   - `isp_measure()` 改 8×8 下采样，`isp_ae()` 最低帧率兜底约 24 fps（`1.25 * frame_lines_min`），`isp_sharpness()` 大窗口走 2×2 步长（点按小对焦框保持 1×1）。
2. **`camera_device.c` 对焦加速**：
   - 粗扫/精扫步长从 `AF_STEP=48 / AF_FINE=12` 调为 `64 / 16`、`needed = 1`，使对焦收敛更迅速。
3. **默认关闭实况（Live Photo）并改用 JPEG 快速编码（镜像打包侧配置）**：
   - 默认开启实况时会走 CPU 软编 HEVC（`VCPHEVC`），单张拍照耗时达 **11 秒以上**。
   - 在自建镜像中向 `var/mobile/Library/Preferences/com.apple.camera.plist` 写入以下键值，并**必须在 `/etc/var.skel` 注册该条目**（`init.c` 按 `/etc/var.skel` 逐行初始化 `/private/var`，仅放文件不会自动拷贝）：
     - `CAMUserPreferenceDesiredIrisMode = 0`（默认关闭实况，仍可手动切换）
     - `CAMUserPreferencePreserveLivePhoto = true`
     - `CAMUserPreferenceDidPerformAutoLivePhotoUpgrade = true`
     - `CAMUserPreferenceForcedLivePhotoOnTenTwo = false`
     - `CAMUserPreferenceCaptureEncodingBehavior = 1`（兼容性最佳 = JPEG）
   - 实测编码耗时从 `11,485 ms` 降至约 `330 ms`，配合静态渲染全程约 **0.73 秒出片**。
