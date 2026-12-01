# Wi-Fi、蓝牙音频与 TFA9874 外放详细修改说明

---

## 一、Wi-Fi (QCA6390 / `ath11k`)

对应源码与补丁：
- [patches/kernel/04-wifi-qca6390-napi-and-m3.patch](../patches/kernel/04-wifi-qca6390-napi-and-m3.patch)
- [patches/kernel/hakios.umi_wifi.c](../patches/kernel/hakios.umi_wifi.c)、[patches/kernel/lmi_firmware.c](../patches/kernel/lmi_firmware.c)
- [patches/kernel/lmi-platform/](../patches/kernel/lmi-platform/)、`patches/loader/02-loader-lmi-full.patch`

### 1. 解决“加了 Wi-Fi 就开不了机”：`hw.target` 读 `compatible`
- **根因**：arm64 下 `sysctlbyname("hw.target")` 走 `PEGetTargetName()` → `IODTPlatformExpert::getModelName()`，实际读取的是设备树根节点的 **`"compatible"`** 属性而非 `"model"`。缺失 `"compatible"` 时返回 `EINVAL (22)`，导致 `libignition`（`namespace 35, subcode 0x6`）在 PID 1 退出。
- **修复**：在 `loader.c` 设备树根节点补全：
  - `compatible = "D22AP"`
  - `target-type = "D22AP"`
  - `model = "iPhone10,3"`

### 2. 默认开启、固件路径与 `m3.bin` 校验修复
- `hakios.umi_wifi.c` 中的 `umi_wifi_is_umi()` 在设备树未传 `hakios-board` 时默认视为 SM8250 Kona 平台（仅 `yupi` 返回 `false`），`wifi=` 默认开启（仅 `wifi=0` 关闭）。
- `hakios.wifi.c` 的 `umi_files[]` 补齐 `firmware-2.bin`、`board-2.bin`、`caldata.bin`、`cal-pci-wifi.bin`。
- `lx_os_radio_firmware_memory()` 原来使用 `size != expected` 拦截，导致实机提取的 `m3.bin`（`266,668` 字节）与预期 `266,684` 字节相差 16 字节时 QMI 返回 `-EINVAL (-22)`、驱动停在加载完成却**不扫描 AP**；改为 **`size > expected`** 才报 `-EINVAL`。
- `lmi_firmware.c` 对齐 `FW_RESIDENT_OFFSET = 0x01000000`，并参考 `alioth_mhi.c` 序列实现 `BHI_INTVEC (0x20)` 写 0、立即读 `BHI_STATUS`、64 位写入 `BHI_IMGADDR` 以及基于 `kmem_alloc_contig` 的物理连续 BHI 缓冲区。

### 3. 解决连网后系统卡死：`irq_group()` 无限拉包循环
- **根因**：`wifi/lx/src/lx_bus.c` 原 `irq_group()` 使用：
  ```c
  do {
      done = ath11k_dp_service_srng(group->ab, group, DATA_BUDGET);
  } while (done >= DATA_BUDGET);
  ```
  高流量时环形队列每轮都达 64 帧，循环永不结束，长期占住 `bus.service` 互斥锁，饿死 `irq_ce()` 并让 `wifi-irq` 跑死整核。
- **修复**：改为类似 Linux NAPI 的单轮预算——每次仅处理最多 **`DATA_BUDGET = 64`** 帧即解锁，若仍有数据则重新使能组中断；同时在 `lx_irq_runs()` 的中断向量循环中每处理 2 个向量调用 `thread_block` 让出调度。

### 4. 已知限制
- 在某些**无外网 IPv6 出口**的路由器下，Safari 可能因 Happy Eyeballs 等待 IPv6 超时而卡在加载阶段；手机热点等具备正常连通性的网络可正常工作。

---

## 二、蓝牙与蓝牙耳机音频 (`BTAudioHALPlugin`)

对应源码与补丁：
- [patches/kernel/05-bluetooth-coex.patch](../patches/kernel/05-bluetooth-coex.patch)（`umi_pcie.c` 链路等待放宽至 `250000` us）
- [patches/kernel/hakios.umi_bluetooth.c](../patches/kernel/hakios.umi_bluetooth.c)
- [patches/userland/inject_bluetooth.c](../patches/userland/inject_bluetooth.c)、[patches/userland/umi_bluetool.c](../patches/userland/umi_bluetool.c)

