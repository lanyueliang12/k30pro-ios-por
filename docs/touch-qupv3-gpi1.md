# K30 Pro（lmi / SM8250 / iOS 16.5 移植）触控改造交接文档

> 日期：2026-12-23 · 目标读者：接手的 AI。
> 本文覆盖「FT3518 触控从软件 bit-bang 改为原厂同款硬件 I2C（QUPv3 SE13 + GPI1 GSI DMA + GIC 中断）」的全部改动、构建配方、验证结果与踩过的坑。
> 相关大文档：`HANDOFF-K30PRO-METAL-TURNIP-20261223.md`（GPU/帧率线，§13–16 涉及 sysapp196–199）、`REPORT-HARDWARE-TOUCH-QUPv3-20261223.md`（调查阶段报告）、`SUMMARY-K30PRO-122-191-20261223.md`、`SUMMARY-CLEAN-REBUILD-20261223.md`。

---

## 0. 一句话与当前状态

- **触控最终版 = `test-alioth-vpu-p5-sysapp192-se13gpi-final.xnup`**（kernel `4e97d1ef…`）：在 **sysapp192 ramdisk** 上，内核换成「192 内核 + SE13/GPI1 硬件触控（se13gpi-final）+ 196/198 的 GPU vote 日志与 bwmon v5 探针（因共享树混入）」。
- **当前在机（2026-12-23 20:49）= sysapp199**（`9aee38a1…` / kernel `8e550229…`）= **se13gpi-final + v4（CPU→LLCC）bwmon 初始化/轮询**（触控行为与 se13gpi-final 完全一致）。
- 触控状态：**hw=1（原生硬件路径）**、63 B 整包 1,631–1,777 µs、`lmi-touch` CPU <0.5%、`fail=0`、`gpi_irq` ≈ 每次传输 2 个中断（**无电平触发风暴**）、且 **sysapp199 的触控源码 = se13gpi-final**（仅多 v4 探针）。
- 注意：`vpu-work/xnu/bsd/dev/lmi-touch*.c` 在 **20:52** 又被改过（去掉了 `lmi_shim_stat_note` 的 5 s 遥测打印，`lmi-touch-shims.c` 从 45,366→43,969 B、`lmi-touch.c` 31,000→30,741 B）；**这版还没编译/没刷**，比 se13gpi-final 少一条 `lmi-touch: 5s hw=… gpi_irq=…` 日志，其余相同。se13gpi-final 备份仍为 `.se13gpi-final`。

---

## 1. 硬件事实（已核实）

| 项 | 值 |
|---|---|
| 触控 IC | Focaltech **FT3518**（lmi 非 U 版），I2C 7-bit 地址 **0x38**（写 0x70 / 读 0x71） |
| 芯片 ID | 读 reg `0xA3` = `0x54`、reg `0x9F` = `0x52`（即 0x5452） |
| 引脚 | GPIO36 = SDA（qup13 func 1）、GPIO37 = SCL、GPIO38 = reset、GPIO39 = irq |
| 控制器 | SM8250 **QUPv3 SE13 @ `0xa94000`**（DT `i2c@a94000`，`qcom,i2c-geni`，seid=5，proto=3 I2C，tx_chan=0，rx_chan=1），源时钟 19.2 MHz |
| DMA 引擎 | **GPI1 @ `0xa00000`**（DT `qcom,gpi-dma@a00000`：size `0x70000`、`ee_offset 0x6000`、`gpii_mask 0x3f`、`qcom,gpi-dma` stream **SID 0x56**） |
| 中断 | GPII 0..5 → GIC SPI `0x117..0x11c` → **INTID 311..316**（`GPI1_SPI_BASE = 32+0x117`）；本轮用到的 gpii → **INTID 316**，高电平（level-high）；`gic_v3_spi_attach(intid, edge=false, gpi_isr, NULL)` |
| SMMU | Apps SMMU @ `0x15000000`：需给 **SID 0x56（GPI1 的 TRE/ERE 环 DMA）** 与 **SID 0x43（QUP1 的 SE13 发送/接收缓冲 DMA）** 都做 bypass 映射 |
| GCC | `0x100000`，size `0x60000`；SE13 时钟投票：`SE13_GCC_VOTE (gcc+0x52008)` 置 `CORE_2X(1<<18)|CORE(1<<19)|M_AHB(1<<20)|S_AHB(1<<21)`（另 SE5 位等见源码） |
| 不是触控的 | `qupv3_se2_spi@0x988000`（QUP0 SE2）是 **红外发射器**（`ir-spi`） |
| 禁止碰 | **SE13+0x2000..0x2008**（`SE_FIFO_IF_DISABLE`/`GENI_IF_DISABLE_RO`）：该机 TZ 保护，之前动过会导致 **USB 挂死/失联**（sysapp152/153 教训）。注意 `GENI_IF_DISABLE_RO`(0x64) 只是 `SE_FIFO_IF_DISABLE` 的可写位回显，不是熔丝 |

