# Android `baseband_guard` 禁写整盘与 UEFI GPT 写入/回滚方案

## 1. 现象与排查结论

在带第三方安全钩子（如 `baseband_guard`）的 Android 内核上，向 `/dev/block/sda` 写分区表会全部失败：

```text
dd: /dev/block/sda: write error: Operation not permitted
0 bytes copied
```

实机排查记录（已排除用户态常见干扰）：
- `setenforce 0`（SELinux Permissive）后仍返回 `EPERM`
- `su -M`（全局挂载命名空间）后仍返回 `EPERM`
- `/sys/class/block/sda/ro` 为 `0`
- `exec 3<>/dev/block/sda` 能成功打开读写句柄（`OPEN_OK`），但 `write()` 被内核块层直接拒绝
- `dmesg` 可见：`baseband_guard: pid ... has been marked as untrusted process due to its selinux domain`（域为 `u:r:ksu:s0`）

**结论**：Android 运行时无法绕过该内核块写保护，必须在启动前进入 **UEFI** 层写盘。

## 2. UEFI `EFI_BLOCK_IO_PROTOCOL` 写入与回滚

对应源码见 [patches/loader/build_gpt_write_uefi.sh](../patches/loader/build_gpt_write_uefi.sh) 与 `flasher/core/carve.py` / `gpt.py`：

1. 将 `GPTW`（131,084 字节）通过 `fastboot stage` 上传到临时启动的 UEFI 写盘镜像（`oem run 61` 触发）。
2. `lmi_write_gpt()` 在 UEFI 下枚举物理 `unit0`：取所有非 logical、块大小 4096 的句柄里 `last_block + 1` **最大**的那个。校验魔数与 CRC32 后，先读取磁盘实测头部与尾部并与 `old_head` / `old_tail` 逐字节比对；**任意 1 字节不一致立即 `GPT_ABORT` 拒绝写盘**。
3. 校验通过后按安全顺序写入并 `flush_blocks`：主分区表（LBA 2..3）→ 主 GPT 头（LBA 1）→ 备份表+头（最后 4 块），全部写完后回读逐字节比对。

> **容量适配**：早期版本的这三处位置写死成开发机（256 GB，62175232 块）的值，导致 128 GB 机报
> `GPT_ABORT: unit0 (62175232x4096) not found`。现在全部由 `media->last_block` 推算：
> 尾部读 = `总块数 - 8`，尾部写 = `总块数 - 4`。256 GB 上算出的值与旧常量完全一致（等价），
> 128 GB / 512 GB 则自动跟随。

## 3. 重要教训：`old_*` 必须用实机实时值

还原单系统时曾直接拿当年划区留下的 `gpt-tail.new` 当 `old_tail`，触发保护性中止：

```text
GPT_ABORT: pre-check old_tail mismatch st=0
```

原因是盘上备份 GPT 曾被系统改写过。因此构造 `GPTW` 时，**`old_head` 与 `old_tail` 必须每次从设备实时 `dd` 读回**，再配合原厂静态备份作为 `new_head` / `new_tail`。
