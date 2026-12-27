"""读、校验、比对、写回 GPT 分区表。

这里的每一条判断都是纯字节计算，不需要手机在场，因此「快照是否可信」「两份表是否一致」
这类问题可以先在电脑上定下来，再决定要不要动磁盘。
"""

from __future__ import annotations

import binascii
import struct
import subprocess
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Tuple


CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0x08000000)


def _hidden(cmd, **kw):
    """subprocess.run without a console window.

    A --windowed build has no console of its own, so every child would open one.
    The flag is a no-op on platforms that lack it.
    """
    kw.setdefault("creationflags", CREATE_NO_WINDOW)
    return subprocess.run(cmd, **kw)


SECTOR = 512
GPT_SIG = b"EFI PART"
HEADER_SIZE = 92
ENTRY_SIZE_EXPECTED = 128
# 主表：MBR + 表头 + 32 个条目的扇区，共 34 个；备份表在磁盘最后 33 个扇区。
PRIMARY_SECTORS = 34
# The tail copy is table-first then header, so it needs the table's sectors
# plus one: 64 entries x 128 B = 8192 B = 16 sectors, padded to 32, plus the
# header. 33 dropped the last table sector and truncated the array.
BACKUP_SECTORS = 34

DARWIN_TYPE = bytes.fromhex("ef57347c000011aaaa1100306543ecac")
DARWIN_UNIQ = bytes.fromhex("28d5b7a4beb349faaf194b85f8e8b8ed")


class GptError(ValueError):
    """Raised when a byte range is not a usable GPT."""


def format_guid(raw: bytes) -> str:
    if len(raw) != 16:
        return ""
    a, b, c = struct.unpack("<IHH", raw[:8])
    return f"{a:08x}-{b:04x}-{c:04x}-{raw[8:10].hex()}-{raw[10:16].hex()}"


@dataclass
class GptEntry:
    index: int
    type_guid: str
    unique_guid: str
    first_lba: int
    last_lba: int
    attributes: int
    name: str

    @property
    def blocks(self) -> int:
        return self.last_lba - self.first_lba + 1

    @property
    def is_darwin(self) -> bool:
        return self.name == "darwin" or self.type_guid == format_guid(DARWIN_TYPE) \
            or self.unique_guid == format_guid(DARWIN_UNIQ)


