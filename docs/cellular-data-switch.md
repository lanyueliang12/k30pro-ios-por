# 蜂窝数据开关与飞行模式：实现与现状

> 更新：2026-12-16 23:50 (CST)
> 设备：Redmi K30 Pro Zoom（lmi / PLK110，SM8250）
> 相关镜像目录：`E:\dsh\k30pro\sat186`（测试包均为独立 RAM 启动包）；工程源码：WSL `/root/work/hackios`、内核树 `/root/work/sat187/xnu`

**当前结论（一句话）**：**蜂窝数据开关已修好**——关闭走 modem 原生 QMI `WDS Stop Network Interface`（数据承载真的拆掉），打开走 WDS 重新建链；实机由用户确认可用（见 §5）。
**飞行模式未完成**：按用户要求“先这样”，保留已尝试的改动并记录现状，**不具备可用结论**（见 §7）。

---

## 1. 蜂窝数据开关的行为

- 设置 → 蜂窝网络 → 「蜂窝数据」：可关、可再打开。用户 2026-12-16 晚确认「蜂窝网络可用开关了」。
- 关闭时：内核向 modem 发出 WDS Stop，数据会话（PDN）被拆掉；`kern.hakios.cell_state.data_state=0`，状态栏数据状态变 0，DHCP/探测随之停止。
- 打开时：若会话已在运行，直接视为已打开（空操作）；若确实已停，重新走 WDS 绑定→IPv4 family→Start→读取 IPv4 设置→UP。
- 只动 4G 数据会话 `cc_wds[0]`（mux 1 → en1）。IMS/VoLTE 的 `cc_wds[1]`（mux 2）、语音与短信路径未改。

---

## 2. 用户态：`hk_telephony`（`/root/work/hackios/userland/src/hk_telephony.m`）

### 2.1 真实写入请求

设置页的“蜂窝数据”开关**不是** `kRegistrationSetProperty`，也不是任何 NSXPC 方法。日志确认的真实写入是：

```
xpc[com.apple.commcenter.xpc] req=kPacketSetPropertyWithReply
    "kEnableCellularData" => <int64>: 0   （或 1）
    来源 pid=11 SpringBoard
```

- 处理点：`hk_handle_c_xpc()` 中 `strcmp(req, "kPacketSetPropertyWithReply") == 0 || strcmp(req, "kPacketSetProperty") == 0` 分支（约 2489 行）。
- **值类型是 `int64`，不是 bool**。这是“默认打开且关不掉”的根因：早先只接受 `_xpc_type_bool`，`int64 0` 被直接丢掉。现在同时接受 `bool` / `int64` / `uint64`，读到后调用 `hk_data_set_allowed_from(on, "kPacketSetProperty")`，并在回复里带 `kSuccess`、`kEnableCellularData`、`kCellularDataEnabled`。
- 读取：`kPacketGetProperty` 带 `kCellularDataEnabled` / `kEnableCellularData` / `kCellularDataCapable` 时，回复当前真实值（`reply cellular data N` 日志）；同时补 `kCellularDataActive`。不论客户端用哪个键查询，都回复全部数据键，避免只回同键导致拿到空值。
- `kCUPolicyGet`：允许时回 `kCTCellularDataUsagePolicyAlwaysAllow`，关闭时回 `...Deny`；`kCellularUsagePolicyDataAllowed` 同步真实值。
- 注意：`kPacketGetProperty` 里携带的布尔值只是**查询值**，绝不能当作写入（早先误存过开机的 false，导致每次开机变关闭）。

### 2.2 状态保存

`hk_data_set_allowed_from(bool allowed, const char *who)`（约 269 行）：

| 项 | 内容 |
|---|---|
| 自用域 | `com.hakios.telephony` → `CellularDataAllowed`（bool）+ `CellularDataEpoch`（int，当前 `HK_DATA_PREF_EPOCH_V = 2`，用来屏蔽旧版误存的脏值） |
| UI 域 | `com.apple.TelephonySettings` → `CellularDataEnabled`（`HK_DATA_UI_KEY`），供设置页读 |
| 别名 | `kCUPolicy*`、`kCellularDataEnabled` 等都读 `hk_data_allowed()` |