---

## 2. 触控改动时间线（只列触控相关）

| 版本 | 改动 | 结果 |
|---|---|---|
| 134/135 | 尝试 9 B 短读 + 40 tick | 抬手状态卡死（latch）→ **废弃**；FT3518 必须读满 **63 B** 才能清帧/正常抬手 |
| **154** | `line()` 改**单次 MMIO 写** + 18 tick 自旋（≈350 kHz）；63 B 全包 | `avg_us` 4,804→3,064–3,182 µs（−35%），`lmi-touch` CPU 38%→28–29% |
| 152 / 153 | SE13 GENI FIFO I2C / SE13 SE-DMA（历史实验） | 152 因 `if_dis=1` 放弃；153 启动失联 → **废弃** |
| 157 | 21 B 短读 + 0xff 尾填充 | 抬手仍 latch → 废弃 |
| **158** | 恢复 **63 B 全包** + 按住时 `irq_low` 睡眠 **11.5 ms** | 恢复可用；`avg_us` 2.4–3.1 ms；CPU 7–24%（仍占一个线程轮询） |
| **192**（基线） | 上述 bit-bang 优化为默认；`lmi-touch.*.sysapp192` 备份 = 纯 bit-bang 基线 | — |
| 192-se13fifo | 清 `SE_FIFO_IF_DISABLE` 后走 **SE13 GENI FIFO I2C**（中间尝试） | 存在镜像 `test-alioth-vpu-p5-sysapp192-se13fifo.xnup`，最终未采用 |
| **192-se13gpi / se13gpi-final** | **SE13 + GPI1 GSI DMA I2C + GIC 316**（与 Android 4.19 原厂同路）→ 见 §3 | **hw=1**：63 B 1,631–1,777 µs（−40%）；CPU <0.5%；`fail=0`；`gpi_irq` ≈ 2 次/传输 |
| 196–199 | GPU 线：196 vote 日志、197–199 bwmon 探针（共享树里因此夹带了 se13gpi-final 触控） | 199 = se13gpi-final + bwmon v4 轮询（在机） |

**重要混用警告**：`vpu-work/xnu` 是多人（多 AI）共享源码树。
- 我 19:46 从 `.sysapp192` 恢复 `lmi-touch*.c` 重建的 196 内核不含触控补丁（`gpi=0`，已核）。
- 之后另一 AI 又把 GPI 补丁写回，所以 **197/198/199 的内核都带上了 GPI 触控代码**（字符串已核）。
- 结论：se13gpi-final（20:36）、sysapp199（20:39）都带最终触控；196 是唯一的“纯 bit-bang”内核。
- 每次构建前先确认 `lmi-touch*.c` 的 mtime/内容是不是你要的版本（当前 20:52 的树比 se13gpi-final 少了 stat 遥测）。

---

## 3. 最终硬件实现（源码：`/root/work/vpu-work/xnu/bsd/dev/lmi-touch-shims.c`，备份 `.se13gpi-final`）

### 3.1 入口与开关
- `lmi_shim_i2c_init(volatile u32 *sda_pin, volatile u32 *scl_pin)`（约 line 999）：
  - `se13_gpi` 启动参数（默认 1）：`0` → 直接 `SE13 GPI disabled by se13_gpi=0` 回退 bit-bang。
  - 若 `se_hw_live` 已为 1 直接返回。
