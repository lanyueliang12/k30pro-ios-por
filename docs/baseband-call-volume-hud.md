# K30 Pro（lmi / SM8250 / iOS 16.5 移植）通话音量控制 · 情况说明

日期：2026-12-24 03:20 · 状态：**已实现“通话中音量键 → CVP VOL_STEP”链路并刷入 sysapp211；DSP 对每次 VOL_STEP 都回 `w1=0x1`，听感没有变化；通话外音量键正常（媒体音量）。**

相关文档：`HANDOFF-K30PRO-METAL-TURNIP-20261223.md`（§26–27 待补）、`VOLTE-INVESTIGATION-20261211.md`、`TOUCH-HARDWARE-SE13GPI-HANDOFF-20261223.md`。

---

## 1. 目标

让移植机在蜂窝通话（VoLTE）中按音量键能控制**通话音量**（和原机一样），而不是只改媒体音量。

## 2. 结论摘要（当前状态）

| 项 | 状态 |
|---|---|
| 通话中音量键是否被内核看到 | **是**（`buttons: volume up/down PRESSED …`） |
| 是否还在改媒体音量 | **否**（通话中按键被内核吞掉，不发给 iOS） |
| 通话音量是否变化 | **否**（`CVP VOL_STEP(cvp=0x100, step=N)` 每次都回 `ok=0 rsp=0x110e8 w0=0x112c2 w1=0x1`） |
| 通话外音量键 | **正常**（未被吞，媒体音量可用；用户确认） |
| 在机版本 | **sysapp211**（xnup `152ac8d1…`，kernel `2ab879a9…`，Darwin Kernel Version `Dec 24 02:49:24`） |

**一句话**：211 已经把“通话中按音量键”从 iOS 手里接管过来并转成 `VSS_IVOLUME_CMD_SET_STEP`，但 ADSP 对每个 step 都回答 `w1=0x1`（与 bring-up 那次的回值相同），音量没有变 → 通话中音量键“没反应”。通话外不受影响。

---

## 3. 背景：两条完全独立的音频/音量链路

### 3.1 媒体音量（能用）

- `userland/src/audio_plugin.c`（CoreAudio HAL 插件）：Speaker 设备的音量控件；注释说明 iOS 走软件音量（按钮/控制中心缩放样本），插件只在接管时被设成 top（0 dB）一次；`volume_to_kernel()` → `ioctl(HAKIOS_AUDIO_SET_VOLUME)`。
- 内核 `hakios.audio.c`：`audio_ioctl()` 存 `volume_below / volume_muted / volume_generation`；`hakios_audio_volume()` 供 `hakios.sound.c` 的 `watch()` 读。
- `hakios.sound.c` `watch()`：generation 变化 → `guard_level(below_with(extra))` → `hakios_guard_attenuation()`；真正的衰减在 `hakios.guard.c` 的 `hakios_guard_process()`，**只在 `period_fill_ios()`（`hakios.sound.c:1424`）对 `/dev/hakios-audio` 的媒体样本运行**。
- 所以 guard 只管 AP 写入的媒体样本。

### 3.2 通话音量（不经过上面任何一环）

- `hakios.lmi_mdm.c:6776/6930/7033` 通话建立/结束时调 `hakios_voice_on(true/false, rate)`。
- `hakios.voice.c` `voice_bring_up_cvd()`：ADSP CVD（MVM 9 / CVS 10 / CVP 11）建会话 → AFE `PRIMARY_MI2S_RX 0x1000` → TFA9874。声音是 **modem → ADSP → AFE → TFA** 的硬件通路，AP 内核不碰样本。
- 通话通路里唯一的音量：`voice_bring_up_cvd()` 里向 CVP 发的一次 `VSS_IVOLUME_CMD_SET_STEP`（opcode `0x000112c2`）：
  ```c
  struct __attribute__((packed)) { uint16_t direction; uint32_t value; uint16_t ramp_ms; }
      vol = { .direction = 1u, .value = 5u, .ramp_ms = 0u };
  ```
  **硬编码 value=5，只在每次通话建立时发一次，没有运行时更新路径。**