`hk_data_allowed()`：先读 UI 域（存在即用），再读自用域；epoch 小于 2 视为无效，返回默认 **true**。两处都用 `CFPreferencesSetAppValue` + `CFPreferencesAppSynchronize`。

### 2.3 与内核的桥

```c
static void hku_data_session(bool on)      // 约 315 行
{
    int value = on ? 1 : 0;
    sysctlbyname("kern.hakios.data_session", NULL, NULL, &value, sizeof(value));
}
```

`hk_data_set_allowed_from()` 末尾（约 289 行）：

```
hku_data_session(allowed);
if (was != allowed && allowed) { en1_set_up(); en1_request_dhcp(); }
```

- 关闭时不再自己清地址/拉下接口，只把开关交给 modem（内核停掉会话后 `hakios_cell_session(false, …)` 会清掉 cell_state）。
- 打开时：内核重启会话，同时 `en1_set_up()` 保证接口 IFF_UP、`en1_request_dhcp()` 请求地址。**不要再清 `IFF_UP`**：之前那样做会让 IPConfiguration 丢掉该接口的 service，之后 DHCP 一直返回空 `service=`，导致“关掉后打不开”。
- 开机时（`main` 末尾，约 3430 行）：`if (hk_airplane()) hk_modem_park(true); hk_cellular_gate(hk_data_allowed() && !hk_airplane()); if (!hk_data_allowed() || hk_airplane()) hku_data_session(false);`

---

## 3. 内核：原生 QMI WDS 停/启

文件：`/root/work/sat187/xnu/bsd/dev/hakios.lmi_mdm.c`

### 3.1 原有 WDS 状态机（4G = idx 0）

`cc_wds[]`：`WDS_IDLE → WDS_BINDING → WDS_FAMILY → WDS_BOUND → WDS_STARTING → WDS_SETTINGS → WDS_UP`

- `cc_wds_tick()` 周期性驱动：IDLE 时发 bind(0x00a2)，BOUND 时 `cc_wds_send_start()`(0x0020)，收到响应后读地址(0x002d)，成功→ `hakios_cell_session(true, …)` → 数据会话 UP。
- 这解释了“为什么必须有 `cc_wds_user_off`”：把状态置回 IDLE 后，tick 看到 IDLE 会**立刻自动重新 bind + start**，停了等于没停（日志 `auto_sat189_live_20261216_223207.log` 11243–11254：STOP 后紧跟 bind/family/start）。

### 3.2 `umi_data_session_set(int on)`（约 6265 行）

```c
int umi_data_session_set(int on)
{
    uint64_t now = since_reset_ms();
    if (cc_wds[0].port == 0) return 0;
    if (on) {
        cc_wds_user_off = 0;
        /* 会话已在运行：空操作（见 3.4） */
        if (cc_wds[0].state == WDS_UP || cc_wds[0].handle != 0) {
            say("data session: already up (switch on ignored)\n");
            return 1;
        }
        cc_wds[0].state = WDS_IDLE;
        cc_wds[0].attempts = 0;
        cc_wds[0].next_ms = now;
        say("data session: START requested (switch on)\n");
        return 1;
    }
    cc_wds_user_off = 1;
    if (cc_wds[0].handle == 0) { say("data session: already down (switch off)\n"); return 0; }
    /* QMI WDS Stop Network Interface (0x0021)，TLV 0x01 = 之前 Start 响应给我们的 handle */
    ...at = cc_qmi_open(req, cc_wds[0].txn, 0x0021);
    at = cc_qmi_put(req, at, 0x01, &h, 4);
    cc_qmi_seal(req, at); cc_wds_send_req(0, req, at, now);
    cc_wds[0].state = WDS_IDLE;  cc_wds[0].handle = 0;
    cell_state.data_state = 0; cell_state.data_address = 0; cell_state.data_gateway = 0;
    hakios_cell_session(false, 0, 0, 0, 0, 0, 0);
    say("data session: STOP sent to the modem (switch off)\n");
    return 1;
}
```

要点：

