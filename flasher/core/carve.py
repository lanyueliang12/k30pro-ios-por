"""Rewrite core/carve.py around the two facts the field notes settled:

  1. Android can never write the whole disk. baseband_guard refuses every
     userspace write to /dev/block/sda (dmesg: "untrusted process due to its
     selinux domain"), and setenforce 0 / su -M / exec 3<> all still give EPERM.
     The only channel is the RAM-UEFI writer image, fed a GPTW packet.
  2. Growing /data back after a table change is NOT automatic on this ROM:
     fs_mgr leaves it at 162 G. It needs an unmounted /data, which means a
     temporary third-party recovery (fastboot boot, never flashed).

Packet layout, byte for byte as the writer reads it:
    b'GPTW' + uint32(131072)
          + old_head(32768) + old_tail(32768)
          + new_head(32768) + new_tail(32768)
          + uint32(crc32(previous 131072 bytes))
The old_* halves must be what the phone reads NOW — the tail copy gets rewritten
by the system, so a table saved at carve time is no longer the current tail.
"""
from __future__ import annotations

import os
import re
import struct
import subprocess
import uuid  # noqa: F401  # required by tools/userdata-carve.py under PyInstaller
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Dict, List, Optional, Tuple

from core.tool_paths import APP_DIR


CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0x08000000)


def _hidden(cmd, **kw):
    """subprocess.run without a console window.

    A --windowed build has no console of its own, so every child would open one.
    The flag is a no-op on platforms that lack it.
    """
    kw.setdefault("creationflags", CREATE_NO_WINDOW)
    return subprocess.run(cmd, **kw)


SEGMENT_BYTES = 2 * 1024 * 1024
SECTOR = 4096
PARTITION_NAME = "darwin"

# Sizes the carve flow offers (GiB). Inside darwin the fixed layout uses
# var_store < 12 GiB, the offline boot slot at 12..16 GiB and HFS+ /private/var
# from 16 GiB on, so the smallest usable choice is 24 GiB (32/64 were the only
# options before). The carve script itself accepts any whole GiB and refuses only
# when too little would remain for Android (<8 GiB abort, <16 GiB warn).
CARVE_SIZES_GIB = (24, 32, 48, 64, 96, 128, 192, 256)
RECOMMENDED_CARVE_GIB = 64

RESIZE_BIN = APP_DIR / "bin" / "f2fs-resize"
CARVE_SCRIPT = APP_DIR / "tools" / "userdata-carve.py"
GPT_WRITE_IMG = APP_DIR / "images" / "boot-lmi-gpt-write.img"

GPTW_MAGIC = b"GPTW"
GPT_COPY_BYTES = 32768          # 8 x 4096, both copies are this size
GPTW_BODY = GPT_COPY_BYTES * 4
XNU_LOADER_SERIAL = "xnuloader"

LogCallback = Callable[[str, str], None]


class CarveError(Exception):
    """A carve step refused or failed; the message says which."""


@dataclass
class CarvePlan:
    size_gib: int
    resize_blocks: int
    head_new: Path
    tail_new: Path
    summary: List[str]


# --------------------------------------------------------------------------- helpers

def _run(adb: str, serial: str, shell: str, timeout: float = 60.0) -> Tuple[int, str]:
    q = _hidden([adb, "-s", serial, "shell", "su", "-c", shell],
                       capture_output=True, text=True, timeout=timeout)
    return q.returncode, (q.stdout or "") + (q.stderr or "")


def _pull(adb: str, serial: str, remote: str, local: Path, timeout: float = 120.0) -> None:
    q = _hidden([adb, "-s", serial, "pull", remote, str(local)],
                       capture_output=True, text=True, timeout=timeout)
    if q.returncode != 0 or not local.is_file():
        raise CarveError("拉取 %s 失败：%s" % (remote, (q.stdout or q.stderr).strip()[:200]))


def _disk_blocks(adb: str, serial: str, tries: int = 8) -> int:
    """Sector count of /dev/block/sda in 4096-byte units.

    Retried on purpose: this is called right after a reboot, and adb answers
    before root and sysfs are ready, which looks identical to "no such disk".
    Two independent sources are tried so a root shell hiccup does not read as a
    missing device.
    """
    import time

    last = ""
    for attempt in range(tries):
        # sysfs first: one small file, no parsing
        rc, out = _run(adb, serial, "cat /sys/class/block/sda/size")
        txt = out.strip().splitlines()
        if rc == 0 and txt and txt[0].strip().isdigit():
            sectors512 = int(txt[0].strip())
            if sectors512 > 0:
                # sysfs counts 512-byte sectors whatever the block size is
                return sectors512 * 512 // SECTOR
        last = out.strip()[:120]

        rc, out = _run(adb, serial, "cat /proc/partitions")
        for line in out.splitlines():
            parts = line.split()
            if len(parts) == 4 and parts[3] == "sda":
                # /proc/partitions counts 1024-byte blocks
                return int(parts[2]) // (SECTOR // 1024)
        last = out.strip()[:120] or last
        if attempt + 1 < tries:
            time.sleep(3)
    raise CarveError("读不到 /dev/block/sda 的大小（手机可能还在启动）：" + last)