- TFA9874：`hakios.tfa.c` 由 `tfa_probe` 用固定 V1.16 表上电配置（含 `0x52=0x57dc`），**没有音量 API**；`hakios.speaker.c` 的 `hakios_speaker_volume()`（Awinic 功放）在 TFA9874 路径被 `if (0 && …)` 禁用，注释写明 “the Awinic profile and its volume control are not used here”。
- `/dev/hakios-voice` 只有 `HAKIOS_VOICE_GET_STATE` / `HAKIOS_VOICE_SET_ACTIVE` 两个 ioctl；`hakios_voice_is_active()` 只被 sound.c 用来决定是否开功放（`hakios_tfa_engage`）以及 mic 是否继续跑。

**旧文档的误判**：`VOLTE-INVESTIGATION-20261211.md` 把 `VOL_STEP ok=0 … w1=0x1` 当作 “ADSP_EALREADY，属正常”（依据是 Android 内核日志里也出现 `DSP returned error[ADSP_EALREADY]`）。但对 0..5 不同 step 全部回 `w1=0x1` 说明它不能简单当“正常”——见 §7。

---

## 4. sysapp210 的做法与实测（无效）

### 改动（`/root/work/vpu-work/xnu/bsd/`，备份 `.sysapp210`）
- `dev/hakios.voice.c`：新增 `hakios_voice_set_volume(uint32_t step)` → 用 `voice_audio_state.cvp_handle` 与 `voice_session_src_port` 向 `APR_SVC_CVP` 重发 `VSS_IVOLUME_CMD_SET_STEP`（direction=1、ramp=0），日志 `voice: CVP VOL_STEP(cvp=%#x, step=%u) ok=%d rsp=%#x w0=%#x w1=%#x`。
- `sys/hakios.audio.h`：声明。
- `dev/hakios.sound.c` `watch()`：iOS 音量 generation 变化或通话刚开始（`hakios_voice_is_active()`）时，按 `extra`（iOS 音量，1/8 dB 低于最大，720=90 dB）算 `step = round((720-under)*voice_vol_max/720)`（muted → 0），调 `hakios_voice_set_volume`；启动参数 `voice_vol_max` 默认 5。

### 210 实测（`usb_serial_metal210_live.log`）
- 打了 2 通电话（`voice: call CONNECTED (rate=8000 Hz, dsp_ready=1)`，`ADSP CVD path armed … cvp=0x100`）。
- **整段日志只有 2 条 `voice: CVP VOL_STEP(cvp=0x100) ok=0 rsp=0x110e8 w0=0x112c2 w1=0x1`（都是 bring-up 的旧格式，没有 `step=` 行）**；`hakios-audio: iOS SET THE VOLUME: 0.000 dB under the loudest (raw 0)` 只有开机那 1 次。
- 结论：**iOS 通话时不把音量发给我们的 HAL 插件**（`HAKIOS_AUDIO_SET_VOLUME` 不触发）→ `watch()` 的钩子永远不跑；通话中按音量键仍是 iOS 改媒体音量（用户实测“音量还是控制的媒体”）。
- 顺带：`watch()` 里通话刚开始的首次发送可能因 `cvp_handle` 尚未就绪而静默失败（`voice_step_valid` 无条件置 true，不会重试）——即使 iOS 发音量也要修这个小 bug。
- 另外：当时 `usb_serial_metal210_live.log` 被两个抓取进程（我的 + 另一 AI 的）同时写，日志被覆盖过一次（通话段丢失）；这是日志冲突，不是代码问题。重测时已改成单独文件 `usb_serial_metal211c_live.log`。

---

## 5. sysapp211 的做法（当前在机）