- **关闭 = 让 modem 拆 PDP**（QMI `Stop Network Interface`，message 0x0021，TLV 0x01 是 handle）——和原厂 iPhone 的语义一致；不是内核拦包，也不是删地址。
- `static volatile int cc_wds_user_off;`（约 164 行）在 `umi_data_session_set(0)` 置 1。`cc_wds_tick()`（约 6571 行）开头 `if (cc_wds_user_off) return;`，关闭期间状态机不再自动重连。
- 再次打开：`cc_wds_user_off = 0`，状态回 IDLE、`next_ms = now`，由 tick 正常走 bind→family→start→settings→UP；随后 `hakios_cell_session(true, …)` 让 en1 恢复。

### 3.3 Sysctl

| 名称 | 权限/类型 | 说明 |
|---|---|---|
| `kern.hakios.data_session` | RW / CTLTYPE_INT / `CTLFLAG_ANYBODY` | 写 1 启动 4G 会话，写 0 让 modem 停 4G 会话；读返回 `cell_state.data_state != 0`。handler：`data_session_sysctl()` → `umi_data_session_set()`（约 3114 行） |

### 3.4 两个“反转”的教训

1. **有 `cc_wds_user_off` 才会真停**：首版只发 STOP 并把状态置 IDLE，tick 立刻重连；日志见 `auto_sat189_live_20261216_223207.log` 11243–11254。
2. **会话已 UP 时点“打开”必须空操作**：内核开机默认会把 4G 建起来（`cc_wds_user_off` 初始 0）。当时设置里显示关闭，用户点“打开”，旧代码无条件 `handle=0; state=IDLE;` 再发起 start，modem 因旧会话仍在而拒绝 `start refused res=1 err=26`，之后一直重试失败——这就是“打开后没网”。`auto_sat189_live_20261216_224434.log` 10949–10965 有完整证据（`WDS[4G] start refused res=1 err=26`）。修复后 `already up` 分支直接返回；`auto_sat189_native3`（§8）实测开关正常。

---

## 4. 走过但不可用的路线（不要重试）

| 做法 | 结果/证据 |
|---|---|
| 只改 `kPacketGetProperty` 回复 true/false（写死） | 只影响显示，流量照走 |
| 把开关存进自用偏好，再假定写入是 `kRegistrationSetProperty` | 设置页不调用它；重启后弹回 |
| 把 `kPacketGetProperty` 里的 bool 当值保存 | 开机查询 `kEnableCellularData=false` 被当用户选择存下来，导致默认关闭/打不开 |
| 内核 `cell_transmit`/`cell_receive` 丢包闸门 `kern.hakios.cellular_data_enabled` | 用 `modem_data_off=1` 强制关闸验证：关 Wi‑Fi 后仍能上网 → 实际流量不经过（或不受）这个钩子；已不再用于数据开关。仍被飞行模式函数调用（见 §7），待重新评估 |
| 关闭时清 en1 IPv4 + 清 `IFF_UP` | IPConfiguration 丢 service，再次 `en1 DHCP requested: status=0 service=`（空），打不开；不要清 IFF_UP |
| WDS Stop 后把状态归 IDLE | tick 自动重连，停不掉（§3.1） |
| 忽略“会话已 UP”直接重发 Start | modem `err=26`，锁死（§3.4-2） |

其他仍在内核/用户态但**与本开关无关或未验收**的遗留物：
- `bsd/dev/hakios.cell.c` 的 `cellular_data_enabled` 闸门与 `cellular_data_active` / `cellular_data_tx_packets` / `cellular_data_rx_packets` 统计（后者供 `inject_sb.c` 的 `sb_cell_data_active()` / `setDataConnectionActive:` 等状态栏箭头尝试使用）；`inject_sb.c` 的改动编译在 `sat186/libredwood-sb-gate.dylib`。状态栏图标/箭头验收此前被用户暂缓，**不要视为已完成**。

---

## 5. 实机验证证据（蜂窝数据开关）