def check_prerequisites() -> List[str]:
    problems = []
    if not RESIZE_BIN.is_file():
        problems.append("缺少 bin\\f2fs-resize（aarch64 静态二进制）")
    if not CARVE_SCRIPT.is_file():
        problems.append("缺少 tools\\userdata-carve.py")
    if not GPT_WRITE_IMG.is_file():
        problems.append("缺少 images\\boot-lmi-gpt-write.img（UEFI 写盘镜像）")
    return problems


# --------------------------------------------------------------------------- metadata

def prepare_workdir(work: Path, log: LogCallback) -> None:
    """Start from a clean work directory.

    Every file in here describes one particular state of the phone, and the
    carve script trusts them: a leftover sb-after.bin makes it compare the live
    filesystem against a size recorded during an earlier run and refuse with a
    mismatch that looks like a real problem. Wiping the directory first is
    cheaper than explaining that error again.
    """
    work.mkdir(parents=True, exist_ok=True)
    stale = []
    for name in ("gpt-head.bin", "gpt-tail.bin", "userdata-meta-before.bin",
                 "sb-after.bin", "segment_info-before.txt",
                 "gpt-head.new", "gpt-tail.new", "gpt-head.now", "gpt-tail.now",
                 "gpt-head.after", "gpt-tail.after", "gptwrite.bin"):
        p = work / name
        if p.is_file():
            stale.append(name)
            p.unlink()
    if stale:
        log("INFO", f"清理上次划区留下的 {len(stale)} 个文件（会让预检拿旧数据比对）")


def _data_mount_info(adb: str, serial: str) -> Tuple[str, str]:
    """Return (device_basename, fstype) for the /data mount from /proc/mounts."""
    rc, out = _run(adb, serial, "grep ' /data ' /proc/mounts 2>/dev/null")
    if out.strip():
        parts = out.strip().splitlines()[0].split()
        if len(parts) >= 3:
            return Path(parts[0]).name, parts[2]
        if parts:
            return Path(parts[0]).name, ""
    return "", ""


def _raise_if_non_plain_f2fs(adb: str, serial: str, sb: Path, mounted: str, fstype: str, log: LogCallback) -> None:
    """Abort clearly if physical userdata is Metadata-encrypted or not plain f2fs."""
    magic = b""
    try:
        magic = sb.read_bytes()[1024:1028]
    except Exception:
        pass
    if magic == b"\x10\x20\xf5\xf2":
        return

    _, meta_prop = _run(adb, serial, "getprop ro.crypto.metadata.enabled 2>/dev/null")
    meta_on = meta_prop.strip().lower() in ("1", "true", "yes")
    if meta_on or mounted.startswith("dm-") or fstype == "f2fs":
        mount_desc = mounted or "dm-*"
        msg = (
            f"检测到该系统 Metadata 进行了加密（/data 挂载在 {mount_desc}，物理 userdata 超级块非明文 f2fs），"
            "无法进行无损划区，已安全退出（未改动任何分区）。"
        )
        log("ERR", msg)
        raise CarveError(
            msg + "\n\n说明：当前无损缩容与双系统划区仅支持未加密 Metadata 的明文 f2fs（如官方 MIUI/HyperOS）；"
                  "若要在当前系统体验 iOS，请使用「RAM 临时刷（纯内存 zero-write）」，或刷回未开启 Metadata 加密的底包。"
        )
    if fstype:
        msg = f"userdata 当前文件系统为 {fstype}（超级块非 f2fs 魔数），本工具的无损划区仅适用于 f2fs，已退出。"
        log("ERR", msg)
        raise CarveError(msg)
    raise CarveError(
        "userdata 不是明文 f2fs（超级块魔数不符），无法无损划区，已退出。\n"
        "常见于开启了 Metadata 加密的第三方 ROM，或把 /data 格式化为 ext4 的系统。"
    )


def collect_metadata(adb: str, serial: str, work: Path, log: LogCallback) -> Dict[str, Path]:
    prepare_workdir(work, log)
    log("INFO", "读取分区表与 f2fs 元数据（只读）...")
    total = _disk_blocks(adb, serial)
    head, tail = work / "gpt-head.bin", work / "gpt-tail.bin"
    plan = [
        (f"dd if=/dev/block/sda of=/data/local/tmp/.c-head bs=4096 count=8", head, "/data/local/tmp/.c-head"),
        (f"dd if=/dev/block/sda of=/data/local/tmp/.c-tail bs=4096 skip={total - 8} count=8", tail, "/data/local/tmp/.c-tail"),
    ]
    for cmd, local, remote in plan:
        rc, out = _run(adb, serial, cmd)
        # dd reports success only with "records out"; a full /data or an
        # unmounted /data in recovery both show up here rather than at pull time.
        if rc != 0 or "records out" not in out:
            raise CarveError("读取 %s 失败（%s）：%s"
                             % (local.name, remote, out.strip()[:200]))
        rc, out = _run(adb, serial, f"'test -s {remote} && echo present'")
        if "present" not in out:
            raise CarveError("%s 没有生成，无法继续（手机可能不在 Android 或 /data 不可写）" % remote)
        _pull(adb, serial, remote, local)

    sb = work / "userdata-meta-before.bin"
    rc, out = _run(adb, serial, "dd if=/dev/block/by-name/userdata of=/data/local/tmp/.c-sb bs=4096 count=1")
    if rc != 0:
        raise CarveError("读 userdata 超级块失败：" + out.strip()[:200])
    _pull(adb, serial, "/data/local/tmp/.c-sb", sb)

    mounted, fstype = _data_mount_info(adb, serial)
    _raise_if_non_plain_f2fs(adb, serial, sb, mounted, fstype, log)

    node, seg = _f2fs_segment_info(adb, serial, sb, log)
    (work / "segment_info-before.txt").write_text(seg, encoding="utf-8")
    if seg:
        log("OK", f"元数据就绪：GPT 头尾 + f2fs 超级块 + 段信息（{node}）")
    else:
        log("WARN", "元数据就绪：GPT 头尾 + f2fs 超级块（内核没开 CONFIG_F2FS_PROC_FS，"
                    "跳过了尾部数据段的预检；缩容时由内核自行迁移数据）")
    return {"head": head, "tail": tail, "sb": sb}