### 改动（备份 `.sysapp211`）
1. `dev/hakios.buttons.c`：
   - `#include <sys/hakios.audio.h>`；`struct button` 加 `bool swallowed;`
   - `button_look()` 在 `hakios_touch_post()` 之前：
     ```c
     if (b->record == HAKIOS_BUTTON_VOLUME_UP || b->record == HAKIOS_BUTTON_VOLUME_DOWN) {
         if (pressed && hakios_voice_is_active()) {
             uint32_t step = hakios_voice_get_volume(), want = step;
             if (up)   { if (want < HAKIOS_VOICE_VOL_MAX) want++; }
             else      { if (want > 0u) want--; }
             if (want != step) { (void)hakios_voice_set_volume(want);
                 hakios_tl("buttons: %s -> call volume step %u\n", b->name, want); }
             b->swallowed = true;
         }
         if (b->swallowed) { if (!pressed) b->swallowed = false; return; }   /* 不发给 iOS */
     }
     hakios_touch_post(...);
     ```
   - 即：**通话中**（`hakios_voice_is_active()` 为真）音量上/下 → 调整 step（0..5，初始 5）并吞掉该次按下与松开；**通话外**原样 `hakios_touch_post`。
2. `dev/hakios.voice.c`：`static uint32_t voice_vol_step = 5u;`、`hakios_voice_get_volume()`；`hakios_voice_set_volume()` 里 clamp 到 `HAKIOS_VOICE_VOL_MAX`，发送后 `voice_vol_step = step;`
3. `sys/hakios.audio.h`：`uint32_t hakios_voice_get_volume(void);`、`#define HAKIOS_VOICE_VOL_MAX 5u`

### 构建与产物
- `XNU_SRC=/root/work/vpu-work/xnu /root/work/hackios/xnu-build.sh -j25`（末尾 lldbmacros/symbolset 步骤 rc=2 属环境问题，内核已链接）。
- `mach.sysapp211.kernel` 17,267,696 B，sha256 `2ab879a926c82609…`；含字符串 `call volume step` 与 `step=%u) ok=`。
- `test-alioth-vpu-p5-sysapp211.xnup` 62,122,264 B，sha256 `152ac8d1b73eb5a69b9d52aa1332c8750c35f755f9a15562693b96e688de598a`；**基线 = sysapp206**（L2 纯净版）的 ramdisk `ffd90472…`，只换 kernel。
- 已刷入，启动正常：`Darwin Kernel Version 22.5.0: Thu Dec 24 02:49:24 CST 2026`、Turnip 已加载、`GPI1 HW I2C ACTIVE! gpii=5 id=5452 63B_us=1717 irq=1(INTID=316)`、`voice: ADSP voice audio armed (voice_audio=1, mailbox=0x93400000)`。

---

## 6. sysapp211 实测日志（`usb_serial_metal211c_live.log`，约 17k 行）

时间线（内核秒 / UTC）：
- 81.8 s：`sound: voice call: TFA9874 path active at 19:03:37.1 UTC`
- 通话建立：`voice: call CONNECTED (rate=16000 Hz, dsp_ready=1)` → 紧接着 `rate=8000 Hz`；`ADSP CVD path armed (rate=8000 tx=0xb037 rx=0x1000 mvm=0x20 cvs=0x100 cvp=0x100)`
- bring-up：`voice: CVP VOL_STEP(cvp=0x100) ok=0 rsp=0x110e8 w0=0x112c2 w1=0x1`（旧格式，无 step=）
- 131.4 s：`voice: call ENDED (rate=8000 Hz, dsp_ready=1)`；3 s 后 `sound: three seconds of silence: the amplifiers are stopped`

### 通话中的音量键（全部被吞，全部发 VOL_STEP，全部 `w1=0x1`）