日志目录：`E:\K30Pro-iOS\logs\`

**开机 / 初始**：`auto_sat189_native3_20261216_231125.log`

- L10468 `mdm: cc: WDS[4G] started handle=0x3a98f800; reading IPv4 settings`
- L10472 `cell: the data session is UP: 10.203.19.88 … MTU 1410`

**用户操作（同一会话）**：`auto_sat189_live_20261216_231310.log`

| 行 | 内容 | 含义 |
|---|---|---|
| 8835–8842 | `kEnableCellularData int64 0` → `cellular data allowed -> 0` → `data session: STOP sent to the modem` → `data session -> 0 (modem)` | 关闭，发 STOP |
| 10663–10680 | `allowed -> 1` → `START requested` → `WDS[4G] start_network_interface sent` → `started handle=0x3a98f800` → `the data session is UP` | 重新打开成功 |
| 10981–10984 | 再次 `allowed -> 0` → `STOP sent` | 再次关闭 |
| 11187–11223 | `allowed -> 1` → … → `started handle=0x3a98f800` → `UP` | 再次恢复成功 |
| 12384–12387 | `allowed -> 0` → `STOP sent` | 再次关闭 |

用户反馈（2026-12-16 晚）：“蜂窝网络可用开关了”。即：**关得掉、也能再打开**。

---

## 6. 已知限制 / 待办

- **重启后的开关一致性**：`cc_wds_user_off` 是运行期变量，每次开机归 0；内核开机时仍会自动建立 4G 会话。持久化偏好里若是“关闭”，UI 会显示关闭但底层已在开机时建链，直到下次切换才对齐。尚未把保存的开关在开机最早时刻同步给内核（`hk_telephony` 的 `hku_data_session(false)` 只在读 `hk_data_allowed()` 为 false 时调用，而开机早期读偏好的时序没验证）。记录为待修，不影响当次会话内关闭/打开。
- WDS Stop 的响应未做显式日志解析（`cc_wds_packet` 在状态 IDLE 时直接忽略）；当前以“停止后 tick 不再重连 + 用户实测断网”为验收依据。
- 仅验证了 4G 数据会话；IMS/VoLTE/VoWiFi 相关 PDN 未改动。

---

## 7. 飞行模式：现状与已做的改动（**未完成**）

**现状（2026-12-16）**：用户反馈「飞行模式还是不行」；用户指示“飞行模式先这样”，即暂停，不再继续验证。**本文档按事实记录：飞行模式目前不可用，以下代码未验收。**

已定位的两个方向性事实：

1. **开关动作不是 XPC/NSXPC 请求**：日志中从未出现 `airplane mode ->`、`modem park ->`；也没有携带 airplane 的 XPC 键或 NSXPC selector。原厂 CommCenter 二进制字符串显示：`registerForAirplaneModeNotifications`、`com.apple.radios.plist` —— 飞行模式由 RadiosPreferences 写入 `com.apple.radios.plist`，CommCenter 通过该偏好域得知。
2. **modem 停车没真正生效（改前）**：`umi_modem_park(1)` 只设 `mdm_parked=1 / mdm_keep=0 / mdm_restart_req=1` 并唤醒，但 modem 主线程当时正跑在 `step_cc()` 的 `while (!mdm_quiescing)` 循环里，从不到达外层的 `if (mdm_parked)` 分支。另外 `umi_modem_restart()` 早先要求 `umi_modem_state()==2`，停车后状态为 0 会拒绝恢复；且 `umi_modem_park(0)` 先把标志清了导致 restart 的 parked 分支进不去——这两点已在 `umi_modem_restart()`（约 4558 行）修过：允许从 parked 状态重启、由 restart 自己清 `mdm_parked`/设 `mdm_keep=1`。

已写但**未验证**的改动：

### 7.1 内核（`bsd/dev/hakios.lmi_mdm.c`，sat187 树）

- 新增 `mdm_parked` 状态、`umi_modem_park(int park)`（约 4522 行）、`umi_modem_parked()`、`kern.hakios.modem_park`（RW int sysctl，约 3117 行，handler `mdm_park_sysctl`：写 1 → `umi_modem_park(1)`；写 0 → `umi_modem_park(0)` + `umi_modem_restart()`）。
- `step_cc()` 的 `while (!mdm_quiescing)` 循环开头（约 8901 行）新增：
  ```c
  if (mdm_parked) { say("mdm: cc: parking: leaving the cc loop\n"); break; }
  ```
  跳出后走原有清理（`cc_wds_reset(true)` 等）并返回 false → 主循环 `mdm_stop(false)` 真正停 modem/释放 PCIe 链路 → 进入新增的 parked 等待块（约 9353 行）：每 500 ms 醒来检查 `mdm_parked`，直到被 `umi_modem_restart()` 清掉；恢复后 `mdm_restart_count = 0; ok = step_pon_find() && images_ready(); continue;` 重新走整条 bring-up。
- 早期 `modem_data_off=1` 开机参数（`bsd/dev/hakios.cell.c`，仅用于闸门验证）仍留在树里。

### 7.2 用户态 `hk_telephony.m`

- `hk_modem_park(bool)`：写 `kern.hakios.modem_park`；`hk_set_airplane(bool)`：写偏好 `com.hakios.telephony/AirplaneMode`，调 `hk_modem_park(on)`、`hk_cellular_gate(!on)`、`notify_post("kCTAirplaneModeChangedNotification")`。
- **新增 `hk_poll_airplane()`**（约 384 行）：后台 `for(;;)` 循环里每秒（`sleep(1)` 前）读取
  `/private/var/mobile/Library/Preferences/com.apple.radios.plist` 的 `AirplaneMode`（或 `airplaneMode`）键，
  与上次值比较，变化时 `hk_set_airplane(on)`；日志：`radios plist: airplane=1/0`、`radios plist: airplane -> N`、找不到时每 60 秒一次 `radios plist: no AirplaneMode (file=yes/no)`。
  **此路径/键名/写入时机均未验证**；若日志显示 `no AirplaneMode (file=yes)`，则需要换键名或换读取域（CFPreferences 的 mobile 域）。
- `hk_set_airplane` 里的 `hk_cellular_gate(!on)` 调用的是已被证明不能真正止流量的丢包闸门（§4），飞行模式若恢复工作应改用 `hku_data_session(false)` 或在停车路径上确认 modem 已 stop；当前保留为原样。

### 7.3 飞行模式相关产物（均未验收）

- `sat186/native-data4.xnup`（SHA-256 `1503cf8c…4c01b`）：内核含 `step_cc` 停车检查 + `sat190_hk`（含 `hk_poll_airplane`）；2026-12-16 23:31 启动后 usb 侧未再枚举到 xnuloader（runner 等 `xnuloader` 超时），**没有取到这一版的日志**，用户随后反馈飞行模式仍不行并指示暂缓。
- `sat190_hk`（hk_telephony，SHA-256 `8a27d323…79fb5b`）。
- 历史 `sat188/airplane*.xnup` 时用户曾口头说飞行模式“不能上网（成功）”，但当时蜂窝数据开关本身还处于异常（数据默认被挡），无法证明飞行模式生效；不作为证据。

### 7.4 若以后继续：建议的下一步

1. 刷 `native-data4` 后先看日志有没有 `radios plist: airplane=…` 行：确认文件是否存在、键名、值。
2. 若键名对但没变化：可能是 cfprefsd 尚未落盘或写入的是别的域（用 `CFPreferencesCopyValue(..., CFSTR("mobile"), …)` / 轮询 `CFPreferences` 对比）；需要再验。
3. 若 `airplane mode -> 1`、`modem park -> 1`、`mdm: cc: parking…`、`mdm: parked: waiting…` 都出现：确认 modem 真停（`WDS[4G] started` 不再出现、重启时重新走 bring-up），再验“关飞行模式能恢复”。
4. 恢复端复查 `umi_modem_restart()` 的清标志顺序与 `step_pon_find()` 重新初始化路径。

---

## 8. 产物清单（2026-12-16）

| 文件 | SHA-256 | 状态 |
|---|---|---|
| `E:\dsh\k30pro\sat185\installable-sat183.xnup`（底座） | `36499e57f5df0e236d6a63376754a7f514983dddab64811a903a38eebd3dc8fb` | 已验证基线（传感器/Wi‑Fi 等），未改 |
| `E:\dsh\k30pro\sat186\native-data3.xnup` | `268bc6166157c4b2145a19a45d7bdc5a711944a03456bb5b1a9554765e7b5615` | **蜂窝数据开关已验证可用**（用户确认）。组成：底座 + sat187 内核（data_session、user_off、已UP空操作）+ `sat188_hk4` 守护进程 + `libredwood-sb-gate.dylib` |
| `E:\dsh\k30pro\sat188_hk4`（hk_telephony） | `dfb1d8ad0e561a9372ae9863012e1fe1b5a6e90a9a6b665f7ba14e198d6e7af7` | 验证过的用户态二进制 |
| `E:\dsh\k30pro\sat186\native-data4.xnup` | `1503cf8c58fdb9289726fa2fb1e9188bcba9c941912205fd70d4c3674746c01b` | **未验证**：数据开关同 native-data3，另加飞行模式内核+用户态改动（§7） |
| `E:\dsh\k30pro\sat190_hk`（hk_telephony） | `8a27d3237a5592af51679a16a026d2d03c8417e637fd292af9e8d7095379fb5b` | 未验证：含 `hk_poll_airplane` 轮询 |
| `E:\dsh\k30pro\sat186\libredwood-sb-gate.dylib` | `2f7704f4d91b115c3fe2e20c2023a1861a86f7d19e0ca79218cd4a2cb35316f8` | 状态栏尝试（读内核 gate/activity），未验收 |

源码：

- 内核树（含全部本次改动，非 Git）：`/root/work/sat187/xnu`（从 sat179/xnu 拷贝而来）
- 内核产物：`/root/work/sat187/xnu/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837`
- 守护进程源码：`/root/work/hackios/userland/src/hk_telephony.m`
- 状态栏源码：`/root/work/hackios/userland/src/inject_sb.c`
- 镜像打包工具：`E:\dsh\k30pro\sat179\overlay.py`（`unpack/files/build/check`）

> 注意：`xnu-build.sh` 因 kext 符号集检查返回 exit 2 并不代表内核失败；确认看 `build*.log` 里 `error:` 数是否为 0、产物 mtime、以及 `strings mach.development.bcm2837 | grep` 是否含新字符串。打包时校对了 `bin/hk_telephony` 与 `lib/libredwood-sb.dylib` 两个条目之外与底座逐字节相同（脚本里 check）。

---

## 9. 重建与测试

内核：

```bash
cd /root/work/hackios
export XNU_SRC=/root/work/sat187/xnu \
       KERNEL=/root/work/sat187/xnu/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837 \
       PATH=/root/work/sat173/bin:$PATH