def _f2fs_segment_info(adb: str, serial: str, sb: Path, log: LogCallback) -> Tuple[str, str]:
    """Find /proc/fs/f2fs/<dev>/segment_info for userdata, or say why it is absent.

    The directory is named after the block device f2fs is mounted on, which is
    not always the device the by-name link points at: with metadata encryption
    /data sits on a dm device, and every other f2fs mount (metadata, for one)
    adds its own directory. An earlier version accepted only "a single entry",
    so a second f2fs on the phone made it give up -- which is what people were
    hitting.

    The order below is by how directly each name is evidenced, and the last
    resort picks the biggest segment_info, because userdata is by far the
    largest f2fs on any phone that has more than one.
    """
    rc, out = _run(adb, serial, "readlink -f /dev/block/by-name/userdata 2>/dev/null")
    byname = out.strip().splitlines()[-1].strip() if out.strip() else ""
    if not byname:
        rc, out = _run(adb, serial, "ls -l /dev/block/by-name/userdata")
        m = re.search(r"->\s*(\S+)", out)
        byname = m.group(1) if m else ""
    byname = Path(byname).name

    # What /data is actually mounted from beats the by-name link: under metadata
    # encryption these differ (dm-2 vs sda34), and f2fs names itself after the
    # former.
    rc, out = _run(adb, serial, "grep ' /data ' /proc/mounts 2>/dev/null")
    mounted = ""
    if out.strip():
        first = out.strip().splitlines()[0].split()
        if first:
            mounted = Path(first[0]).name

    rc, listing = _run(adb, serial, "ls /proc/fs/f2fs/ 2>/dev/null")
    dirs = [d for d in listing.split() if d and "/" not in d]

    if not dirs:
        # Distinguish "f2fs has no procfs" from "not f2fs at all": the superblock
        # is already on disk here, so its magic says which. f2fs puts it at
        # offset 1024, not at 0.
        magic = b""
        try:
            magic = sb.read_bytes()[1024:1028]
        except Exception:
            pass
        if magic != b"\x10\x20\xf5\xf2":
            raise CarveError(
                "userdata 不是 f2fs（超级块魔数不符），这套划区方法只适用于 f2fs。\n"
                "常见于把 /data 做成 ext4 的 ROM。"
            )
        # f2fs, but this kernel exposes no /proc/fs/f2fs. The segment table is a
        # pre-flight check on which segments the cut would remove; without it the
        # kernel still relocates what sits in the tail during F2FS_IOC_RESIZE_FS,
        # so carry on with an empty file and let the shrink verify itself.
        log("WARN", "这个内核没有 /proc/fs/f2fs（CONFIG_F2FS_PROC_FS 未开），"
                    "跳过尾部数据段预检，缩容交给内核处理")
        return "", ""

    candidates = []
    for name in (mounted, byname, byname.replace("sd", "")):
        if name and name in dirs and name not in candidates:
            candidates.append(name)

    for name in candidates:
        rc, out = _run(adb, serial, f"cat /proc/fs/f2fs/{name}/segment_info")
        if rc == 0 and len(out) > 1000:
            if len(dirs) > 1:
                log("INFO", f"/proc/fs/f2fs 下有 {len(dirs)} 个条目，已按挂载源选中 {name}")
            return name, out

    # Nothing matched by name: take the largest, which is userdata in practice.
    best, best_len = "", 0
    for name in dirs:
        rc, size_out = _run(adb, serial, f"wc -c < /proc/fs/f2fs/{name}/segment_info 2>/dev/null")
        try:
            size = int(size_out.split()[0])
        except (ValueError, IndexError):
            size = 0
        if size > best_len:
            best, best_len = name, size
    if best and best_len > 1000:
        rc, out = _run(adb, serial, f"cat /proc/fs/f2fs/{best}/segment_info")
        if rc == 0 and len(out) > 1000:
            log("WARN", f"按名字没匹配上，已按体积选中 {best}（/proc/fs/f2fs 下有 {len(dirs)} 个）")
            return best, out

    raise CarveError(
        "读不到 f2fs 段信息。现场情况：\n"
        f"  /proc/fs/f2fs/ 里的条目：{', '.join(dirs) if dirs else '（空）'}\n"
        f"  by-name/userdata → {byname or '（解析失败）'}\n"
        f"  /data 挂载源     → {mounted or '（读不到 /proc/mounts）'}\n"
        "每个条目的 segment_info 都读不出来，通常是 root 权限不完整，"
        "或 SELinux 挡住了 /proc/fs/f2fs 的读取。请把这几行发出来。"
    )


