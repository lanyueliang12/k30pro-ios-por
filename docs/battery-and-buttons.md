# 电量（`PM8150B FG-Gen4`）与实体按键（`PM8150`）修改说明

---

## 一、实时电量：`PM8150B FG-Gen4` + `SMB5` over SPMI

对应源码：[patches/kernel/hakios.battery.c](../patches/kernel/hakios.battery.c)（第 163–416 行）

### 1. 原来存在的问题
1. 上游基线默认需要 `battery=1` 与 `battery_shared_pa`（由特定 loader 传 UEFI 共享内存页），未传参时驱动直接不工作。
2. 早期通过 `SMB5 CHGR (0x210)` `+0xe2` / `+0x0b` 配合平滑窗口读电量，实机真实电量在 30–31% 时会跳变显示成 `48%` / `52%` / `100%`，且电压和电流均读作 `0`。

### 2. 修复方案与寄存器映射
`hakios_battery_init()` 改为默认启用（仅当 `battery=0` 时关闭）；当未传 `battery_shared_pa` 时直接调用 `batt_spmi_start()`，通过高通 **SPMI Arbiter**（`CORE 0x0c440000`、`CNFG 0x0c40a000`、`OBSERVER 0x0e600000`）按 PPID 自动检索通道（512 通道上限），直接读取 `lmi` 的 **`PM8150B`（SPMI slave 2）**：

| PPID | 外设 | 寄存器 | 数据含义与换算公式 |
|---|---|---|---|
| `0x240` | `fg-batt-soc@4000` | `0x09` (`MONOTONIC_SOC`) | 原始值 `0..255` 线性换算至 `0..100.00%`：<br>`(msoc_raw * 10000 + 127) / 255` |
| `0x241` | `fg-batt-info@4100` | `0xa0..0xa1` (`VBATT`) | `u16 LE`，每 LSB = `15625 / 128 uV`（`8 V / 65536`） |
| `0x241` | `fg-batt-info@4100` | `0xa2..0xa3` (`IBATT`) | `s16 LE`，每 LSB = `78125 / 256 uA`（`10 A / 32768`）；高通约定充电为负，写入 iOS `IOPMPowerSource` 前**取反转为正** |
| `0x210` | `chgr@1000` | `0x06 & 0x07`、`0x9b` | 充电模式（`0..4` 充电中，`5` 满电终止）与温度（°C） |
| `0x213` | `usb@1300` | `0x10` bit 4 | `USBIN_PLUGIN`（外接电源插入检测） |

`battery_thread()` 每 2 秒轮询一次，并通过 `hakios_battery_report()` 喂给 IOKit `IOPMPowerSource`，使 iOS 电量百分比、充电图标、电池电压/电流/温度均实机恢复正常。

---

## 二、实体按键：电源键与音量加/减

对应源码：[patches/kernel/hakios.buttons.c](../patches/kernel/hakios.buttons.c)

### 1. 原来的问题
- 上游驱动是按其他机型（`PMK8350` `0x13` + `PM7325 GPIO6` `0x18d`）写的，`lmi` 上压根找不到这两个外设，且此前将音量上键误指到 `pm8150@0 gpio1 (0x0c0)` 或在 `buttons_poll()` 里循环扫描未经过 `find_channel()` 的数组（`channel=0`），读到无关通道低电平后永久锁死在 **`vol-up HELD`**。
- 此外旧代码受 `buttons=1` 与 `pon=`/`pin=` 限制。

### 2. 修复方案
对照 `lmi` 实机设备树修正 SPMI 外设 ID 与轮询逻辑：
- **电源键（锁屏键 `KPDPWR_N`）与音量减键（`RESIN_N`）**：映射 `pon` 到 `pmxprairie@8` 的 power-on 块 **`id = 0x008`**（slave 0，寄存器 `0x800` 实时状态位）。
- **音量上键**：将 `pin` 修正为 `pm8150@0 gpio6`，即 **`id = 0x0c5`**（由 `identify()` 校验 `GPIO_TYPE` / `subtype` 并绑定到仲裁器对应通道后，由 `buttons_poll()` 直接轮询 `&pin`）。
- 驱动程序全程**只通过 Arbiter observer 通道读状态**，不改写任何 PMIC 供电或引脚配置；按键事件通过 `hakios_touch_post` / `/dev/hakios-touch` 注入 iOS HID 服务，实机确认电源键、音量加、音量减均可正常响应。