要点：
1. **Wi-Fi / 蓝牙协同**：两者共享 QCA6390 与供电轨，保持共享电源稳定与 PCIe/UART 初始化不互抢。
2. **`BTAudioHALPlugin` 音频输出打通**：
   - `mediaserverd` 需要系统卷中的 `BTAudioHALPlugin.driver`（自备官方 iOS 16.5 IPSW 提取，不随仓库分发）以及 `com.apple.BTServer.le.plist` / `com.apple.BTServer.avrcp.plist`。
   - **关键时序**：开机早期 `bluetoothd` 会先因 QCA6390 尚未下载完固件退出，直到 `umi_bluetool` 完成加载后 `bluetoothd` 才稳定在线；而更早启动的 `mediaserverd` 不会主动回连。在 `SpringBoard` 就绪后重启一次 `mediaserverd`，即可稳定建连 `com.apple.BTAudioHALPlugin.xpc`，实机验证蓝牙耳机配对与音频输出正常。

---

## 三、外放扬声器 (`TFA9874` + ADSP `sound=4`)

对应源码与补丁：
- [patches/kernel/03-audio-sd0-fix.patch](../patches/kernel/03-audio-sd0-fix.patch)（修改 `bsd/dev/hakios.sound.c`）
- [patches/kernel/hakios.tfa.c](../patches/kernel/hakios.tfa.c)
- [patches/loader/02-loader-lmi-full.patch](../patches/loader/02-loader-lmi-full.patch)

实机排查与修复了以下 5 个层面：
1. **TLMM 南北引脚块分离**：SM8250 上 MI2S 引脚（`gpio138` BCK、`gpio141` WS、`gpio139` SD0、`gpio140` SD1）位于 **`WEST tile`（`0x0f100000`）**，而 TFA9874 控制引脚（`gpio119` SDA、`gpio120` SCL、`gpio114` enable、`gpio100` irq）位于 **`NORTH tile`（`0x0f900000`）**；写入错误引脚块会导致直接复位。
2. **弃用 16-bit 回退路径，改用 8-bit `tfa_rmw8()`**：旧路径在 `tfa_probe >= 5` 时会将 `SYSCTRL (0x00)` 覆写为 `0`。`hakios.tfa.c` 改为严格按 `tfa9874_specific()` 写入解锁密钥（`0x0f=0x5a6b`、`0xa0=fb^0x005a`、`0xa1=0x005a`）和 `V1.16 (0x0c74)` 表。
3. **补齐 `tfa98xx.cnt` 参数与消除 `TDMERR=1`**：
   - 保留 POR TDM 基线并按 `lmi` 校准写入 `0x02/0x20/0x21/0x22/0x58/0x61/0x62/0x64/0x66/0x68/0x76/0x83/0x85/0x88/0x8f/0xc4/0xf8` 参数位域。
   - 原 `0x23` 同时打开了 `TDMCSE=1`、`TDMVSE=1`（TX IV-sense 回传槽），在仅 RX 的 ADSP `PRI_MI2S_RX` 下持续触发 `TDMERR=1`；改为仅启用 `TDMSPKE=1` 后错误标志清零。
4. **修复无声最核心根因：`SD1` → `SD0 (gpio139)`**：
   - 此前功放锁相与时钟正常却完全没声音，因为 `afe_on()` 使用了 `channel_mode = 2`（`SD1 / gpio140`），而 `lmi` 设备树（`qcom,msm-mi2s-rx-lines = <0x01>`）规定 RX PCM 数据线在 **`SD0 / gpio139`**（`gpio140` 仅作输入）。改为 `channel_mode = 1`（`SD0`）后立刻发出声音。
5. **稳定后重激活功放 + 恢复正常音量**：
   - 在 ADSP 拉起 `PRI_MI2S`（3.072 MHz BCK + 48 kHz WS）后调用 `hakios_tfa_engage()`：翻转 `TDME 0->1`、清除 `0x44`/`0x10`/`0x11` 粘滞中断，并重申 `MANSCONF=1`、`SYSCTRL = 0x0018`（`DCA=1 AMPE=1 PWDN=0`），实机进入 `MANSTATE=9`。
   - 加载器中移除测试期 `sound_gain=0` 限制，恢复正常默认音量。

---

## 四、构建前从自己设备提取闭源固件（仓库不提供）

- **GPU**（`fw-gpu/`）：`/vendor/firmware/a650_*`（`gmu.bin`、`sqe.fw`、`zap.mdt`、`zap.b*`）
- **Wi-Fi / 蓝牙**（`fw-wifi/`、`fw-bluetooth/`）：QCA6390 对应的 `amss.bin`、`m3.bin`、`bd_j1gl.elf` / `board.bin`、`htbtfw20.tlv`、`htnv20.bin`
- **触控 / ADSP / 相机表**：从自己手机的 Android 分区提取；其中相机初始化表 `lmi_imx686_tables.h` 需自设备的 `com.qti.sensormodule.lmi_sunny_imx686_wide_mp_st.bin` 本地生成。
- **iOS 用户态与 `BTAudioHALPlugin.driver`**：由用户自备官方 iOS 16.5 IPSW 在本地解包提取。