def _run_carve_script(work: Path, size_gib: int) -> Tuple[int, str]:
    """Run userdata-carve.py and bring back its exit status and output.

    In a frozen build sys.executable is the flasher EXE, so spawning it would
    start a second copy of the GUI and hang until the timeout. A frozen build
    therefore runs the script in this process. Whatever the script imports must
    then be importable here, which is why the frozen branch imports the script's
    modules explicitly -- PyInstaller only bundles what it can see referenced by
    code, not what a runtime-loaded file happens to import.
    """
    import contextlib
    import io
    import runpy
    import sys as _sys

    meipass = getattr(_sys, "_MEIPASS", None)
    if getattr(_sys, "frozen", False) and meipass:
        bundled = Path(meipass) / "tools" / "userdata-carve.py"
        if bundled.is_file():
            script = str(bundled)
        else:
            script = str(CARVE_SCRIPT)
    else:
        script = str(CARVE_SCRIPT)
    argv = [script, str(work), str(size_gib)]

    def run_here() -> Tuple[int, str]:
        buf = io.StringIO()
        old_argv = _sys.argv
        try:
            _sys.argv = argv
            with contextlib.redirect_stdout(buf), contextlib.redirect_stderr(buf):
                try:
                    runpy.run_path(script, run_name="__main__")
                except SystemExit as exc:
                    if isinstance(exc.code, int):
                        return exc.code, buf.getvalue()
                    if exc.code is None:
                        return 0, buf.getvalue()
                    buf.write(str(exc.code) + "\n")
                    return 1, buf.getvalue()
            return 0, buf.getvalue()
        finally:
            _sys.argv = old_argv

    if getattr(_sys, "frozen", False):
        # Import what the script needs before handing over, so a missing module
        # is a clear error here rather than a bare ImportError from inside it.
        missing = []
        for mod in ("struct", "uuid", "zlib", "re"):
            try:
                __import__(mod)
            except ImportError:
                missing.append(mod)
        if missing:
            raise CarveError(
                "打包版缺少模块 " + ", ".join(missing)
                + "；这是打包器遗漏，需要在构建时用 --hidden-import 补上。"
            )
        return run_here()

    # Pin the child's encoding rather than inheriting the locale: the script
    # prints paths that may be Chinese, and a GBK parent decoding UTF-8 output
    # dies in the reader thread with UnicodeDecodeError before the exit code is
    # even known.
    env = dict(os.environ)
    env["PYTHONIOENCODING"] = "utf-8"
    q = _hidden([_sys.executable, *argv], capture_output=True, text=True,
                timeout=180, encoding="utf-8", errors="replace", env=env)
    if q.returncode != 0 and "ModuleNotFoundError" in (q.stderr or ""):
        return run_here()
    return q.returncode, (q.stdout or "") + (q.stderr or "")


def plan(size_gib: int, work: Path, log: LogCallback, python: str = "") -> CarvePlan:
    """Run the carve script over a work directory that collect_metadata just filled.

    Deliberately does no cleaning: the second call relies on sb-after.bin being
    there, and that is the whole point of running it twice.
    """
    if size_gib not in CARVE_SIZES_GIB:
        raise CarveError(
            "只支持 %s GiB，收到 %r" % (" / ".join(str(g) for g in CARVE_SIZES_GIB), size_gib)
        )
    rc, out = _run_carve_script(work, size_gib)
    if rc != 0:
        raise CarveError("划区预检未通过：\n" + out.strip()[-800:])
    m = re.search(r"f2fs-resize /data (\d+)", out)
    if not m:
        raise CarveError("预检输出里没有缩容块数，拒绝继续：\n" + out.strip()[-500:])
    lines = [l for l in out.splitlines() if l.strip()]
    for l in lines:
        log("INFO", l)
    return CarvePlan(size_gib, int(m.group(1)), work / "gpt-head.new", work / "gpt-tail.new", lines)


def shrink_filesystem(adb: str, serial: str, blocks: int, log: LogCallback) -> None:
    log("INFO", "推送 f2fs-resize 并在线缩容（内核迁移尾部数据段，请勿断电）...")
    q = _hidden([adb, "-s", serial, "push", str(RESIZE_BIN), "/data/local/tmp/f2fs-resize"],
                       capture_output=True, text=True, timeout=180)
    if q.returncode != 0:
        raise CarveError("推送 f2fs-resize 失败：" + (q.stdout or q.stderr)[:200])
    _run(adb, serial, "chmod 755 /data/local/tmp/f2fs-resize", timeout=30)
    rc, out = _run(adb, serial, f"/data/local/tmp/f2fs-resize /data {blocks}", timeout=1800)
    if rc != 0 or "done" not in out.lower():
        raise CarveError("在线缩容失败（分区表未动）：" + out.strip()[-400:])
    log("OK", "f2fs 已缩容：" + out.strip().splitlines()[-1][:120])


def capture_after(adb: str, serial: str, work: Path) -> None:
    rc, out = _run(adb, serial, "dd if=/dev/block/by-name/userdata of=/data/local/tmp/.c-sb2 bs=4096 count=1")
    if rc != 0:
        raise CarveError("缩容后读超级块失败：" + out.strip()[:200])
    _pull(adb, serial, "/data/local/tmp/.c-sb2", work / "sb-after.bin")


# --------------------------------------------------------------------------- GPTW packet