@dataclass
class GptImage:
    path: Optional[Path] = None
    revision: int = 0
    header_crc_ok: bool = False
    entries_crc_ok: bool = False
    current_lba: int = 0
    backup_lba: int = 0
    first_usable: int = 0
    last_usable: int = 0
    disk_guid: str = ""
    entry_count: int = 0
    entry_size: int = 0
    entries: List[GptEntry] = field(default_factory=list)
    problems: List[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return self.header_crc_ok and self.entries_crc_ok and not self.problems

    def by_name(self, name: str) -> Optional[GptEntry]:
        for e in self.entries:
            if e.name == name:
                return e
        return None

    def summary(self) -> str:
        state = "校验通过" if self.ok else "有问题"
        return (f"{state}：{len(self.entries)} 个分区，first_usable={self.first_usable}，"
                f"last_usable={self.last_usable}，hdr_crc={self.header_crc_ok}，ents_crc={self.entries_crc_ok}")


def _entries_offset(raw: bytes, sig_off: int, ents_lba: int, hsz: int) -> int:
    """Where the entry array really starts inside a dumped byte range.

    Two things vary between dumps and neither is safe to assume: the sector unit
    (this disk counts 4096-byte LBAs while sysfs counts 512-byte sectors) and the
    copy's layout (the primary puts the table after its header, the backup puts
    it before). So instead of computing an offset, find the bytes the header's
    CRC accepts -- at sector boundaries first, then anywhere. A dump is at most a
    few dozen kilobytes, so a full scan costs nothing and cannot pick wrong: the
    CRC is what the firmware itself checks.
    """
    n_ents, ent_size, ents_crc = struct.unpack("<III", raw[sig_off + 80:sig_off + 92])
    want = n_ents * ent_size
    if want <= 0 or want > len(raw):
        return sig_off + hsz

    def matches(at: int) -> bool:
        return (binascii.crc32(raw[at:at + want]) & 0xFFFFFFFF) == ents_crc

    limit = len(raw) - want
    # sector-aligned positions first: that is where a table actually lives
    for unit in (4096, 512):
        for at in range(0, limit + 1, unit):
            if matches(at):
                return at
    for at in range(0, limit + 1):
        if matches(at):
            return at
    return sig_off + hsz


def parse(raw: bytes, path: Optional[Path] = None) -> GptImage:
    """Parse a byte range that contains the GPT header (the MBR may or may not be in front)."""
    img = GptImage(path=path)
    if len(raw) < HEADER_SIZE:
        raise GptError(f"数据太短（{len(raw)} 字节），不可能是 GPT")
    off = raw.find(GPT_SIG)
    if off < 0:
        raise GptError("找不到 “EFI PART” 签名")
    if off + HEADER_SIZE > len(raw):
        raise GptError("表头被截断")
    hdr = raw[off:off + HEADER_SIZE]
    (rev, hsz, hcrc) = struct.unpack("<III", hdr[8:20])
    (img.current_lba, img.backup_lba, img.first_usable, img.last_usable) = struct.unpack("<QQQQ", hdr[24:56])
    img.disk_guid = format_guid(hdr[56:72])
    ents_lba, n_ents, ent_size, ents_crc = struct.unpack("<QIII", hdr[72:92])
    img.revision = rev
    img.entry_count = n_ents
    img.entry_size = ent_size

    if hsz < HEADER_SIZE or hsz > SECTOR:
        img.problems.append(f"表头大小异常：{hsz}")
    calc = binascii.crc32(hdr[:16] + b"\0\0\0\0" + hdr[20:hsz]) & 0xFFFFFFFF
    img.header_crc_ok = calc == hcrc
    if not img.header_crc_ok:
        img.problems.append(f"表头 CRC 不符：记录 {hcrc:08x}，计算 {calc:08x}")

    if ent_size != ENTRY_SIZE_EXPECTED:
        img.problems.append(f"条目大小异常：{ent_size}（应为 {ENTRY_SIZE_EXPECTED}）")
    # The entry array is located by ent_lba, not by following the header. On
    # this phone the dumps are 4096-byte blocks while the header counts 512-byte
    # sectors, so translate by the sector size the dump actually used.
    ents_start = _entries_offset(raw, off, ents_lba, hsz)
    ents_end = ents_start + n_ents * ent_size
    if ents_end > len(raw):
        img.problems.append("条目数组被截断")
        ents_end = len(raw)
    ents = raw[ents_start:ents_end]
    ecrc = binascii.crc32(ents) & 0xFFFFFFFF
    img.entries_crc_ok = ecrc == ents_crc
    if not img.entries_crc_ok:
        img.problems.append(f"条目数组 CRC 不符：记录 {ents_crc:08x}，计算 {ecrc:08x}")

    for i in range(n_ents):
        e = ents[i * ent_size:(i + 1) * ent_size]
        if len(e) < ent_size or e[:16] == b"\0" * 16:
            continue
        first, last, attrs = struct.unpack("<QQQ", e[32:56])
        name = e[56:128].decode("utf-16-le", "replace").rstrip("\0")
        img.entries.append(
            GptEntry(
                index=i + 1,
                type_guid=format_guid(e[0:16]),
                unique_guid=format_guid(e[16:32]),
                first_lba=first,
                last_lba=last,
                attributes=attrs,
                name=name,
            )
        )
    return img


def load(path: Path) -> GptImage:
    return parse(Path(path).read_bytes(), Path(path))


def diff(before: GptImage, after: GptImage) -> List[str]:
    """Human-readable difference between two tables, keyed by partition name."""
    out: List[str] = []
    a: Dict[str, GptEntry] = {e.name: e for e in before.entries}
    b: Dict[str, GptEntry] = {e.name: e for e in after.entries}
    for name in sorted(set(a) | set(b)):
        ea, eb = a.get(name), b.get(name)
        if ea is None:
            out.append(f"+ 新增 {name}：{eb.first_lba}..{eb.last_lba}，{eb.blocks} 块，类型 {eb.type_guid[:8]}…")
        elif eb is None:
            out.append(f"- 删除 {name}：原先 {ea.first_lba}..{ea.last_lba}")
        elif (ea.first_lba, ea.last_lba) != (eb.first_lba, eb.last_lba):
            out.append(
                f"~ {name} 边界变化：{ea.first_lba}..{ea.last_lba} → {eb.first_lba}..{eb.last_lba}"
                f"（{eb.blocks - ea.blocks:+d} 块）"
            )
        elif (ea.type_guid, ea.unique_guid) != (eb.type_guid, eb.unique_guid):
            out.append(f"~ {name} GUID 变化")
    if before.last_usable != after.last_usable:
        out.append(f"~ last_usable_lba：{before.last_usable} → {after.last_usable}")
    return out


def compare_tables(before: GptImage, after: GptImage) -> Tuple[bool, List[str]]:
    """True when the only difference between two tables is the carve itself.

    Expected: darwin appears, and userdata keeps its first LBA but ends somewhere else
    (it shrinks when carving, grows when restoring). Anything else -- a partition that
    moved, a GUID that changed, an extra entry -- makes the pair unusable as a
    "before/after" reference and is reported as such.
    """
    changes = diff(before, after)
    ua, ub = before.by_name("userdata"), after.by_name("userdata")
    da, db = before.by_name("darwin"), after.by_name("darwin")
    if ua is None or ub is None or da is not None or db is None:
        return False, changes
    if ua.first_lba != ub.first_lba:
        return False, changes
    if before.last_usable != after.last_usable:
        return False, changes
    expected = 1 + (1 if ua.last_lba != ub.last_lba else 0)
    return len(changes) == expected, changes


# --- 与设备侧交互（需要 root 与 adb） --------------------------------------------

def total_sectors(adb: Path, serial: str) -> int:
    """Disk size in 512-byte sectors, from sysfs with blockdev as the fallback."""
    import subprocess

    def run(cmd: str) -> str:
        q = _hidden(
            [str(adb), "-s", serial, "shell", "su", "-c", cmd],
            capture_output=True, text=True, timeout=20,
        )
        return (q.stdout or q.stderr or "").strip()

    out = run("cat /sys/class/block/sda/size")
    if out.isdigit() and int(out) > 0:
        return int(out)
    out = run("blockdev --getsz /dev/block/sda")
    if out.isdigit() and int(out) > 0:
        return int(out)
    raise GptError("读不到磁盘大小（sysfs 与 blockdev 都失败）")


def dump(adb: Path, serial: str, dest_dir: Path, label: str) -> Tuple[Path, Path]:
    """Copy both GPT copies off the phone, in the disk's own sector size.

    The two copies are not at fixed byte offsets: the primary sits at the start
    and the backup at whatever the header's alternate_lba names. This machine's
    LBA counts 4096-byte blocks while sysfs counts 512-byte sectors, so the
    offsets are derived from the header that is already on the disk instead of
    from a sector count computed here.
    """
    import subprocess

    dest_dir.mkdir(parents=True, exist_ok=True)
    primary = dest_dir / f"gpt-{serial}-{label}-primary.bin"
    backup = dest_dir / f"gpt-{serial}-{label}-backup.bin"

    def sh(cmd: str, timeout: float = 60.0) -> str:
        q = _hidden([str(adb), "-s", serial, "shell", "su", "-c", cmd],
                           capture_output=True, text=True, timeout=timeout)
        return (q.stdout or "") + (q.stderr or "")

    def grab(bs: int, skip: int, count: int, remote: str, local: Path) -> None:
        out = sh(f"'dd if=/dev/block/sda of={remote} bs={bs} skip={skip} count={count} && chmod 644 {remote}'")
        if "records out" not in out:
            raise GptError(f"dd 失败（bs={bs} skip={skip}）：{out.strip()[:200]}")
        q = _hidden([str(adb), "-s", serial, "pull", remote, str(local)],
                           capture_output=True, text=True, timeout=120)
        if q.returncode != 0:
            raise GptError(f"adb pull 失败：{(q.stdout or q.stderr).strip()[:200]}")
        sh(f"rm -f {remote}")

    # Read the primary header to learn the disk's LBA unit and where the backup is.
    # 32 KB from the start covers the protective MBR, the header and the table
    # under either sector unit, so the probe does not depend on guessing first.
    probe_remote = "/data/local/tmp/.gpt_probe.bin"
    grab(512, 0, 64, probe_remote, dest_dir / ".probe.bin")
    probe = (dest_dir / ".probe.bin").read_bytes()
    sig = probe.find(b"EFI PART")
    if sig < 0:
        raise GptError("主表位置没有 GPT 签名，无法确定磁盘布局")
    alt_lba, = struct.unpack_from("<Q", probe, sig + 32)
    ent_lba, n_ents, ent_size = struct.unpack_from("<QII", probe, sig + 72)

    # The largest plausible unit that makes alt_lba fit inside the device.
    total_512 = total_sectors(adb, serial)          # sysfs: 512-byte sectors
    unit = 512
    for cand in (4096, 512):
        if alt_lba * cand <= total_512 * 512:
            unit = cand
            break
    table_bytes = max(16384, n_ents * ent_size)
    sectors_per_table = (table_bytes + unit - 1) // unit
    backup_sectors = sectors_per_table + 1          # table, then the header

    grab(unit, 0, sectors_per_table + 2, probe_remote, primary)
    grab(unit, alt_lba + 1 - backup_sectors, backup_sectors, probe_remote, backup)
    (dest_dir / ".probe.bin").unlink(missing_ok=True)
    return primary, backup


def sgdisk_present(adb: Path, serial: str) -> Optional[str]:
    import subprocess

    q = _hidden(
        [str(adb), "-s", serial, "shell", "su", "-c",
         "'for d in /data/local/tmp/sgdisk /system/bin/sgdisk /sbin/sgdisk; do [ -x $d ] && echo $d && break; done'"],
        capture_output=True, text=True, timeout=20,
    )
    out = (q.stdout or "").strip()
    return out.splitlines()[0] if out else None


def push_sgdisk(adb: Path, serial: str, local: Path) -> str:
    """Push a static sgdisk and make it executable; returns the on-device path."""
    import subprocess

    remote = "/data/local/tmp/sgdisk"
    q = _hidden([str(adb), "-s", serial, "push", str(local), remote],
                       capture_output=True, text=True, timeout=120)
    if q.returncode != 0:
        raise GptError(f"push sgdisk 失败：{(q.stdout or q.stderr).strip()[:200]}")
    _hidden([str(adb), "-s", serial, "shell", "su", "-c", f"chmod 755 {remote}"], timeout=20)
    return remote


def write_back(adb: Path, serial: str, sgdisk_remote: str, local_file: Path) -> None:
    """Restore a dumped GPT (the dump layout sgdisk produces: header + entries)."""
    import subprocess

    remote = "/data/local/tmp/gpt-restore.bin"
    q = _hidden([str(adb), "-s", serial, "push", str(local_file), remote],
                       capture_output=True, text=True, timeout=120)
    if q.returncode != 0:
        raise GptError(f"push 失败：{(q.stdout or q.stderr).strip()[:200]}")
    q = _hidden(
        [str(adb), "-s", serial, "shell", "su", "-c",
         f"{sgdisk_remote} --load-backup={remote} /dev/block/sda"],
        capture_output=True, text=True, timeout=180,
    )
    if q.returncode != 0:
        raise GptError(f"写回失败：{(q.stdout or q.stderr).strip()[:300]}")


def crc_hex(data: bytes) -> str:
    return f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"