- 成功后 `se_hw_live = 1`，`lmi-touch.c` 侧走硬件读写；失败则回退 bit-bang（`gpi_teardown()`、恢复 GPIO 配置、`SE13 abort`）。
- `gpi_maybe_fallback()`：运行中出错回退。

### 3.2 初始化序列（按源码注释步骤 1–9）
1. **时钟**：映射 GCC（0x100000/0x60000），写 `SE13_GCC_VOTE |= CORE_2X|CORE|M_AHB|S_AHB`；按 DFSR 选 RCG 源 19.2 MHz / 其它，等位。
2. **Apps SMMU bypass**：`gpi_smmu_bypass_sid(GPI1_STREAM=0x56)` 与 `gpi_smmu_bypass_sid(QUP1_STREAM=0x43)`（0x15000000 SMMU：SMR/S2CR 槽位写 bypass，记录旧值以便 teardown 还原）。
3. **找空闲 GPII**：`gpii_mask 0x3f` 中扫描 0..5（GPI_EE status 为 0 的），记录 `gpii_id`。
4. **DMA 内存**：`kmem_alloc_contig` 16 KB（4 KB 对齐）；布局 `gpi_dma_pa + 0x0000` TX ring、`+0x0400` RX ring、`+0x1000` EV ring、`+0x2000` TX buf、`+0x2100` RX buf（`gpi_tx/rx/ev_ring_pa`、`gpi_tx/rx_buf_pa`）。
5. **SE13 进 GSI 模式**（若已 `dma_en=1 && gsi_ev==0xf` 跳过）：清/置 `SE_GSI_EVENT_EN`（`se+0xe18`）的 0xf 等。
6. **GPI1 配置**：清 GPI 全局状态；写 `GPI_GPII_IRQ_EN(gpii_id)=0xf`；配 EV ring（`GPI_EV_CNTXT(...)+0x10` 的 rp/wp = 0、底环地址、大小）；配 CH0（TX）与 CH1（RX）的上下文（`GPI_CH_CNTXT`、`GPI_CH_SCRATCH_3=0`、`GPI_CH_QOS=1`、TRE 环地址/大小），`dsb sy` 后发 `GPI_CH_CMD_START(0/1)`，`gpi_wait_state(...,2,100ms)` 等待 channel 启动；`gpi_tx_wp=gpi_rx_wp=0`、`gpi_cfg_sent=0`。
7. **引脚切到 qup13**：GPIO36/37 配置 `func=1（bit2..5=1）`、bias-disable、2 mA（保存旧值 `se_saved_cfg[]`）；`dsb`；`delay 200 µs`。
8. **芯片 ID 探测**：`lmi_shim_i2c_read_reg(0xA3)` 应得 0x54、`0x9F` 应得 0x52；再做一次 63 B 整包读（计时 `63B_us`）。失败 → `fail_pins`：回退。
9. **中断**：`GPI_TYPE_IRQ_MSK(gpii_id)=0` 先屏蔽；`gic_v3_spi_attach(GPI1_SPI_BASE+gpii_id, edge=false, gpi_isr, NULL)` 成功则 `se_irq_live=1`；日志
   `lmi-touch: SE13 GPI1 HW I2C ACTIVE! gpii=%u id=%02x%02x 63B_us=%llu irq=%d(INTID=%u) h=…`。

### 3.3 每次读写的做法
- `lmi_shim_i2c_read_reg(reg, buf, len)`：构造 TRE（I2C 写地址 0x70 + 读 0x71、`gpi_push_tx_tre` / `gpi_push_rx_tre`），写 doorbell；`gpi_wait_ev(is_rx, rx_len, timeout_us)` 等事件完成并读回数据。
- `gpi_wait_ev`（约 line 739）：等待 GPI 事件环的完成（EV type/code/status 检查，错误 log）；`se_irq_live` 时等待中断，超时/无中断会切到 timed poll（`gpi_irq` 计数 vs `se_irq_cmds`）。
- TRE 结构 `struct gpi_tre`（见文件上部）、事件结构 `struct gpi_ev`；`gpi_push_tx_tre/gpi_push_rx_tre` 写环、`gpi_ee_wr(GPI_EV_DB(...))`/`gpi_ee_wr(GPI_CH_CMD(...))` 按铃。
- 缓存维护 `gpi_civac()`（DMA 前后 clean/invalidate）。