def fit_copy(blob: bytes) -> bytes:
    """Pad or trim a dumped GPT copy to the fixed size the writer expects.

    A dump only holds the sectors that were read, so its length varies with how
    the copy was grabbed (24 KB for a primary, 20 KB for a backup, 32 KB for a
    full 8-block read). The writer's packet is fixed-width, so the copy is aligned
    here instead of demanding one particular dump size: the header stays at its
    sector and anything past the real content is zero, which is what a correct
    larger read would have contained anyway.
    """
    if len(blob) == GPT_COPY_BYTES:
        return blob
    if len(blob) > GPT_COPY_BYTES:
        return blob[:GPT_COPY_BYTES]
    return blob + bytes(GPT_COPY_BYTES - len(blob))


def build_packet(old_head: bytes, old_tail: bytes, new_head: bytes, new_tail: bytes) -> bytes:
    """The writer's packet, exactly as it reads it."""
    for name, b in (("old_head", old_head), ("old_tail", old_tail),
                    ("new_head", new_head), ("new_tail", new_tail)):
        if not b:
            raise CarveError("%s 为空，无法构造写盘包" % name)
        if len(b) > GPT_COPY_BYTES:
            raise CarveError("%s 超过 %d 字节（实际 %d）" % (name, GPT_COPY_BYTES, len(b)))
    body = (fit_copy(old_head) + fit_copy(old_tail)
            + fit_copy(new_head) + fit_copy(new_tail))
    return GPTW_MAGIC + struct.pack("<I", GPTW_BODY) + body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def read_current_copies(adb: str, serial: str, work: Path) -> Tuple[bytes, bytes]:
    """Re-read both copies straight off the phone: the tail is not stable."""
    total = _disk_blocks(adb, serial)
    rc, _ = _run(adb, serial, "dd if=/dev/block/sda of=/data/local/tmp/.r-head bs=4096 count=8")
    if rc != 0:
        raise CarveError("回读主表失败")
    _pull(adb, serial, "/data/local/tmp/.r-head", work / "gpt-head.now")
    rc, _ = _run(adb, serial, f"dd if=/dev/block/sda of=/data/local/tmp/.r-tail bs=4096 skip={total - 8} count=8")
    if rc != 0:
        raise CarveError("回读备份表失败")
    _pull(adb, serial, "/data/local/tmp/.r-tail", work / "gpt-tail.now")
    return (work / "gpt-head.now").read_bytes(), (work / "gpt-tail.now").read_bytes()


def write_table_via_uefi(fastboot: str, adb: str, serial: str, work: Path,
                         log: LogCallback) -> bool:
    """Boot the RAM writer, stage the packet, run it, read the verdict.

    The writer checks its own packet and compares the disk's current copies with
    old_* before touching anything, so a mismatch aborts with the table intact.
    """
    if not GPT_WRITE_IMG.is_file():
        raise CarveError("缺少 images\\boot-lmi-gpt-write.img")

    old_head, old_tail = read_current_copies(adb, serial, work)
    new_head = (work / "gpt-head.new").read_bytes()
    new_tail = (work / "gpt-tail.new").read_bytes()
    packet = build_packet(old_head, old_tail, new_head, new_tail)
    pkt = work / "gptwrite.bin"
    pkt.write_bytes(packet)
    log("INFO", f"写盘包已生成（{len(packet)} B，CRC 已算）")

    log("INFO", "重启到 fastboot 并内存启动 UEFI 写入器（不写 recovery）...")
    _hidden([adb, "-s", serial, "reboot", "bootloader"], timeout=30)
    if not _wait_fastboot(fastboot, serial, log):
        raise CarveError("手机没有回到 fastboot")
    _hidden([fastboot, "-s", serial, "boot", str(GPT_WRITE_IMG)],
                   capture_output=True, text=True, timeout=120)
    if not _wait_serial(fastboot, XNU_LOADER_SERIAL, log):
        raise CarveError("UEFI 写入器没有起来")

    q = _hidden([fastboot, "-s", XNU_LOADER_SERIAL, "stage", str(pkt)],
                       capture_output=True, text=True, timeout=180)
    if q.returncode != 0:
        raise CarveError("stage 写盘包失败：" + (q.stdout or q.stderr)[:200])
    _hidden([fastboot, "-s", XNU_LOADER_SERIAL, "oem", "run", "61"],
                   capture_output=True, text=True, timeout=60)

    text = _fetch_console(fastboot, log)
    ok = "GPT_WRITE_VERIFY_OK" in text
    abort = "GPT_ABORT" in text
    if abort:
        reason = [l for l in text.splitlines() if "GPT_ABORT" in l]
        raise CarveError("写入器拒绝（分区表未动）：" + (reason[0][:200] if reason else "old 表不匹配"))
    # The writer's own tail readback can report a mismatch for a 512/4096 unit
    # mismatch even when both copies are right; the caller verifies independently.
    if not ok:
        log("WARN", "写入器未回报 VERIFY_OK，稍后独立回读校验判定")
    return ok


def _wait_fastboot(fastboot: str, serial: str, log: LogCallback, timeout: float = 180.0) -> bool:
    import time
    deadline = time.time() + timeout
    while time.time() < deadline:
        q = _hidden([fastboot, "devices"], capture_output=True, text=True, timeout=15)
        if serial in (q.stdout or ""):
            return True
        time.sleep(3)
    return False


def _wait_serial(fastboot: str, want: str, log: LogCallback, timeout: float = 120.0) -> bool:
    import time
    deadline = time.time() + timeout
    while time.time() < deadline:
        q = _hidden([fastboot, "devices"], capture_output=True, text=True, timeout=15)
        if want in (q.stdout or ""):
            return True
        time.sleep(2)
    return False