| 内核秒 | 按键 | step | 回应 |
|---|---|---|---|
| 89.182 | volume down | 4 | `ok=0 rsp=0x110e8 w0=0x112c2 w1=0x1` |
| 90.251 | volume down | 3 | 同上 |
| 91.328 | volume down | 2 | 同上 |
| 95.430 | volume up | 3 | 同上 |
| 98.363 | volume up | 4 | 同上 |
| 99.785 | volume up | 5 | 同上 |
| 110.350 | volume down | 4 | 同上 |
| 110.702 | volume down | 3 | 同上 |
| 111.978 | volume down | 2 | 同上 |
| 114.193 | volume up | 3 | 同上 |
| 118.926 | volume down | 2 | 同上 |
| 120.810 | volume down | 1 | 同上 |
| 122.640 | volume down | 0 | 同上 |
| 128.069 | volume up | 1 | 同上 |
| 129.093 | volume down | 0 | 同上 |

- 另：100.524、102.616、108.404 的 volume up 在 step 已到上限 5 时按下 → 无 `-> call volume step` 行，但仍被吞；125.619、126.663 的 volume down 在 step 0 时按下 → 同样被吞。
- 统计（16585 行）：通话期间 `8 presses of volume up, 12 of volume down`，全部走内核接管路径，**没有一次被 DSP 接受**。

### 通话外

- 通话结束后 178.3 / 179.9 / 181.3 / 182.2 s 的音量键：只有 `buttons: volume down/up PRESSED/RELEASED`，**没有** `-> call volume step` 行 → 未被吞，正常 `hakios_touch_post` 给 iOS。用户确认**通话外音量键可用**（媒体音量）。

### 用户反馈

- “音量键直接没反应了，连媒体音量都没有了”（指通话中）；“通话外音量键是可以用的”。

---

## 7. 为什么 VOL_STEP 没生效（已知 / 未知）

### 已知

- 每次回应：`rsp=0x110e8`（APR 通用回应）、`w0=0x112c2`（被回应的 opcode = `VSS_IVOLUME_CMD_SET_STEP`）、`w1=0x1`（状态=1）。
- bring-up 那次（value=5）也是 `w1=0x1`；旧文档按 Android 日志 `voice_send_vol_step_cmd: DSP returned error[ADSP_EALREADY]` 认为 `0x1` = ADSP_EALREADY。**但换成 0..5 任意值仍全部 `w1=0x1`，且听感不变 → DSP 没有把新 step 应用上去。**
- 从 Android vendor 模块 `/root/work/audio_q6.ko`（ARM64，未 strip）反汇编：
  - `voice_send_vol_step_cmd()`（`0x3a550`）：构造的 APR 负载布局与我们的**一致**——packed 8 字节 `{uint16 direction=1, uint32 value, uint16 ramp_ms}`，opcode `0x112c2`；`direction` 字段写死 `1`；`value`/`ramp` 取自会话上下文。
  - `voc_set_rx_vol_step(session_id, w1=0, value, ramp)`（`0x3a2d0`）：把 `value`/`ramp` 存进对应会话上下文后调 `voice_send_vol_step_cmd`。
  - 调用者 `audio_platform.ko` 的 `msm_voice_gain_put`（mixer 控件 put）：`voc_set_rx_vol_step(session_id, 0, w20, w19)`，其中 `w19`（ramp）做了 `<= 5000` 检查、`w19/w20` 必须非负；`w20` 是 value，`w21` 是 session id。→ **vendor 的 value 来自 mixer 控件，不是我们猜的 0..5 小整数**（范围/单位未定）。

### 未知 / 待查

1. `w1=0x1` 的确切含义（`adsp_err_get_err_str` 的字符串表在 `audio_q6.ko` 里，可查 `0x1` 是否 `ADSP_EALREADY`；EALREADY 是否只是“已设置过”的提示，还是真正的拒绝）。
2. `VSS_IVOLUME_CMD_SET_STEP` 的 `value` 合法范围/单位（vendor 从 mixer 控件传的值，可能 0..100 或更大；我们的 0..5 可能全被判无效）。
3. 是否需要先/后配合别的命令（例如 `voc_set_device_mute`、在 `MVM START_VOICE` 之前发、或某个 cal 开关）。
4. TFA9874 硬件音量寄存器（`0x52=0x57dc` 等）是否是另一条可用的音量控制（备选）。