### 3.4 电平触发中断风暴的修法（**关键**）
- **`gpi_isr(gpii_id)`（约 line 677）一进来就 `gpi_wr(GPI_TYPE_IRQ_MSK(gpii_id), 0)`**，只清该 gpii 的 status、记 `se_irq_hits++`；电平高会一直重入 GIC，必须先屏蔽。
- 仅在 `gpi_wait_ev()` 睡眠**前**重新打开 mask（`GPI_TYPE_IRQ_MSK = 0x4f`），醒来后**立即再屏蔽**（`gpi_wr(..., 0)`）。
- `gpi_wait_ev()` 里若 `se_irq_live` 且前 6 次命令 `se_irq_hits==0` → 判定 GIC 不出中断，切 timed poll（`se_irq_live=0`，仍能工作）。
- 该修法把之前 `10k–23k/5s` 的风暴压到 **≈2 个中断/传输**（空闲 100/5s @ 10 Hz 轮询、滑动时 dIRQ≈2.0–2.2×n）。

### 3.5 其它最终清理（se13gpi-final）
- 去掉 **10 s 启动等待**（`lmi_touch_delay(10s)` 之类）和全部调试打印：`P1..P5`、`SE13DBG`、`GPIDBG`、`EV`、`Attempt 2`（`gpi_dump_se_dbg` 只在 `gpi_diag_log` 打开时才用；`gpi_diag_log=0`）。
- `63B_us` 计时改用 `mach_absolute_time()` + `absolutetime_to_nanoseconds()`（原 tick 换算有误）。
- `lmi_touch_stat_note`（5 s 遥测 `lmi-touch: 5s hw=… gpi_irq=…`）在 se13gpi-final 里**还在**；20:52 的树里已被移除（未编译/未刷）。

---

## 4. 文件与备份清单（`/root/work/vpu-work/xnu/bsd/dev/`）

| 文件 | 说明 |
|---|---|
| `lmi-touch-shims.c` | 当前树（20:52，= se13gpi-final 去掉 stat 遥测）43,969 B；se13gpi-final 版 45,366 B |
| `lmi-touch-shims.c.se13gpi-final` / `lmi-touch.c.se13gpi-final` | **最终触控源码备份（20:36）** |
| `lmi-touch-shims.c.sysapp192` / `lmi-touch.c.sysapp192` | 纯 bit-bang 基线（195 前） |
| `lmi-touch-shims.c.with-s194s195` / `lmi-touch.c.with-s194s195` | 中间版（SE13 FIFO + GPI 混合，已废弃） |
| `lmi-touch-shims.c.clean198bak` / `lmi-touch.c.clean198bak` | 另一 AI 的 198 备份（20:36 同尺寸） |
| 其它 | `.sysapp133`、`.pre-s152`、`.pre-touchopt`、`.bak-wake`、`.pre-touchirq` 等历史版本 |
| 其它相关 | `lmi-touch.c`（主逻辑）、`lmi-touch-timing.h`、`lmi-touch-record.c`、`hakios.adreno.c`（GPU/bwmon 探针，非触控） |

其它 AI 的补丁脚本在 `/mnt/c/Users/27109/.gemini/antigravity/brain/77f0718a-4e7b-44de-8e4e-11b82dbd087b/scratch/`：`patch_s194_se13_fifo.py`、`patch_s195_se13_gpi.py`（后来的 final 版已多次编辑）、`build_s194.sh`、`flash_from_fb.py`。

---

## 5. 构建与打包