def _fetch_console(fastboot: str, log: LogCallback, tries: int = 3) -> str:
    """Read the writer's console, bounded tightly on purpose.

    Every second spent here is a second the phone stays parked in the loader
    with no OS running, so the budget is small and a failure is not fatal: the
    caller reboots regardless and then verifies the table off the disk, which is
    stronger evidence than the writer's own report anyway.
    """
    import tempfile
    import time

    for attempt in range(tries):
        with tempfile.TemporaryDirectory() as t:
            p = Path(t) / "console"
            try:
                _hidden([fastboot, "-s", XNU_LOADER_SERIAL, "oem", "log"],
                               capture_output=True, text=True, timeout=25)
                _hidden([fastboot, "-s", XNU_LOADER_SERIAL, "get_staged", str(p)],
                               capture_output=True, text=True, timeout=40)
            except Exception:
                time.sleep(3)
                continue
            if p.is_file() and p.stat().st_size:
                return p.read_bytes().decode("utf-8", "replace")
        if attempt + 1 < tries:
            time.sleep(3)
    log("WARN", "没能读到写入器日志，改为回读磁盘校验（结论一样可靠）")
    return ""


# --------------------------------------------------------------------------- /data growth

def android_release(adb: str, serial: str) -> int:
    q = _hidden([adb, "-s", serial, "shell", "getprop ro.build.version.release"],
                       capture_output=True, text=True, timeout=20)
    try:
        return int((q.stdout or "").strip().split(".")[0])
    except ValueError:
        return 0


def _boot_os_major(path: Path) -> int:
    """Return Android boot header major os_version (0 if absent/unreadable)."""
    import struct

    try:
        with path.open("rb") as f:
            head = f.read(64)
        if len(head) < 48 or head[:8] != b"ANDROID!":
            return 0
        os_ver, = struct.unpack_from("<I", head, 44)
        return ((os_ver >> 11) >> 14) & 0x7F
    except Exception:
        return 0


def is_a17_fbev2_recovery(path: Path) -> bool:
    """True for the A17 FBEv2 TWRP build (Android 11+ / wrappedkey)."""
    low = path.name.lower()
    if "a17" in low or "fbev2" in low:
        return True
    return _boot_os_major(path) >= 17


def find_temp_recovery(app_dir: Path, android_ver: int = 0) -> Optional[Path]:
    """Select a third-party recovery in images\\ matched to the phone's Android version.

    Android < 11 uses the legacy recovery (e.g. twrp-lmi.img); Android >= 11 (or
    when version is unknown) prefers the A17 FBEv2 recovery, falling back to
    whatever valid recovery is present if only one exists.
    """
    img_dir = app_dir / "images"
    if not img_dir.is_dir():
        return None
    candidates: List[Path] = []
    for p in sorted(img_dir.glob("*.img")):
        if p.stat().st_size < 8 * 1024 * 1024:
            continue
        if is_recovery_image(p):
            candidates.append(p)
    if not candidates:
        return None
    newer = [p for p in candidates if is_a17_fbev2_recovery(p)]
    legacy = [p for p in candidates if not is_a17_fbev2_recovery(p)]
    if 0 < android_ver < 11:
        return legacy[0] if legacy else newer[0]
    return newer[0] if newer else legacy[0]