---

## 8. 文件 / 备份 / 镜像

| 项 | 值 |
|---|---|
| 源码目录 | `/root/work/vpu-work/xnu/bsd/`（共享树；02:00 之后只有我的 4 个文件被改） |
| 改动文件 | `dev/hakios.buttons.c`、`dev/hakios.voice.c`、`dev/hakios.sound.c`、`sys/hakios.audio.h` |
| 备份 | `*.sysapp210`（改前/210 前状态）、`*.sysapp211`（211 前状态） |
| 内核 | `/root/work/turnip-probe/mach.sysapp211.kernel`（17,267,696 B，sha256 `2ab879a9…`） |
| 镜像 | `/mnt/e/dsh/k30pro/test-alioth-vpu-p5-sysapp211.xnup`（62,122,264 B，sha256 `152ac8d1…`） |
| 基线 | sysapp206（L2 纯净版，ramdisk `ffd90472…`） |
| 日志 | `/mnt/e/K30Pro-iOS/logs/usb_serial_metal211c_live.log`（在机 211 的实测）；`usb_serial_metal210_live.log`（210，被覆盖过一段）；`usb_serial_metal211b_live.log`（211 首刷） |
| 另一 AI | 207–209 是**插件-only**构建（obj/s207–209 只有 HakiosMetal），未动内核；无代码混入。日志曾被两个抓取进程同时写同一文件（已清理，改单进程写新文件） |

---

## 9. 建议的下一步（按性价比）

1. **先定 `w1=0x1` 的含义**：在 `audio_q6.ko` 里找 `adsp_err_get_err_str` 表，确认 `0x1` 是否 `ADSP_EALREADY`，并对照 vendor 在什么情况下收到它（只读静态分析，不刷机）。
2. **照 vendor 的 value 范围试**：从 `audio_platform.ko` 的 `msm_voice_gain_put` 找到 mixer 控件名和典型取值（可能是 0..100 或更大），把 `hakios_voice_set_volume` 的 step 改成同范围（`voice_vol_max` 已是启动参数，可先用 100 试）再测。
3. **在 `MVM START_VOICE` 之前发 VOL_STEP**：现在 bring-up 的 VOL_STEP 在 `START_VOICE` 之前（`voice_bring_up_cvd` 里 CVP ENABLE/ATTACH 之后、START_VOICE 之前），运行时再发是否被拒（EALREADY）待验证。
4. **备选**：TFA9874 的硬件音量寄存器；或 CVP 的其他 volume 命令（`VSS_IVOLUME_CMD_*` 其它 opcode）。
5. **回退**：若短期解决不了，刷回 sysapp206（或 210）——211 的拦截会让通话中音量键完全没反应（比原来“改媒体音量”更差）；206/210 至少保持原行为。

---

## 10. 复现步骤

1. 刷 `test-alioth-vpu-p5-sysapp211.xnup`（`boot_vpu.py --xnup … --rd test-alioth-vpu-p5-sysapp14-ramdisk.apfs --tag s211 --wait 0 --filter x`）。
2. 只开**一个**抓取进程到新日志（`tools_serial_capture_resilient.py COM10 3600 <log>`），避免与另一个抓取进程写同一文件。
3. 打一通电话，通话中按音量加/减；挂断后再按几次。
4. 在日志里查：
   - `buttons: volume (up|down) -> call volume step N`
   - `voice: CVP VOL_STEP(cvp=0x100, step=N) ok=… w1=…`
   - 通话结束后的 `buttons: volume … PRESSED` 应**没有** `-> call volume step` 行（即正常转发）。
