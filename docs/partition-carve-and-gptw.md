# 无损划分 64 GiB `darwin` 分区与 `GPTW` 格式说明

适用前提：Redmi K30 Pro / Zoom（`lmi` / `lmipro`），Android `/data` 为**未加密 f2fs**，已解锁 Bootloader 并具有 root 权限。

## 1. 核心原理

1. **只读备份当前设备状态**（强烈建议同时备份 `super`、`boot`、`recovery`、`dtbo`、`vbmeta`、`misc`）：
   - 通过 `dd` 读出主 GPT 头（LBA 0..7，32 KiB）与尾部备份 GPT（最后 8 个 4096B 块）。
   - 读取当前 `/proc/fs/f2fs/<dev>/segment_info` 与 f2fs superblock，确认尾部待让出的块区间不存在有效数据段。
2. **原地缩容 f2fs 文件系统**：
   - 使用 `tools/android/f2fs-resize.c` 编译出的无 libc 静态工具 `f2fs-resize`，向 Android 内核发起 `F2FS_IOC_RESIZE_FS`（`0x4008f510`）将挂载中的 `/data` 原地缩至目标块数（不格式化、保数据）。
3. **计算新 GPT 并生成双份 CRC**：
   - `tools/userdata-carve.py` 校验缩容后的 superblock 与空闲段边界，按 **UFS 4096 字节逻辑块**生成 `gpt-head.new` 与 `gpt-tail.new`（注意：**GPT LBA 单位是 4096 字节，不是 `sysfs` 报告的 512 字节扇区，差 8 倍**）。
   - 在 `userdata` 末尾切出名为 `darwin` 的分区（类型 `7C3457EF-0000-11AA-AA11-00306543ECAC`）。

## 2. `GPTW` 二进制包格式（供 UEFI 写入器校验）

```text
Offset  Size    Field
0       4       Magic: b"GPTW"
4       4       Payload length: uint32(131072)
8       32768   old_head (实机当前 LBA 0..7)
32776   32768   old_tail (实机当前末尾 8 个 4096B LBA)
65544   32768   new_head (新主 GPT)
98312   32768   new_tail (新备份 GPT)
131080  4       uint32(crc32(bytes[8 : 131080]))
```

## 3. 常见工程陷阱

- **缩容与写 GPT 必须同一次开机完成**：缩容后若先重启进 Android，开机阶段 `fs_mgr` 会把 f2fs 重新扩回原分区大小。
- **Android 开机后不会自动把扩回的分区撑满**：实机还原单系统把 GPT 恢复到 226 G 后，`/data` 仍停留在 162 G；`fsck.f2fs` 与 `resize.f2fs` 本质是同一二进制按 `argv[0]` 分支，需在 TWRP/Recovery 下用 `resize.f2fs`（或对应软链接）扩回。
- **`adb shell` 与 Windows CRLF 陷阱**：复杂 root 命令须用 `su -c '...'` 单引号整包；Windows 生成脚本落盘到设备时务必强制 LF，否则设备 ash 会因 `\r` 报错。