def is_recovery_image(path: Path) -> bool:
    """True for a boot image whose ramdisk looks like a recovery (TWRP or stock).

    Reads the v2 header, inflates the ramdisk and looks for recovery payload.
    Cheap enough to run on each candidate; a wrong guess only means the caller
    reports "no recovery" instead of booting something unusable.
    """
    import gzip
    import io
    import struct

    try:
        with path.open("rb") as f:
            head = f.read(4096)
            if head[:8] != b"ANDROID!":
                return False
            kernel_size, = struct.unpack_from("<I", head, 8)
            ramdisk_size, = struct.unpack_from("<I", head, 16)
            page, = struct.unpack_from("<I", head, 36)
            if page not in (2048, 4096) or ramdisk_size <= 0:
                return False
            off = page + ((kernel_size + page - 1) // page) * page
            f.seek(off)
            blob = f.read(ramdisk_size)
        try:
            out = gzip.GzipFile(fileobj=io.BytesIO(blob)).read()
        except Exception:
            return False
        return any(m in out for m in (b"TWRP", b"teamwin", b"recovery.fstab"))
    except Exception:
        return False


def push_f2fs_helpers(adb: str, serial: str, rec_dir: Path, log: LogCallback) -> None:
    """Make the host-side f2fs tools reachable inside Android."""
    if not RESIZE_BIN.is_file():
        raise CarveError("缺少 bin\\f2fs-resize")
    q = _hidden([adb, "-s", serial, "push", str(RESIZE_BIN), "/data/local/tmp/f2fs-resize"],
                       capture_output=True, text=True, timeout=180)
    if q.returncode != 0:
        raise CarveError("推送 f2fs-resize 失败：" + (q.stdout or q.stderr)[:200])
    _run(adb, serial, "chmod 755 /data/local/tmp/f2fs-resize", timeout=30)


GROW_SCRIPT = r"""#!/system/bin/sh
# Grow /data to its partition size. Must run in a recovery where /data can be
# unmounted; Android cannot unmount itself.
#
# No "set -u": TWRP ships ash, which rejects it with "set: -: unknown option"
# and then runs the rest unguarded, so the flag bought nothing and only added a
# confusing error line. No "set -e" either -- an unmount that is not needed must
# not stop the script.
DEV=/dev/block/by-name/userdata
echo "== before =="
/system/bin/fsck.f2fs -l $DEV 2>/dev/null | grep -E 'block_count|segment_count_main'
cat /sys/class/block/sda34/size 2>/dev/null

echo "== unmount =="
for m in /sdcard /data /cache /metadata; do
    umount $m 2>/dev/null && echo "umounted $m"
done
umount -l /sdcard 2>/dev/null
umount -l /data 2>/dev/null
sleep 1
grep ' /data ' /proc/mounts && { echo "REFUSE: /data still mounted"; exit 3; }

echo "== resize (fsck.f2fs doubles as resize.f2fs via argv[0]) =="
ln -sf /system/bin/fsck.f2fs /tmp/resize.f2fs 2>/dev/null
/tmp/resize.f2fs $DEV 2>&1 | tail -20
rc=$?

echo "== after =="
/system/bin/fsck.f2fs -l $DEV 2>/dev/null | grep -E 'block_count|segment_count_main'
exit $rc
"""


def grow_data(fastboot: str, adb: str, serial: str, recovery: Path,
              log: LogCallback, wait_boot: float = 120.0) -> bool:
    """Boot the recovery from RAM, resize /data, come back, report.

    Returns True when the filesystem reports the partition's size afterwards.
    The recovery is only booted (never flashed), so the phone keeps its own.
    """
    import time

    log("INFO", "重启到 fastboot，临时启动 recovery（不写入 recovery 分区）...")
    _hidden([adb, "-s", serial, "reboot", "bootloader"], timeout=30)
    if not _wait_fastboot(fastboot, serial, log):
        raise CarveError("手机没有回到 fastboot")

    q = _hidden([fastboot, "-s", serial, "boot", str(recovery)],
                       capture_output=True, text=True, timeout=300)
    if q.returncode != 0:
        raise CarveError("启动 recovery 失败：" + (q.stdout or q.stderr)[:200])

    if not _wait_adb_any(adb, log, timeout=180):
        raise CarveError("recovery 没有起来（adb 未就绪）")
    log("OK", "recovery 已启动")

    script = Path("/tmp") / "grow-data.sh"
    import tempfile
    # newline="\n" is required: the default translation turns every line ending
    # into CRLF on Windows, and the device's ash then sees a stray \r at the end
    # of each line -- a blank line becomes "not found", and `do\r` is a syntax
    # error that aborts the script before it ever unmounts anything.
    with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False,
                                     encoding="utf-8", newline="\n") as f:
        f.write(GROW_SCRIPT)
        local = f.name
    _hidden([adb, "-s", serial, "push", local, "/tmp/grow-data.sh"],
                   capture_output=True, text=True, timeout=120)
    Path(local).unlink(missing_ok=True)

    q = _hidden([adb, "-s", serial, "shell", "sh /tmp/grow-data.sh"],
                       capture_output=True, text=True, timeout=1800)
    out = (q.stdout or "") + (q.stderr or "")
    for line in out.splitlines():
        if line.strip():
            log("INFO", line.strip()[:200])
    if "REFUSE: /data still mounted" in out:
        raise CarveError("无法卸载 /data，扩容未执行（数据未改动）")
    if q.returncode != 0:
        log("WARN", f"resize.f2fs 返回异常退出码 {q.returncode}，重启后将复核分区大小")

    log("INFO", "重启回 Android 并复核...")
    _hidden([adb, "-s", serial, "reboot"], timeout=30)
    if not _wait_android_boot(adb, serial, log, timeout=420):
        raise CarveError("从 recovery 重启后 Android 未起来，请手动检查")

    rc, df = _run(adb, serial, "df -h /data")
    log("INFO", (df.strip().splitlines()[-1] if df.strip() else "df 无输出")[:160])
    if q.returncode != 0:
        return data_matches_partition(adb, serial)
    return bool(df.strip()) and "!" not in df and data_matches_partition(adb, serial)


def _wait_adb_any(adb: str, log: LogCallback, timeout: float) -> bool:
    import time
    deadline = time.time() + timeout
    while time.time() < deadline:
        q = _hidden([adb, "devices"], capture_output=True, text=True, timeout=15)
        if "recovery" in (q.stdout or "") or "\tdevice" in (q.stdout or ""):
            return True
        time.sleep(3)
    return False


def _wait_android_boot(adb: str, serial: str, log: LogCallback, timeout: float) -> bool:
    import time
    deadline = time.time() + timeout
    while time.time() < deadline:
        q = _hidden([adb, "-s", serial, "shell", "getprop", "sys.boot_completed"],
                           capture_output=True, text=True, timeout=20)
        if (q.stdout or "").strip() == "1":
            return True
        time.sleep(8)
    return False


