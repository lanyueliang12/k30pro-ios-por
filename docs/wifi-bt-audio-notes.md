# Wi-Fi、蓝牙音频与 TFA9874 外放说明（含闭源固件自提指引）

## 1. Wi-Fi (QCA6390 / `ath11k`)

关键代码改动见 [patches/kernel/04-wifi-qca6390-napi-and-m3.patch](../patches/kernel/04-wifi-qca6390-napi-and-m3.patch)、`hakios.umi_wifi.c` 与 `lmi_firmware.c`：
- **连网卡死根因**：`wifi/lx/src/lx_bus.c` 的 `irq_group()` 原 `do { ... } while (done >= DATA_BUDGET)` 在高吞吐时持锁不放并饿死 `irq_ce()`。改为类似 Linux NAPI 的单轮 `DATA_BUDGET = 64` 后重新使能中断，并在 `lx_irq_runs()` 加调度让出点。
- **固件校验与偏移**：修正 `FW_RESIDENT_OFFSET = 0x01000000`，`lx_os_radio_firmware_memory()` 改为 `size > expected` 才返回 `-EINVAL`（解决 `m3.bin` 差 16 字节导致 `-22` 不扫描的问题）。
- **已知问题**：无外网 IPv6 出口的特定路由器下，Safari 可能因 Happy Eyeballs 卡在加载阶段；手机热点等正常网络可用。

## 2. 蓝牙与蓝牙耳机音频 (`BTAudioHALPlugin`)

- 核侧：`hakios.umi_bluetooth.c` 与 `umi_pcie.c`（协同 QCA6390 共用电源轨与状态）。
- 用户态：`inject_bluetooth.c`、`umi_bluetool.c`；补充 `com.apple.BTServer.le.plist` / `avrcp.plist` 并在 `SpringBoard` 就绪后重启 `mediaserverd`，确保 `com.apple.BTAudioHALPlugin.xpc` 建连。

## 3. 外放扬声器 (`TFA9874` + ADSP `sound=4`)

见 [patches/kernel/03-audio-sd0-fix.patch](../patches/kernel/03-audio-sd0-fix.patch) 与 `hakios.tfa.c`：
- 修复 `afe_on()` 数据线错配：按 `lmi` DTS（`qcom,msm-mi2s-rx-lines = <0x01>`），将 `channel_mode` 从 `2`（`SD1 / gpio140`）改为 **`1`（`SD0 / gpio139`）**。
- `hakios.tfa.c` 补齐 NXP 8-bit 寄存器布局保序配置与 `MANSCONF`，关闭在纯 RX 模式下引起 `TDMERR` 的 TX IV-sense 槽位。

## 4. 构建前从自己手机提取闭源固件（仓库不提供）

构建脚本所需的厂商固件需通过 `adb pull` 从本人设备的 Android 分区提取并放入对应本地目录（已被 `.gitignore` 忽略）：
- **GPU**（`fw-gpu/`）：`/vendor/firmware/a650_*`（`gmu.bin`、`sqe.fw`、`zap.mdt`、`zap.b*`）
- **Wi-Fi / 蓝牙**（`fw-wifi/`、`fw-bluetooth/`）：QCA6390 对应的 `amss.bin`、`m3.bin`、`bd_j1gl.elf` / `board.bin`、`htbtfw20.tlv`、`htnv20.bin`
- **触控 / ADSP / 相机表**：从设备自带分区提取；若重新生成本地相机寄存器表，需自设备 `com.qti.sensormodule.lmi_sunny_imx686_wide_mp_st.bin` 生成 `lmi_imx686_tables.h` 后再编入。
- **iOS 用户态与 `BTAudioHALPlugin.driver`**：由用户自备官方 iOS 16.5 IPSW 在本地解包提取。