bash xnu-build.sh -k -j10 > /root/work/sat187/build.log 2>&1
grep -c 'error:' /root/work/sat187/build.log
strings -a "$KERNEL" | grep -c 'STOP sent to the modem'
```

守护进程：

```bash
source /root/work/hackios/xnu-env.sh
xnu-clang -arch arm64 -isysroot "$THEOS/sdks/iPhoneOS16.5.sdk" -O1 -fobjc-arc \
  -framework Foundation -framework CoreFoundation -framework CoreTelephony -lobjc \
  -o /mnt/e/dsh/k30pro/sat190_hk hk_telephony.m
```

临时上机（会重启进 iOS，测试后需手动确认回到 Android）：

```powershell
python -u 'C:\Users\27109\.gemini\antigravity\brain\e461bcf1-a8d7-4ca0-9ec9-26e2e4e5035f\scratch\live_test_runner.py' `
  --xnup E:\dsh\k30pro\sat186\native-data3.xnup --label sat190_test --wait 80
```

判读日志：`hk_telephony: cellular data allowed -> 0 (from kPacketSetProperty)` → `data session: STOP sent to the modem (switch off)` → `data session -> 0 (modem)`；打开时 `START requested` → `WDS[4G] start_network_interface sent` → `WDS[4G] started handle=…` → `cell: the data session is UP: …`。出现 `start refused res=1 err=26` 说明碰到了旧的“已存在会话又重启”问题（应确保走 `already up` 分支）。