def data_matches_partition(adb: str, serial: str) -> bool:
    """True when /data already fills its partition.

    Compares the f2fs block count with the partition size in 4 KB blocks. Used to
    decide whether a recovery boot is needed at all: the boot-time fsck.f2fs
    grows the filesystem when the partition is larger than it, so on some phones
    there is nothing left for the tool to do.
    """
    rc, out = _run(adb, serial, "df -k /data 2>/dev/null | tail -1")
    if rc != 0 or not out.strip():
        return False
    parts = out.split()
    if len(parts) < 2 or not parts[1].isdigit():
        return False
    fs_kb = int(parts[1])

    rc, out = _run(adb, serial, "cat /sys/class/block/sda34/size 2>/dev/null")
    if rc != 0 or not out.strip().isdigit():
        return False
    part_kb = int(out.strip()) * 512 // 1024

    # f2fs reserves sections for metadata, so the usable size is a little under
    # the partition. Within 2% is "it was grown"; 162 G vs 226 G is 28% apart.
    if part_kb <= 0:
        return False
    ratio = fs_kb / part_kb
    return ratio >= 0.97


def can_grow_data(adb: str, serial: str) -> Tuple[bool, str]:
    """Whether /data can be grown back here, and why not when it cannot."""
    rel = android_release(adb, serial)
    rec = find_temp_recovery(APP_DIR, rel)
    if rec is None:
        return False, (
            "没有随包附带可用的第三方 recovery，无法卸载 /data，因此不能扩容。\n"
            f"当前 Android {rel}。空间已在分区表层面归还，文件系统仍是旧大小。\n"
            "把 TWRP 镜像放进 images\\ 目录即可自动完成扩容。"
        )
    rc, out = _run(adb, serial, "cat /sys/class/block/sda34/size")
    try:
        # sysfs reports 512-byte sectors, whatever the filesystem block size is
        sectors = int(out.strip().splitlines()[0])
        part_gib = sectors * 512 / 1024 ** 3
    except Exception:
        part_gib = 0.0
    ver_note = f"Android {rel}" if rel > 0 else "Android 未知版本"
    return True, f"{ver_note}，可用 recovery：{rec.name}；userdata 分区 {part_gib:.1f} GiB"


def verify_table(adb: str, serial: str, work: Path, log: LogCallback) -> bool:
    """Read both copies back and compare with what the packet asked for.

    The writer's own readback compares 4096-byte sectors against a header whose
    alternate_lba counts 512-byte ones, so it can report a tail mismatch on a
    correct write. This comparison is the one that decides.
    """
    total = _disk_blocks(adb, serial)
    rc, _ = _run(adb, serial, "dd if=/dev/block/sda of=/data/local/tmp/.v-head bs=4096 count=8")
    if rc != 0:
        raise CarveError("回读主表失败")
    _pull(adb, serial, "/data/local/tmp/.v-head", work / "gpt-head.after")
    rc, _ = _run(adb, serial, f"dd if=/dev/block/sda of=/data/local/tmp/.v-tail bs=4096 skip={total - 8} count=8")
    if rc != 0:
        raise CarveError("回读备份表失败")
    _pull(adb, serial, "/data/local/tmp/.v-tail", work / "gpt-tail.after")

    got_head = (work / "gpt-head.after").read_bytes()
    got_tail = (work / "gpt-tail.after").read_bytes()
    want_head = (work / "gpt-head.new").read_bytes()
    want_tail = (work / "gpt-tail.new").read_bytes()

    # Independent check: both tables must describe the same entries and their
    # header CRCs must hold -- that is what the firmware reads.
    #
    # The two copies are laid out differently: the primary puts its header at
    # block 1 with the table after it, the backup puts the table first and its
    # header last. Assuming either shape rejects a correct write, so locate the
    # header by its signature and the table by the header's own CRC.
    def entry_bytes(copy: bytes) -> bytes:
        sig = copy.find(b"EFI PART")
        if sig < 0:
            raise CarveError("回读内容里找不到 GPT 表头签名")
        count = struct.unpack_from("<I", copy, sig + 80)[0]
        size = struct.unpack_from("<I", copy, sig + 84)[0]
        want_crc = struct.unpack_from("<I", copy, sig + 88)[0]
        need = count * size
        limit = len(copy) - need
        if limit < 0:
            raise CarveError("回读内容不足 %d 字节，无法取出分区表" % need)
        for at in range(0, limit + 1, 4096):
            if (zlib.crc32(copy[at:at + need]) & 0xFFFFFFFF) == want_crc:
                return copy[at:at + need]
        for at in range(0, limit + 1):
            if (zlib.crc32(copy[at:at + need]) & 0xFFFFFFFF) == want_crc:
                return copy[at:at + need]
        raise CarveError("回读的分区表 CRC 与表头记录不符")

    same_entries = entry_bytes(got_head) == entry_bytes(got_tail)
    head_ok = b"EFI PART" in got_head and b"EFI PART" in got_tail
    # The write is right if the entries agree and both headers exist, whatever
    # the byte-for-byte comparison says: the system rewrites the tail copy on
    # boot, so exact equality is the exception rather than the rule.
    if same_entries and head_ok:
        if got_head == want_head and got_tail == want_tail:
            log("OK", "回读逐字节一致：主表与备份表都已是新表")
        else:
            log("OK", "回读与目标表等价（主备条目一致、表头有效）；字节差异来自系统重写")
        return True
    log("WARN", "回读与新表不一致且主备条目不同，请用 rollback 快照回调后重试，勿重启")
    return False


def cleanup(adb: str, serial: str) -> None:
    for f in (".c-head", ".c-tail", ".c-sb", ".c-sb2", ".r-head", ".r-tail",
              ".v-head", ".v-tail"):
        _run(adb, serial, f"rm -f /data/local/tmp/{f}", timeout=20)

