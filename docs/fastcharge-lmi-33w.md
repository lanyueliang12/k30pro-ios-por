# Redmi K30 Pro (`lmi`) iOS 33W 快充（USB-PD 3.0 PPS + TI BQ25970）

**日期**: 2026-12-24  
**涉及文件**:
- `patches/kernel/hakios.battery.c`
- `patches/kernel/hakios.usb.c`（新增串口 `chglog` 导出 64 KB RAM 黑匣子日志）
- `patches/userland/hakiostools/main.m`（新增「快充控制」与「快充实时遥测」界面）

## 1. 硬件与协议核实（依据出厂 DTS 与实机探测）

- **PM8150B (`slave 2`, `0x210..0x217`, arb ch `30..37`)**：`owner_mask = 0xff`，AP 拥有 `chgr` / `dcdc` / `batif` / `usb` / `dc` / `typec` / `misc` / `pdphy` 全部控制权。
- **TI `BQ25970` 独立 2:1 电荷泵 @ `5-0066`**：SOUTH GPIO `44/45`（SDA/SCL），WEST GPIO `152`（`vbus_dis`）/ GPIO `157`（`bq_int`），实测 `id=0x10`，`POR 00..15` 为 `2a a9 80 80 80 1b 79 64 0b 46 20 44 07 06 00 c9 00 00 47 10 28 2f`。
- **`vdd_pdphy`**：RPMh `ldoa2 = 3072 mV`。
- **安全硬边界（`j11sun_4700mah` non-FFC）**：
  - `non-FFC` 最高 `4450 mV`，软件在 **`4400 mV`** 软退出电荷泵；
  - `PPS` 请求严格钳制在 `<= 11000 mV` / `<= 3000 mA`，`Fixed <= 12000 mV`；
  - `BAT_OVP=4525 mV`、`BUS_OVP=12000 mV`、`BUS_OCP=3750 mA`、`WDT=5s ON`、`TDIE` 硬件过温保护 ON；
  - `JEITA`：`<=0°C / >=58°C` 停充，`>=45°C` 退出电荷泵并限制 SMB5 `<=1200 mA`。

## 2. 实机验证结果

- **USB-PD 3.0 握手**：对齐 `PD_MSG_CONFIG (0x40)` 与 TX 头 `rev`/`RETRY_COUNT`，补齐 `TX_CONTROL=0` 读回延迟及每次 TX 后 `2ms × 100~150` 轮询 `PD_RX_ACK`，**47ms 完成 `Source_Capabilities → Request → Accept → PS_RDY`**，零 Hard Reset。
  - 实测识别 33W 充电器 4 档 PDO：`5V/3A`、`9V/3A`、`12V/2.5A`、`PPS 5.0–11.0V / 3.0A`。
  - 实测识别 6 档 PD 3.0 电源（含 `PPS 3.3–11.0V / 5.0A`）。
- **内置 SMB5 Fixed `9V/2A`（`chg_pd_req_9v=1`, `chg_pps_arm=0`）**：稳态 `vb=8029–8256 mV`、`icl=2000 mA`（约 **16.5 W**），零故障。
- **`BQ25970` 2:1 `PPS`（`chg5b-pps`）**：连续稳定运行 `>30 s`，峰值 **`9186 mV × 2114 mA = 19.42 W`**（2:1 降压后约 `4.2 A` 入电池），结温 **`46.0–48.0°C`**，全程 **`fl=0`**。
  - 该轮电池端电压 `ba` 已达 `4374 mV`（接近 `non-FFC 4400 mV` 软退出线），闭环上限 `2×VBAT+1200` 自动限制电压保护电芯；低电量区间可进一步测试 `2.5–3.0 A`。
- **会话级撤防**：超时或连续失败 3 次仅置位 `chg_cp_session_disarm=1`，不再清零用户的 `chg_pps_arm`；每次重新插线自动清零并重新尝试 PPS。

## 3. 默认开关与控制接口

- 内核默认（仍支持 `lmi_chg=0/1/2` 启动参数覆盖）：
  - `kern.hakios.chg_mode = 2`（PD 3.0 PPS 自动识别，非 PD 回退 SMB5）
  - `kern.hakios.chg_pps_arm = 1`（自动启泵 2:1 `BQ25970`）
  - `kern.hakios.chg_max_ma = 3000`（默认拉满原厂 DTS 3A 上限，可调 `1500/2000/2500/3000`）
  - `kern.hakios.chg_pd_req_9v = 0`（关闭启泵锁后可用于无泵 Fixed `9V/2A`）
- **HakiosTools「工具箱」**：提供「模式 / 限流 / BQ25970 2:1 启泵 / Fixed 9V (无泵)」四项控制及实时 `VBUS/IBUS (W)`、`VBAT/IBAT`、`TDIE/电池温/FLT`、`PDO/请求` 遥测（定时器原地更新标签，不触发 `reloadData`）。
- **串口调试 (`COM10`)**：`usb> chglog` 导出 64 KB RAM 充电黑匣子日志。