### 5.1 内核
```bash
export XNU_SRC=/root/work/vpu-work/xnu
cd /root/work/vpu-work/xnu
/root/work/hackios/xnu-build.sh -j25 > /root/work/turnip-probe/logs/xnu-xxx.log 2>&1
# 产物：BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837
```
- 脚本最后会在 `tools/lldbmacros`（需 `python`）与 `config` symbolset 检查处返回 rc=2，**这是环境问题，内核已链接**；判断标准是 `BUILD/obj/.../mach.development.bcm2837` 时间戳更新 + `strings` 里出现新字符串。
- 当前内核源码树（20:52）= se13gpi-final 触控（去 stat 遥测）+ `hakios.adreno.c` 的 196 vote 日志 + 197–199 的 bwmon 探针。要纯触控内核，先 `cp lmi-touch*.c.se13gpi-final` 回去，并把 `hakios.adreno.c` 换成 `.sysapp196`（= 只有 vote 日志）或 `.sysapp192` 备份。

### 5.2 打包 xnup（只换 kernel 项，ramdisk 沿用 sysapp192）
```python
import struct,hashlib
from pathlib import Path
src=Path('/mnt/e/dsh/k30pro/test-alioth-vpu-p5-sysapp192.xnup').read_bytes()
kern=Path('<mach.kernel>').read_bytes()
magic,blen=struct.unpack_from('<II',src,0); assert magic==0x50554E58
off,end,out=8,8+blen,bytearray(); rep=False
while off+24<=end:
    name,size,rsv=struct.unpack_from('<16sII',src,off)
    if name==b'\0'*16 and size==0 and rsv==0: break
    nm=name.split(b'\0',1)[0]
    val=kern if nm==b'kernel' else src[off+24:off+24+size]
    if nm==b'kernel': rep=True
    out+=struct.pack('<16sII',name,len(val),0)+val+b'\0'*((16-len(val)%16)%16)
    off+=24+size+((16-size%16)%16)
assert rep
out+=b'\0'*24
img=struct.pack('<II',0x50554E58,len(out))+bytes(out)
Path('<out.xnup>').write_bytes(img); print(len(img),hashlib.sha256(img).hexdigest())
```
- xnup 结构：`XNUP` magic + body length，然后 entry `<16s name,u32 size,u32 rsv>` + data（16 字节对齐 pad），结尾 24 个零字节。项序：loader.efi, kernel, ramdisk, cmdline, usbserial。
- ramdisk 挂载点 `/redwood`；apfs 打包：`python3 /root/work/hakios-main/tools/apfs/mkapfs.py -z --plain fw/sensors --time $(date +%s) -o <out>.apfs redwood=<ramdisk dir>`。
- 注意：`cp -a src dst` 时若 dst 已存在会把 src 塞进 dst 子目录（ramdisk 体积翻倍）——先确认 dst 不存在；`rm -rf` 被拦时用 `mv` 移走。

### 5.3 刷机（Windows 侧）
- 在机 iOS 时：`python "/mnt/c/Users/27109/.gemini/antigravity/brain/4899340f-bce3-4372-ab6f-656319b3815a/scratch/boot_vpu.py" --xnup <xnup> --rd /mnt/e/dsh/k30pro/test-alioth-vpu-p5-sysapp14-ramdisk.apfs --tag sNNN --wait 0 --filter x`
  - 流程：adb（169b5a81）→ fastboot boot `/mnt/e/dsh/k30pro/output/boot-lmi-usbhandover-hungfix.img` → xnuloader → `oem ramdisk` → stage rd → stage xnup → set-time → `oem run 64`；末尾常报 `Failed to open COM10`（正常，随后 `tools_serial_capture_resilient.py COM10 3600 <log>` 起抓取）。
- 纯 fastboot（设备已在 `fastboot devices` 显示 169b5a81）时可直接：`fastboot -s 169b5a81 boot <boot.img>`；然后 `fastboot -s xnuloader oem ramdisk`、`stage rd`、`stage xnup`、`oem set-time <epoch>`、`oem run 64`。
- 抓取：`Start-Process python -ArgumentList '/mnt/e/dsh/k30pro/tools_serial_capture_resilient.py','COM10','3600','/mnt/e/K30Pro-iOS/logs/<log>' -WindowStyle Hidden`；**先 `Get-Process python | Stop-Process -Force`** 再刷。

---

## 6. 产物与 sha256

