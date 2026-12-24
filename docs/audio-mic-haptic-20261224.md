# 音频（TFA9874）、麦克风（`hakios.mic.c`）、ADSP 与线性马达（AW8697）

> 对应源码：`patches/kernel/hakios.sound.c`、`patches/kernel/hakios.tfa.c`、`patches/kernel/hakios.mic.c`、`patches/kernel/hakios.adsp.c`、`patches/kernel/hakios.haptic.c`、`patches/kernel/hakios.umi_wifi.c`、`patches/kernel/hakios.umi_bluetooth.c`。

## 1. 扬声器音频路由与 TFA9874 功放

- 放弃来自 SC7280 的 `PRI_TDM_RX_0 (0x9000)` 路径，使用 `lmi` 实机通路 **`PRIMARY_MI2S_RX` (`0x1000`, `CLOCK_PRI_MI2S_IBIT = 0x100`)**。
- TLMM 引脚修正到 SM8250 **WEST tile (`0x0f100000`)** 的 GPIO `138/141/139/140`，避免误写 NORTH tile 触发重启。
- `hakios.tfa.c` 驱动 I2C `0x34`（GPIO `119/120`，enable GPIO `114`，irq GPIO `100`）上的 NXP **TFA9874**（`DEVICE_ID = 0x0c74`，V1.16 初始化序列 + TDM/I2S 解锁）。

## 2. TFA9874 硬件通话音量（2026-12-24）

- 根因：未向 ADSP 注册 CVP 音量校准表（`0x11374`/`0x1307b`），导致 `VSS_IVOLUME_CMD_SET_STEP (0x112c2)` 恒返回 `w1=0x1` (`ADSP_EFAILED`)。
- 解决方案（`hakios.tfa.c` + `hakios.voice.c` + `hakios.sound.c` + `hakios.buttons.c`）：
  - 通话中先读取再写入（避免无条件重写 `0x52`/`0x00` 导致静音）。
  - 将 `AMPGAIN` (`0x52[12:5]`) 降至 **`24 (0x431c)`**（默认 `190 / 0x57dc` 下 `TDMSPKG` `0..15` 饱和无差异）。
  - 实测 `TDMSPKG` (`0x61[9:6]`) 为反向衰减（`0` 最大，`15` 最小），映射表设为 `{15(mute), 15, 12, 8, 4(默认), 0(最大)}`。
  - 档位 `0` 使用可写的 `SYSCTRL.AMPE=0` 硬静音（`MANMUTE` 仅只读状态）。
  - 挂断恢复默认 `AMP=190 (0x57dc) / TDMSPKG=4 / AMPE=1`，且静音档位 `0` 重置为 `4`。
  - 导出只读 `sysctl kern.hakios.voice_vol_state`，由 SpringBoard（`hk_incoming.m`）显示左侧竖向毛玻璃音量条 HUD。

## 3. 麦克风 (`hakios.mic.c`, `mic=4`)

- 补充 **`ensure_map()`** 映射防护与 **`mic_lmi`** 分支。
- 修正 `lmi` 的 TLMM 复位脚与 **SoundWire 引脚数 / 寄存器读取路径**，避免越界访问导致内核崩溃。
- 实测 `sound=4 / mic=4` 播放与录音/通话上行均正常。

## 4. AW8697 线性马达 (`hakios.haptic.c`)

- 适配 SM8250 `lmi` 独立路径：QUP11 I2C 在 SOUTH TLMM (`0x0f500000`) GPIO `60/61`，复位/中断在 WEST TLMM GPIO `135/134`（固件来自设备本身 `/vendor/firmware/aw8697_haptic.bin`，本仓库不含该固件）。
- `UMI_HAPTIC_MAX_GAIN` 从 `0x40` 提升至 `0x68`（支持 boot-arg `umi_haptic_gain` 覆盖），同步调整 `BST_VO (0x3a)` 升压策略。
- 开启 `level == 5` 静默日志 (`quiet_puts`) 减少高频触摸卡顿。

## 5. Wi-Fi / 蓝牙启动门控 (`hakios.umi_wifi.c` / `hakios.umi_bluetooth.c`)

- 新增 `umi_wifi_open_bt_gate()` / `hakios_wifi_wait_for_bt_gate(25)`，替代原先盲等 8 秒。
- PCIe 重枚举失败自动重试 3 次，补全毫秒级启动耗时日志。