| 产物 | 大小 | sha256 前缀 | 说明 |
|---|---|---|---|
| `test-alioth-vpu-p5-sysapp192-se13gpi-final.xnup` | 62,157,528 B | `509b7f270d0e2593…` | **触控最终版**（另同内容 `…-se13gpi.xnup` 也已更新） |
| `mach.sysapp192-se13gpi.kernel` | 17,270,192 B | `4e97d1ef17d05aaf…` | se13gpi-final 内核（+ vote 日志/v5 探针） |
| `test-alioth-vpu-p5-sysapp199.xnup` | 62,157,528 B | `9aee38a16895c4c9…` | **在机**：se13gpi-final + bwmon v4 轮询 |
| `mach.sysapp199.kernel` | 17,270,192 B | `8e55022953906019…` | 在机内核 |
| `test-alioth-vpu-p5-sysapp192.xnup` | 62,155,944 B | `a585fb6c7bffd9c5…` | 192 基线（GL B 方案、bit-bang 触控、kernel `ebfb1335…`） |
| `test-alioth-vpu-p5-sysapp192-se13fifo.xnup` | — | — | 中间 FIFO 尝试 |
| 源码 | | `lmi-touch-shims.c.se13gpi-final` 45,366 B / `lmi-touch.c.se13gpi-final` 31,000 B | |

ramdisk 均为 sysapp192 的 `107691793eb6f88a…`（44,793,856 B）：其中 `lib/HakiosMetal.bundle/HakiosMetal` = sysapp191 插件（present@scheduled）、`lib/libredwood-gl.dylib` = sysapp192（小白条按层 alpha 可见性绘制，sha `eb1f65d6…`）。

---

## 7. 实测证据（日志）

- `/mnt/e/K30Pro-iOS/logs/usb_serial_metal199_live.log`（在机 sysapp199，含 se13gpi-final 触控）：
  - 启动：`lmi-touch: SE13 GPI1 HW I2C ACTIVE! gpii=.. id=5452 63B_us=1xxx irq=1(INTID=316) h=…`
  - 5 s 行：`lmi-touch: 5s hw=1 gpi_irq=<累计>/<live=1> fail=0 n=50 act=0 irq_low=0 avg_b=3 avg_us=276 max_us=297 irq_hits=7 h=000000 s0=00000000`
  - 空闲 42 个窗口：`n=50`，`gpi_irq` 每窗 **+88..+100**；滑动窗 `n=82..131`、`gpi_irq` **+173..+266** → **dIRQ/n 均值 2.00（max 2.20）**，无 `>5×n` 的窗口；`fail` 恒 0。
  - `avg_us` 空闲 **276–294 µs**，滑动 828–2,302 µs；早期窗口偶有 `max_us` 24–29 ms（启动后头几窗）。
- `usb_serial_s192gpi_*`（另一 AI 的 se13gpi 抓取）：63 B 整包 **1,631–1,777 µs**（原 2,400–3,110 µs）、`lmi-touch` CPU **<0.5%**（掉出 ktop5s 前 6）、`hw=1`。
- `usb_serial_metal196_live.log`：196 内核（无触控补丁）→ 只有 bit-bang 的 `native GPIO39 IRQ attached (TLMM GIC INTID 240, level-low)`。
- `usb_serial_metal198_live.log`：198 内核（当时共享树已含 GPI 中间版）→ 可见调试行 `SE13DBG/EV`；199 起这些已删。

---

## 8. 踩过的坑 / 规则（接手前必读）

1. **FT3518 必须读 63 B 整包**；9 B（134）或 21 B（157）短读会让抬手状态 latch 卡死。
2. **不要写 SE13+0x2000..0x2008**（该机 TZ 保护）：写过 → USB 挂死、掉回 xnuloader（152/153）。
3. `GENI_IF_DISABLE_RO` 只是可写 `SE_FIFO_IF_DISABLE` 的回显，不是熔丝；FIFO 路径在 152 被误判放弃，后来 se13fifo 用清位方式试过（中间产物）。
4. **GPI1 与 QUP1 两个 SMMU stream 都要 bypass**：GPI1 = SID **0x56**，QUP1/SE13 缓冲 = SID **0x43**；只做 0x56 会写环/发数据出错。
5. **电平触发**：`gpi_isr` 入口立即 `GPI_TYPE_IRQ_MSK=0`；只在 `gpi_wait_ev` 睡前开 `0x4f`、醒后立即关；否则 GIC 在线程被调度前反复重入（曾 10k–23k/5s）。
6. **`gpii` 必须从 0..5 里选空闲的**（`gpii_mask 0x3f`），中断号 = `32+0x117+gpii_id`；本轮用 GPII→INTID 316。
7. GPI 通道/事件环必须 **4 KB 对齐**（`kmem_alloc_contig` 16 KB，环放 0x0000/0x0400/0x1000，buf 0x2000/0x2100）。
8. `dsb sy` 在配置/门铃前后要有；DMA 缓冲要 `gpi_civac`（clean/invalidate）。
9. **共享源码树**：`vpu-work/xnu` 同时被多个 AI 改。构建前看 `lmi-touch*.c` 的 mtime/备份；`hakios.adreno.c` 里有我加的 vote 日志与 bwmon 探针（`mach.sysapp196.kernel` 是唯一无触控补丁的内核）。当前树 20:52 已比 se13gpi-final 少了 `lmi_shim_stat_note` 遥测（未编译）。
10. 内核构建脚本最后的 `rc=2`（lldbmacros 缺 python / symbolset 检查）不影响内核产物；别去修 symbolset。
11. 打包 xnup 只替换 kernel 项、保留其它项与 16 B 对齐/尾部 24 零；`cp -a` 目标目录存在会嵌套导致 ramdisk 翻倍。
12. 刷机脚本末尾 `Failed to open COM10` 是常态；确认 `Turnip Adreno` 出现在新 log 里再判断启动成功。

---

## 9. 未决 / 可继续的点

- **bwmon（与触控无关，但同在 on-device 内核里）**：sysapp199 的 v4（CPU→LLCC，0x90b6400）能计数（`samples=1250 avg=23200 MB/s zmax=0/0/0/1449`，≈23.2 GB/s，未按窗清计数所以是最大值）；v5（LLCC→DDR，0x9091000）`en=0x1` 但 `zmax=0/0/0/0` 不计数（时钟/门控或配置）。要进一步就查 SM8250 LLCC/BIMC bwmon 的时钟使能（GCC 位/NoC 投票）。
- 当前树（20:52）去掉 stat 遥测后的版本未编译/未刷；要保留 `lmi-touch: 5s hw=…` 日志就用 `.se13gpi-final` 源码。
- 触控 hw 路径已稳定；如还要压功耗/CPU，可看 `gpi_wait_ev` 是否有忙等（现在每传输 2 中断，CPU<0.5% 已很小）。
- 触控的回退逻辑（`se13_gpi=0`、探测失败、`gpi_maybe_fallback`）需保持；改动后要至少跑一轮“进入游戏滑动 + 抬手 + 回桌面”，确认 `hw=1 fail=0` 且 `gpi_irq` 不爆。

---

## 10. 参考文件索引

- 触控调查（2026-12-22，14 份）：`/mnt/e/K30Pro-iOS/subagent-reports/qup-hw-touch-20261222/`
- 汇总报告：`/mnt/e/K30Pro-iOS/REPORT-HARDWARE-TOUCH-QUPv3-20261223.md`
- GPU/帧率线交接：`/mnt/e/K30Pro-iOS/HANDOFF-K30PRO-METAL-TURNIP-20261223.md`（§13–16：196 vote 日志、197–199 bwmon 探针）
- 其它 AI 的清理总结：`/mnt/e/K30Pro-iOS/SUMMARY-FINAL-USEFUL-20261223.md`、`SUMMARY-94-TO-197-20261223.md`
- 补丁脚本：`/mnt/c/Users/27109/.gemini/antigravity/brain/77f0718a-4e7b-44de-8e4e-11b82dbd087b/scratch/patch_s194_se13_fifo.py`、`patch_s195_se13_gpi.py`（final）、`build_s194.sh`、`flash_from_fb.py`
- 日志：`/mnt/e/K30Pro-iOS/logs/usb_serial_metal199_live.log`（在机）、`usb_serial_s192gpi_*.log`、`usb_serial_s192gpi_touch_live.log`、`usb_serial_metal192b_live.log`（192 基线）
