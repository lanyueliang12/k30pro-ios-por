"""Device detection, live command streaming, backup, and K30 Pro flashing workflows."""

from __future__ import annotations

import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import threading
import time
import zlib
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Callable, Dict, List, Optional, Tuple

from core.tool_paths import (
    APP_DIR,
    BACKUPS_DIR,
    LOGS_DIR,
    MODE_REQUIREMENTS,
    SCREENSHOTS_DIR,
    PathManager,
    format_size,
)

try:
    from PIL import Image
except ImportError:  # pragma: no cover - Pillow is optional at runtime
    Image = None  # type: ignore[assignment]

LogCallback = Callable[[str, str], None]
ProgressCallback = Callable[[int, str], None]

XNU_LOADER_SERIAL = "xnuloader"
# iOS gadget USB identities that are not adb/fastboot (2026-12-17):
USB_CONSOLE_VID = 0x1209
USB_CONSOLE_PID = 0x0001   # CDC-ACM console alone (usbfinal3 / usb=5)
USB_MTP_PID = 0x0003       # composite CDC-ACM (MI 00) + MTP (MI 02), "K30 Pro (iOS)"
USB_IOS_MODES = ("usb_console", "usb_mtp")
CREATE_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)

# Temporary RAM boots stage everything over fastboot, so they never need root on the
# Android side -- only an unlocked bootloader (checked once in stock fastboot).
RAM_TEMP_MODES = ("ram_pure", "ram_fast")

# The plain K30 Pro reports ro.product.device = lmi, the Zoom Edition = lmipro; stock
# fastboot answers "lmi" for both, so both names have to be accepted.
SUPPORTED_CODENAMES = ("lmi", "lmipro")
CODENAME_TEXT = "Redmi K30 Pro / K30 Pro 变焦版 (lmi / lmipro)"


class FlashCancelled(RuntimeError):
    """Raised when the user cancels a running device operation."""


class CommandError(RuntimeError):
    """Raised when an adb or fastboot subprocess returns a non-zero exit code."""


class SessionLogger:
    """Thread-safe dual logger emitting lines to both GUI callbacks and a session log file."""

    def __init__(
        self,
        log_dir: Path = LOGS_DIR,
        ui_callback: Optional[LogCallback] = None,
    ) -> None:
        self.log_dir = Path(log_dir)
        self.log_dir.mkdir(parents=True, exist_ok=True)
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        self.log_file = self.log_dir / f"flasher_{stamp}.log"
        self.ui_callback = ui_callback
        self._lock = threading.Lock()
        self._history: List[str] = []

    def log(self, level: str, message: str) -> None:
        """Append a timestamped log line and forward it to the UI callback."""
        ts = datetime.now().strftime("%H:%M:%S")
        line = f"[{ts}] [{level:<4}] {message}"
        with self._lock:
            self._history.append(line)
            if len(self._history) > 10_000:
                self._history = self._history[-8_000:]
            try:
                with self.log_file.open("a", encoding="utf-8") as fh:
                    fh.write(line + "\n")
            except OSError:
                pass
        if self.ui_callback is not None:
            self.ui_callback(level, message)

    def export_to(self, dest: Path) -> Path:
        """Write current in-memory log history to a user-chosen file path."""
        with self._lock:
            content = "\n".join(self._history) + ("\n" if self._history else "")
        dest = Path(dest)
        dest.write_text(content, encoding="utf-8")
        return dest

    def record_run(self, kind: str, result: str, detail: str = "") -> None:
        """Append one line to history.jsonl so a later session can tell what was done here."""
        entry = {
            "at": datetime.now().isoformat(timespec="seconds"),
            "log": self.log_file.name,
            "kind": kind,
            "result": result,
            "detail": detail[:500],
        }
        try:
            with (self.log_dir / "history.jsonl").open("a", encoding="utf-8") as fh:
                fh.write(json.dumps(entry, ensure_ascii=False) + "\n")
        except OSError:
            pass


@dataclass
class DeviceSnapshot:
    """Point-in-time summary of connected ADB / Fastboot / XNU Loader devices."""

    mode: str = "disconnected"  # disconnected | android | fastboot | xnuloader | multi
    serial: str = ""
    adb_devices: List[Tuple[str, str]] = field(default_factory=list)
    fastboot_devices: List[Tuple[str, str]] = field(default_factory=list)
    product: str = ""
    unlocked: str = ""
    android_version: str = ""
    has_root: Optional[bool] = None
    has_darwin: Optional[bool] = None
    usb_console_port: str = ""   # present COM port of VID 1209:PID 0001
    usb_mtp_port: str = ""       # present COM port of VID 1209:PID 0003 (composite MTP + console)
    summary_text: str = "未检测到设备"


@dataclass
class CheckItem:
    """One line of the pre-flash self check."""

    name: str
    state: str          # ok | warn | fail | skip
    detail: str = ""


def _run_quick(cmd: List[str], timeout: float = 8.0) -> Tuple[int, str]:
    """Run a short non-streaming command silently without spawning a console window."""
    try:
        proc = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
            creationflags=CREATE_NO_WINDOW,
        )
        return proc.returncode, (proc.stdout or "").strip()
    except (OSError, subprocess.TimeoutExpired) as exc:
        return -1, str(exc)


def parse_adb_devices(output: str) -> List[Tuple[str, str]]:
    """Parse `adb devices` stdout into (serial, state) pairs."""
    devices: List[Tuple[str, str]] = []
    for raw in output.splitlines():
        line = raw.strip()
        if not line or line.startswith("List of devices") or line.startswith("* "):
            continue
        parts = line.split()
        if len(parts) >= 2:
            devices.append((parts[0], parts[1]))
    return devices


def parse_fastboot_devices(output: str) -> List[Tuple[str, str]]:
    """Parse `fastboot devices` stdout into (serial, state) pairs."""
    devices: List[Tuple[str, str]] = []
    for raw in output.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) >= 2:
            devices.append((parts[0], parts[1]))
    return devices


def _present_serial_ports() -> List[object]:
    """Present Windows COM ports via pyserial (optional; empty on failure)."""
    try:
        from serial.tools import list_ports
    except Exception:
        return []
    try:
        return list(list_ports.comports())
    except Exception:
        return []


def _probe_usb_ios_ports() -> Dict[str, str]:
    """COM ports of the iOS USB gadget modes that are present right now.

    Two identities:
      * 1209:0001  CDC-ACM console alone  -> {"console": "COM7"}
      * 1209:0003  composite CDC-ACM + MTP -> {"mtp": "COM10"} (MTP side is "K30 Pro (iOS)")

    pyserial's list_ports only reports ports present now (the Enum\\USB registry key
    outlives an unplugged device), and PortInfo carries vid/pid on Windows.
    """
    found: Dict[str, str] = {}
    for p in _present_serial_ports():
        vid = getattr(p, "vid", None)
        pid = getattr(p, "pid", None)
        hwid = (getattr(p, "hwid", "") or "").upper()
        device = getattr(p, "device", "") or ""
        if not device:
            continue
        if (vid == USB_CONSOLE_VID and pid == USB_CONSOLE_PID) or "VID:PID=1209:0001" in hwid:
            found.setdefault("console", device)
        elif (vid == USB_CONSOLE_VID and pid == USB_MTP_PID) or "VID:PID=1209:0003" in hwid:
            found.setdefault("mtp", device)
    return found


def probe_devices(paths: PathManager, deep_android: bool = False, probe_root: bool = True) -> DeviceSnapshot:
    """Poll adb and fastboot device lists non-intrusively."""
    snap = DeviceSnapshot()
    adb = paths.resolve("adb")
    fastboot = paths.resolve("fastboot")

    if adb.exists and adb.path:
        rc, out = _run_quick([str(adb.path), "devices"], timeout=5.0)
        if rc == 0:
            snap.adb_devices = parse_adb_devices(out)

    if fastboot.exists and fastboot.path:
        rc, out = _run_quick([str(fastboot.path), "devices"], timeout=5.0)
        if rc == 0:
            snap.fastboot_devices = parse_fastboot_devices(out)

    xnu = [d for d in snap.fastboot_devices if d[0].lower() == XNU_LOADER_SERIAL]
    fb_other = [d for d in snap.fastboot_devices if d[0].lower() != XNU_LOADER_SERIAL]
    adb_online = [d for d in snap.adb_devices if d[1] == "device"]

    usb_ports = _probe_usb_ios_ports()
    snap.usb_console_port = usb_ports.get("console", "")
    snap.usb_mtp_port = usb_ports.get("mtp", "")

    if xnu:
        snap.mode = "xnuloader"
        snap.serial = xnu[0][0]
        snap.summary_text = f"XNU Loader 已就绪 ({snap.serial})"
    elif fb_other:
        snap.mode = "fastboot"
        snap.serial = fb_other[0][0]
        snap.summary_text = f"Fastboot 模式 ({snap.serial})"
    elif adb_online:
        snap.mode = "android"
        snap.serial = adb_online[0][0]
        snap.summary_text = f"Android ADB 已连接 ({snap.serial})"
        if deep_android and adb.path:
            _, prod = _run_quick([str(adb.path), "-s", snap.serial, "shell", "getprop", "ro.product.device"])
            _, ver = _run_quick([str(adb.path), "-s", snap.serial, "shell", "getprop", "ro.build.version.release"])
            snap.product = prod.strip()
            snap.android_version = ver.strip()
            if probe_root:
                rc_su, out_su = _run_quick([str(adb.path), "-s", snap.serial, "shell", "su", "-c", "id"])
                rc_dw, out_dw = _run_quick(
                    [str(adb.path), "-s", snap.serial, "shell", "su", "-c", "ls -l /dev/block/by-name/darwin"]
                )
                snap.has_root = rc_su == 0 and "uid=0" in out_su
                snap.has_darwin = rc_dw == 0 and "darwin" in out_dw
    elif snap.adb_devices:
        serial, state = snap.adb_devices[0]
        snap.mode = "android_auth"
        snap.serial = serial
        snap.summary_text = f"ADB 未授权/离线 ({serial}: {state})"
    elif snap.usb_mtp_port:
        snap.mode = "usb_mtp"
        snap.summary_text = f"iOS 运行中 · USB 串口 + MTP（{snap.usb_mtp_port}）"
    elif snap.usb_console_port:
        snap.mode = "usb_console"
        snap.summary_text = f"iOS 运行中 · USB 串口 Console（{snap.usb_console_port}）"
    else:
        snap.mode = "disconnected"
        snap.summary_text = "未检测到设备（请开启 USB 调试或进入 Fastboot）"

    return snap


def _percent_in(text: str) -> Optional[int]:
    """Percentage out of a fastboot progress line, if it has one."""
    m = re.search(r"(\d{1,3})\s*%", text)
    if not m:
        return None
    value = int(m.group(1))
    return value if 0 <= value <= 100 else None


def stream_subprocess(
    cmd: List[str],
    logger: SessionLogger,
    cancel_event: Optional[threading.Event] = None,
    timeout: float = 600.0,
    tag: str = "CMD",
    progress: Optional[Callable[[int], None]] = None,
) -> Tuple[int, str]:
    """Execute a subprocess while streaming stdout/stderr lines and \\r progress live."""
    pretty_cmd = " ".join(f'"{c}"' if " " in c else c for c in cmd)
    logger.log("CMD", f"[{tag}] $ {pretty_cmd}")
    t0 = time.monotonic()

    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        bufsize=0,
        creationflags=CREATE_NO_WINDOW,
    )

    lines_collected: List[str] = []
    timed_out = threading.Event()
    cancelled = threading.Event()

    def _watchdog() -> None:
        while proc.poll() is None:
            if cancel_event is not None and cancel_event.is_set():
                cancelled.set()
                try:
                    proc.terminate()
                except OSError:
                    pass
                time.sleep(1.0)
                if proc.poll() is None:
                    try:
                        proc.kill()
                    except OSError:
                        pass
                return
            if time.monotonic() - t0 > timeout:
                timed_out.set()
                try:
                    proc.kill()
                except OSError:
                    pass
                return
            time.sleep(0.25)

    watcher = threading.Thread(target=_watchdog, daemon=True)
    watcher.start()

    buf = bytearray()
    last_cr_emit = 0.0
    split_cr_text: Optional[str] = None

    def emit_prog(raw: str) -> None:
        """Forward a raw fastboot progress fragment, throttled to 0.4 s.

        Bare percentage fragments are dropped: the caller shows bytes and a live rate
        instead, and a lone "  45% " line next to them is noise. Anything with content
        (a file name, a size, a message) still goes through.
        """
        nonlocal last_cr_emit
        if re.fullmatch(r"\s*\d{1,3}\s*%\s*", raw):
            return
        now = time.monotonic()
        if now - last_cr_emit >= 0.4 or "100%" in raw:
            last_cr_emit = now
            logger.log("PROG", raw)

    assert proc.stdout is not None
    try:
        while True:
            chunk = proc.stdout.read(256)
            if not chunk:
                break
            idx = 0
            n = len(chunk)
            if split_cr_text is not None:
                if chunk[0] == 10:
                    lines_collected.append(split_cr_text)
                    logger.log("DEV", split_cr_text)
                    idx = 1
                else:
                    now = time.monotonic()
                    if now - last_cr_emit >= 0.4 or "100%" in split_cr_text:
                        last_cr_emit = now
                        logger.log("PROG", split_cr_text)
                split_cr_text = None

            while idx < n:
                byte_val = chunk[idx]
                if byte_val == 10:  # \n
                    text = bytes(buf).decode("utf-8", errors="replace").strip()
                    buf.clear()
                    if text:
                        lines_collected.append(text)
                        logger.log("DEV", text)
                elif byte_val == 13:  # \r
                    text = bytes(buf).decode("utf-8", errors="replace").strip()
                    buf.clear()
                    if text:
                        if progress is not None:
                            pct = _percent_in(text)
                            if pct is not None:
                                progress(pct)
                        if idx + 1 < n:
                            if chunk[idx + 1] == 10:
                                lines_collected.append(text)
                                logger.log("DEV", text)
                                idx += 1
                            else:
                                now = time.monotonic()
                                if now - last_cr_emit >= 0.4 or "100%" in text:
                                    last_cr_emit = now
                                    logger.log("PROG", text)
                        elif n == 256:
                            split_cr_text = text
                        else:
                            now = time.monotonic()
                            if now - last_cr_emit >= 0.4 or "100%" in text:
                                last_cr_emit = now
                                logger.log("PROG", text)
                else:
                    buf.append(byte_val)
                idx += 1

        if split_cr_text is not None:
            lines_collected.append(split_cr_text)
            logger.log("DEV", split_cr_text)
        tail = bytes(buf).decode("utf-8", errors="replace").strip()
        if tail:
            lines_collected.append(tail)
            logger.log("DEV", tail)
    finally:
        try:
            if proc.stdout is not None:
                proc.stdout.close()
        except OSError:
            pass
        proc.wait()
        watcher.join(timeout=1.0)

    dt = time.monotonic() - t0
    joined = "\n".join(lines_collected)

    if cancelled.is_set():
        logger.log("WARN", f"[{tag}] 操作已被用户中止（耗时 {dt:.1f}s）")
        raise FlashCancelled("操作已取消")
    if timed_out.is_set():
        logger.log("ERR", f"[{tag}] 命令超时 ({timeout:.0f}s)")
        raise CommandError(f"命令执行超时（{timeout:.0f}s）: {pretty_cmd}")
    if proc.returncode != 0:
        logger.log("ERR", f"[{tag}] 失败退出码 {proc.returncode}（耗时 {dt:.1f}s）")
        raise CommandError(f"命令失败 (code={proc.returncode}): {joined or pretty_cmd}")

    logger.log("OK", f"[{tag}] 完成（耗时 {dt:.1f}s）")
    return proc.returncode, joined


def wait_until(
    predicate: Callable[[], Optional[str]],
    timeout: float,
    description: str,
    logger: SessionLogger,
    cancel_event: Optional[threading.Event] = None,
    poll_interval: float = 0.7,
) -> str:
    """Wait until predicate() returns a non-empty string or raise on timeout/cancel."""
    logger.log("INFO", f"正在等待：{description}（最长 {int(timeout)}s）...")
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if cancel_event is not None and cancel_event.is_set():
            raise FlashCancelled("操作已取消")
        result = predicate()
        if result:
            return result
        time.sleep(poll_interval)
    raise CommandError(f"等待超时：{description}")


def bgrx_to_png(raw: bytes, width: int, height: int, pitch: int, out_png: Path) -> Tuple[int, int]:
    """Decode raw loader BGRX framebuffer bytes into a standard RGB PNG file."""
    expected_min = height * pitch
    if width <= 0 or height <= 0 or pitch < width * 4 or len(raw) < expected_min:
        raise ValueError(
            f"帧缓冲尺寸不匹配：width={width}, height={height}, pitch={pitch}, len={len(raw)}"
        )

    out_png = Path(out_png)
    out_png.parent.mkdir(parents=True, exist_ok=True)

    if Image is not None:
        rgb_buf = bytearray(width * height * 3)
        row_bytes = width * 4
        dst_off = 0
        for y in range(height):
            src_off = y * pitch
            row = raw[src_off : src_off + row_bytes]
            for x in range(0, row_bytes, 4):
                rgb_buf[dst_off] = row[x + 2]
                rgb_buf[dst_off + 1] = row[x + 1]
                rgb_buf[dst_off + 2] = row[x]
                dst_off += 3
        img = Image.frombytes("RGB", (width, height), bytes(rgb_buf))
        img.save(out_png, format="PNG")
        return width, height

    # Pure stdlib PNG fallback when Pillow is absent.
    rows = []
    row_bytes = width * 4
    for y in range(height):
        src_off = y * pitch
        src = raw[src_off : src_off + row_bytes]
        line = bytearray(1 + width * 3)
        line[0] = 0
        for x in range(width):
            dst = 1 + x * 3
            line[dst] = src[x * 4 + 2]
            line[dst + 1] = src[x * 4 + 1]
            line[dst + 2] = src[x * 4]
        rows.append(bytes(line))

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    idat = zlib.compress(b"".join(rows), 6)

    def _chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    png_bytes = b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", idat) + _chunk(b"IEND", b"")
    out_png.write_bytes(png_bytes)
    return width, height


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            block = fh.read(1024 * 1024)
            if not block:
                break
            h.update(block)
    return h.hexdigest()


class FlasherWorkflows:
    """High-level safe flashing, backup, and live iOS debugging operations for K30 Pro (lmi)."""

    def __init__(self, paths: PathManager, logger: SessionLogger) -> None:
        self.paths = paths
        self.logger = logger

    def _require_assets(self, mode: str) -> Dict[str, Path]:
        ok, errors, resolved = self.paths.validate_mode(mode)
        if not ok:
            hint = ""
            # The stock images are not shipped any more: they were one phone's
            # firmware, and restoring another phone from them is how a restore
            # turns into a brick. Say what to do, not just what is missing.
            if mode == "restore_stock" and getattr(resolved.get("stock_recovery"), "path", None) is None:
                hint = (
                    "\n原厂镜像要从你自己的手机读，安装包不自带（那是别人的固件，"
                    "刷到你的机器上可能开不了机）。\n"
                    "做法：手机正常开机、连上 USB 调试、授予 root，然后点「高级与维护」里的"
                    "「备份原厂分区」；镜像会存进 backups\\latest，之后就能还原。"
                )
            raise CommandError(
                "资源校验失败：\n" + "\n".join(f"• {e}" for e in errors) + hint
            )
        return {k: v.path for k, v in resolved.items() if v.path is not None}

    def inspect_device(self) -> DeviceSnapshot:
        """Inspect connected device details and print structured report to the live log."""
        snap = probe_devices(self.paths, deep_android=True)
        self.logger.log("INFO", f"设备状态：{snap.summary_text}")
        if snap.mode == "android":
            self.logger.log(
                "INFO",
                f"机型={snap.product or '?'} | Android={snap.android_version or '?'} | "
                f"Root={'有' if snap.has_root else '无'} | darwin分区={'已存在' if snap.has_darwin else '未发现'}",
            )
        elif snap.mode == "fastboot":
            fb = self.paths.resolve("fastboot").path
            if fb:
                _, prod_out = _run_quick([str(fb), "-s", snap.serial, "getvar", "product"])
                _, unl_out = _run_quick([str(fb), "-s", snap.serial, "getvar", "unlocked"])
                _, dw_out = _run_quick([str(fb), "-s", snap.serial, "getvar", "partition-type:darwin"])
                snap.product = prod_out
                snap.unlocked = unl_out
                snap.has_darwin = "partition-type:darwin:" in dw_out and "FAILED" not in dw_out
                self.logger.log(
                    "INFO",
                    f"Fastboot：{prod_out.splitlines()[0] if prod_out else '?'} | "
                    f"{unl_out.splitlines()[0] if unl_out else '?'} | "
                    f"darwin={'存在' if snap.has_darwin else '未知/未分'}",
                )
        elif snap.mode == "xnuloader":
            fb = self.paths.resolve("fastboot").path
            if fb:
                _, scr_out = _run_quick([str(fb), "-s", XNU_LOADER_SERIAL, "getvar", "screen"])
                self.logger.log("INFO", f"XNU Loader 在线：{scr_out.splitlines()[0] if scr_out else 'ready'}")
        elif snap.mode == "usb_mtp":
            self.logger.log("INFO", f"iOS 运行中：USB MTP + 串口 Console（{snap.usb_mtp_port}）——这是 iOS 的文件传输/调试 USB 模式，不是刷机模式。")
        elif snap.mode == "usb_console":
            self.logger.log("INFO", f"iOS 运行中：USB 串口 Console（{snap.usb_console_port}）——这是 iOS 的调试 USB 模式，不是刷机模式。")
        return snap

    def _verify_android_lmi(
        self, adb_exe: Path, serial: str, require_darwin: bool = False, require_root: bool = True
    ) -> bool:
        """Verify connected Android device is lmi and optionally check darwin/root."""
        rc, prod = _run_quick([str(adb_exe), "-s", serial, "shell", "getprop", "ro.product.device"])
        device_codename = prod.strip()
        if rc == 0 and device_codename and device_codename not in SUPPORTED_CODENAMES:
            raise CommandError(
                f"机型不匹配！当前设备为 '{device_codename}'，本工具仅支持 {CODENAME_TEXT}。"
            )

        has_root = False
        has_darwin = False
        if require_root:
            rc_su, out_su = _run_quick([str(adb_exe), "-s", serial, "shell", "su", "-c", "id"])
            has_root = rc_su == 0 and "uid=0" in out_su
            rc_dw, out_dw = _run_quick(
                [str(adb_exe), "-s", serial, "shell", "su", "-c", "ls /dev/block/by-name/darwin"]
            )
            has_darwin = rc_dw == 0 and "darwin" in out_dw and "No such file" not in out_dw
        if not has_darwin:
            # Temporary RAM boot must not touch `su` at all (no root prompt, no gate).
            # The by-name symlink is normally readable as plain shell, so this is the
            # only path a non-rooted phone takes.
            rc_ls, out_ls = _run_quick(
                [str(adb_exe), "-s", serial, "shell", "ls", "/dev/block/by-name/darwin"]
            )
            has_darwin = rc_ls == 0 and "darwin" in out_ls and "No such file" not in out_ls
        if require_root and require_darwin and not has_root:
            # Stop here rather than halfway through an upload: without root nothing below
            # can check the partition, let alone create it.
            raise CommandError(
                "未获得 root 权限，无法检查或划分 darwin 分区。\n"
                "请先在手机上安装 KernelSU 或 Magisk 并授予 root，再重新执行。"
            )
        if require_darwin and not has_darwin:
            if not require_root:
                raise CommandError(
                    "没看到 /dev/block/by-name/darwin 分区（临时模式不查 root，plain shell 的目录列表里也没有它）。\n"
                    "「从 darwin 启动」依赖已划分的 darwin 分区；请确认分区已存在，或改用「临时试用（纯内存）」。"
                )
            raise CommandError(
                "未检测到 /dev/block/by-name/darwin 分区！请先划分 UFS darwin 分区（见「划分 darwin 分区」），"
                "再执行储存长期刷。"
            )
        return has_darwin

    def _verify_stock_fastboot_lmi(self, fb_exe: Path, serial: str) -> None:
        """Check product == lmi and unlocked == yes before any fastboot flash/boot."""
        _, prod = _run_quick([str(fb_exe), "-s", serial, "getvar", "product"])
        m_prod = re.search(r"product:\s*(\S+)", prod)
        if m_prod and m_prod.group(1) not in SUPPORTED_CODENAMES:
            raise CommandError(f"Fastboot 机型校验失败：product={m_prod.group(1)}（要求 {CODENAME_TEXT}）")

        _, unl = _run_quick([str(fb_exe), "-s", serial, "getvar", "unlocked"])
        if "unlocked: no" in unl.lower():
            raise CommandError("设备 Bootloader 未解锁（unlocked: no），请先解锁后再刷机！")
        self.logger.log("OK", "Fastboot 安全校验通过：机型匹配，Bootloader 已解锁")

    def _wait_stock_fastboot(
        self,
        fb_exe: Path,
        cancel_event: Optional[threading.Event],
        timeout: float = 75.0,
    ) -> str:
        def _find() -> Optional[str]:
            rc, out = _run_quick([str(fb_exe), "devices"], timeout=4.0)
            if rc != 0:
                return None
            for serial, state in parse_fastboot_devices(out):
                if serial.lower() != XNU_LOADER_SERIAL and state == "fastboot":
                    return serial
            return None

        return wait_until(_find, timeout, "手机进入 MIUI Fastboot", self.logger, cancel_event)

    def _wait_xnuloader(
        self,
        fb_exe: Path,
        cancel_event: Optional[threading.Event],
        timeout: float = 65.0,
    ) -> str:
        def _find() -> Optional[str]:
            rc, out = _run_quick([str(fb_exe), "devices"], timeout=4.0)
            if rc != 0:
                return None
            for serial, state in parse_fastboot_devices(out):
                if serial.lower() == XNU_LOADER_SERIAL and state == "fastboot":
                    return serial
            return None

        return wait_until(_find, timeout, "XNU Loader (xnuloader) USB 枚举完成", self.logger, cancel_event)

    def _wait_android_adb(
        self,
        adb_exe: Path,
        cancel_event: Optional[threading.Event],
        timeout: float = 160.0,
    ) -> str:
        def _find() -> Optional[str]:
            rc, out = _run_quick([str(adb_exe), "devices"], timeout=4.0)
            if rc != 0:
                return None
            for serial, state in parse_adb_devices(out):
                if state == "device":
                    rc_boot, boot_out = _run_quick(
                        [str(adb_exe), "-s", serial, "shell", "getprop", "sys.boot_completed"],
                        timeout=4.0,
                    )
                    if rc_boot == 0 and boot_out.strip() == "1":
                        return serial
            return None

        return wait_until(_find, timeout, "Android 系统启动完成并上线 ADB", self.logger, cancel_event, poll_interval=2.0)

    def _wait_system_settled(
        self,
        adb_exe: Path,
        serial: str,
        cancel_event: Optional[threading.Event] = None,
        timeout: float = 60.0,
    ) -> None:
        """Give Android a moment after boot_completed before touching block devices.

        `sys.boot_completed=1` means the framework came up, not that it stopped
        starting things. Reading /dev/block right then is what produced the
        intermittent "Permission denied": the same command worked a minute later
        and failed again on the next attempt.

        Waiting for `init.svc.bootanim=stopped` plus a couple of quiet checks is
        the cheap approximation of "the phone has settled".
        """
        started = time.monotonic()
        quiet = 0
        while time.monotonic() - started < timeout:
            if cancel_event is not None and cancel_event.is_set():
                return
            rc, out = _run_quick(
                [str(adb_exe), "-s", serial, "shell",
                 "getprop init.svc.bootanim; getprop sys.boot_completed"],
                timeout=6.0,
            )
            lines = [l.strip() for l in (out or "").splitlines() if l.strip()]
            done = len(lines) >= 2 and lines[0] in ("stopped", "") and lines[1] == "1"
            quiet = quiet + 1 if done else 0
            if quiet >= 2:
                return
            time.sleep(2)

    def _enter_stock_fastboot(
        self,
        adb_exe: Optional[Path],
        fb_exe: Path,
        cancel_event: Optional[threading.Event],
        require_darwin: bool = False,
        require_root: bool = True,
    ) -> str:
        """Return stock MIUI fastboot serial, rebooting from Android ADB if needed."""
        snap = probe_devices(self.paths)
        if snap.mode == "fastboot":
            self._verify_stock_fastboot_lmi(fb_exe, snap.serial)
            return snap.serial
        if snap.mode == "android":
            if adb_exe is None:
                raise CommandError("缺少 adb.exe，无法从 Android 自动重启到 Fastboot。")
            self._verify_android_lmi(
                adb_exe, snap.serial, require_darwin=require_darwin, require_root=require_root
            )
            stream_subprocess(
                [str(adb_exe), "-s", snap.serial, "reboot", "bootloader"],
                self.logger,
                cancel_event,
                timeout=30.0,
                tag="ADB-BOOTLOADER",
            )
            fb_serial = self._wait_stock_fastboot(fb_exe, cancel_event)
            self._verify_stock_fastboot_lmi(fb_exe, fb_serial)
            return fb_serial
        if snap.mode == "xnuloader":
            # The loader cannot write recovery, so the answer is always "bring the phone
            # back to the stock bootloader" -- but say which one, and say whether the
            # loader is even answering: a wedged one enumerates yet fails every command.
            if self._loader_answers(fb_exe):
                raise CommandError(
                    "当前设备在 XNU Loader 里，它不能刷写 recovery 分区。\n"
                    "请按住【音量下 + 电源】约 10 秒重启到小米 Fastboot（应显示为 fastboot 模式的一个设备），再重新执行。"
                )
            raise CommandError(
                "XNU Loader 已无响应：USB 还能看到 xnuloader，但所有命令都失败（no link）。\n"
                "请长按【电源键】约 15 秒强制断电，再开机回到 Android；"
                "若仍进入加载器，请按住【音量下 + 电源】进小米 Fastboot。"
            )
        if snap.mode in USB_IOS_MODES:
            raise CommandError(
                "手机正在运行 iOS（USB 串口/MTP 模式），不是 Fastboot。"
                "请重启到 Xiaomi Fastboot（音量下 + 电源）后再试。"
            )
        raise CommandError("未检测到手机连接，请连接 USB 并进入 Android (开启调试) 或 Fastboot 模式。")

    def _loader_answers(self, fb_exe: Path, timeout: float = 10.0) -> bool:
        """True when the XNU Loader still answers a command (it enumerates even when wedged)."""
        rc, out = _run_quick([str(fb_exe), "-s", XNU_LOADER_SERIAL, "getvar", "product"], timeout=timeout)
        return rc == 0 and "FAILED" not in out.upper() and "no link" not in out.lower()

    def _device_alive(self, fb_exe: Path) -> bool:
        """True while the loader is still listed by `fastboot devices`."""
        rc, out = _run_quick([str(fb_exe), "devices"], timeout=6.0)
        return rc == 0 and XNU_LOADER_SERIAL in out

    def _run_with_heartbeat(
        self,
        cmd: List[str],
        tag: str,
        label: str,
        cancel_event: Optional[threading.Event] = None,
        timeout: float = 360.0,
        interval: float = 5.0,
    ) -> None:
        """Run a blocking loader command and log that it is still alive.

        write-darwin moves a 2.6 GB image from RAM into flash and stays quiet for
        about two and a half minutes; without a heartbeat that is indistinguishable
        from a hang. Same shape as _stage_with_retry's ticker on purpose: five
        seconds, elapsed only, no invented speed or byte counts.
        """
        started = time.monotonic()
        stop_ticker = threading.Event()

        def ticker() -> None:
            while not stop_ticker.wait(interval):
                elapsed = time.monotonic() - started
                self.logger.log("PROG", f"[{tag}] {label}… 已用 {elapsed:.0f}s")

        thread = threading.Thread(target=ticker, daemon=True)
        thread.start()
        try:
            stream_subprocess(
                cmd,
                self.logger,
                cancel_event,
                timeout=timeout,
                tag=tag,
            )
        finally:
            stop_ticker.set()
            thread.join(timeout=1.0)
        elapsed = time.monotonic() - started
        self.logger.log("OK", f"[{tag}] 完成，用时 {elapsed:.1f}s")

    def _stage_with_retry(
        self,
        fb_exe: Path,
        asset: Path,
        tag: str,
        cancel_event: Optional[threading.Event] = None,
        timeout: float = 200.0,
        attempts: int = 3,
        progress_cb: Optional[ProgressCallback] = None,
        span: Optional[Tuple[int, int]] = None,
    ) -> None:
        """Upload a file to the loader, retrying a dropped transfer instead of failing the run.

        `stage` is idempotent (it just re-downloads to the same buffer), so a USB glitch that
        kills one attempt costs the transfer, not the whole flash.

        The log gets a heartbeat every five seconds saying the upload is still running and how
        long it has been going. No speed, no transferred size: the loader does not report
        bytes and a made-up number is worse than none.
        """
        last_log = [0.0]

        def on_pct(pct: int) -> None:
            # Only the bar moves; the log keeps to the fixed heartbeat.
            if progress_cb is not None and span is not None:
                lo, hi = span
                progress_cb(int(lo + (hi - lo) * pct / 100), f"{tag} 上传中")

        for attempt in range(1, attempts + 1):
            if cancel_event is not None and cancel_event.is_set():
                raise FlashCancelled("上传已取消")
            started = time.monotonic()
            stop_ticker = threading.Event()

            def ticker() -> None:
                while not stop_ticker.wait(5.0):
                    elapsed = time.monotonic() - started
                    self.logger.log("PROG", f"[{tag}] 上传中… 已用 {elapsed:.0f}s")

            thread = threading.Thread(target=ticker, daemon=True)
            thread.start()
            try:
                stream_subprocess(
                    [str(fb_exe), "-s", XNU_LOADER_SERIAL, "stage", str(asset)],
                    self.logger,
                    cancel_event,
                    timeout=timeout,
                    tag=tag,
                    progress=on_pct,
                )
                elapsed = time.monotonic() - started
                self.logger.log("OK", f"[{tag}] 上传完成，用时 {elapsed:.1f}s")
                return
            except FlashCancelled:
                raise
            except CommandError as exc:
                last = exc
                self.logger.log("WARN", f"[{tag}] 第 {attempt}/{attempts} 次上传失败：{exc}")
                if not self._device_alive(fb_exe):
                    raise CommandError(
                        "上传中断且设备已从 USB 消失。请检查数据线后重新连接再试。"
                    ) from exc
                if attempt < attempts:
                    self.logger.log("INFO", f"[{tag}] 设备仍在，{attempt + 1}s 后重试上传...")
                    time.sleep(1.0)
            finally:
                stop_ticker.set()
        raise CommandError(f"[{tag}] 连续 {attempts} 次上传失败：{last}")

    def _enter_xnuloader(
        self,
        adb_exe: Optional[Path],
        fb_exe: Path,
        boot_cam_img: Path,
        cancel_event: Optional[threading.Event],
        require_darwin: bool = False,
        require_root: bool = True,
    ) -> str:
        """Ensure device reaches xnuloader (`fastboot -s xnuloader`) via RAM `fastboot boot`."""
        snap = probe_devices(self.paths)
        if snap.mode == "xnuloader":
            if not self._loader_answers(fb_exe):
                raise CommandError(
                    "XNU Loader 已无响应：USB 还能看到 xnuloader，但所有命令都失败（no link）。\n"
                    "请长按【电源键】约 15 秒强制断电，再开机回到 Android。"
                )
            self.logger.log("OK", "设备已处于 XNU Loader，跳过引导步骤")
            return snap.serial

        fb_serial = self._enter_stock_fastboot(
            adb_exe, fb_exe, cancel_event, require_darwin=require_darwin, require_root=require_root
        )
        stream_subprocess(
            [str(fb_exe), "-s", fb_serial, "boot", str(boot_cam_img)],
            self.logger,
            cancel_event,
            timeout=60.0,
            tag="RAM-BOOT-LOADER",
        )
        return self._wait_xnuloader(fb_exe, cancel_event)

    def gpt_snapshot_pre(self, cancel_event: Optional[threading.Event] = None,
                         progress_cb: Optional[ProgressCallback] = None) -> bool:
        """Record the pre-carve partition table before a persistent install.

        Returns True when a usable `pre` snapshot now exists. Never raises for a
        phone that is merely already carved: that case is reported, because the
        caller should still be allowed to continue (it can only cost the user the
        ability to reclaim the space later, not the install itself).
        """
        from core import gpt

        try:
            adb, serial = self._require_android_root()
        except CommandError as exc:
            self.logger.log("WARN", f"跳过 GPT 快照：{exc}")
            return False

        # Never overwrite a good pre snapshot with a worse one. The carve saves
        # one before it cuts; a later install pass runs through here again and
        # would replace it with the already-carved table, which is precisely the
        # one gpt_restore refuses. An existing snapshot that is valid and has no
        # darwin is worth more than anything this call could capture now.
        dest = BACKUPS_DIR / "gpt"
        existing = sorted(dest.glob(f"gpt-{serial}-pre-primary.bin"))
        if existing:
            have = gpt.load(existing[-1])
            if have.ok and have.by_name("darwin") is None:
                self.logger.log(
                    "OK",
                    f"已有一份可用的划分前快照（{existing[-1].name}），保留不覆盖。",
                )
                return True

        try:
            primary, _ = self.gpt_snapshot("pre", cancel_event, progress_cb)
        except (CommandError, gpt.GptError) as exc:
            self.logger.log("WARN", f"GPT 快照失败（不影响本次刷机）：{exc}")
            return False

        table = gpt.load(primary)
        if not table.ok:
            self.logger.log("WARN", "GPT 快照校验未通过，本次不作为还原依据。")
            return False
        if table.by_name("darwin") is not None:
            self.logger.log(
                "WARN",
                "分区表里已经有 darwin：这份 pre 快照不能用于「一键还原」回收空间"
                "（gpt_restore 会拒绝含 darwin 的表）。本次刷机继续。",
            )
            return False
        self.logger.log("OK", "已保存划分前 GPT 快照，日后「一键还原」可据此回收空间。")
        return True

    def carve_darwin(
        self,
        size_gib: int,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> None:
        """Create the port's own partition of `size_gib` off the end of userdata.

        Two facts shape this sequence:

        * Android can never write the whole disk -- baseband_guard refuses every
          userspace write to /dev/block/sda -- so the table goes down through the
          RAM-UEFI writer image, fed a GPTW packet.
        * The filesystem shrink and the table write must share ONE Android
          session: fs_mgr grows userdata back to its partition at every boot.
        """
        from core import carve

        problems = carve.check_prerequisites()
        if problems:
            raise CommandError("划区文件不全：\n" + "\n".join("• " + p for p in problems))

        adb, serial = self._require_android_root()
        snap = probe_devices(self.paths, deep_android=True)
        if snap.has_darwin:
            raise CommandError(
                "手机已经有 iOS 独立分区，不需要再划。若要改大小，需先「一键还原」回收后再划。"
            )

        work = BACKUPS_DIR / "carve"
        work.mkdir(parents=True, exist_ok=True)

        if progress_cb:
            progress_cb(5, "记录划区前分区表（还原依据）...")
        self.gpt_snapshot_pre(cancel_event=cancel_event)

        if progress_cb:
            progress_cb(15, "采集分区表与 f2fs 元数据...")
        carve.collect_metadata(str(adb), serial, work, self.logger.log)

        if progress_cb:
            progress_cb(28, f"预检 {size_gib} GiB 划区方案...")
        plan = carve.plan(size_gib, work, self.logger.log, sys.executable)

        if progress_cb:
            progress_cb(40, f"在线缩容 /data（让出 {size_gib} GiB）...")
        carve.shrink_filesystem(str(adb), serial, plan.resize_blocks, self.logger.log)

        if progress_cb:
            progress_cb(58, "复核缩容后的 f2fs 并重算分区表...")
        carve.capture_after(str(adb), serial, work)
        plan = carve.plan(size_gib, work, self.logger.log, sys.executable)

        if progress_cb:
            progress_cb(70, "通过 UEFI 写入新分区表...")
        fb_exe = self.paths.resolve("fastboot").path
        if fb_exe is None:
            raise CommandError("缺少 fastboot.exe")
        # The UEFI writer runs in RAM and never returns to Android by itself:
        # once it has been started, the phone sits in xnuloader until someone
        # says "reboot". That has to happen on every path out of this block --
        # a refused packet, a failed log fetch, a cancel -- or the phone is left
        # parked in the loader with no OS running. Hence try/finally.
        try:
            wrote = carve.write_table_via_uefi(
                str(fb_exe), str(adb), serial, work, self.logger.log
            )
        finally:
            if progress_cb:
                progress_cb(85, "重启并等待 Android 上线...")
            self._reboot_from_loader(str(fb_exe))

        if progress_cb:
            progress_cb(88, "回读校验分区表...")
        self._wait_android_adb(Path(str(adb)), cancel_event, timeout=300.0)
        adb2, serial2 = self._require_android_root()
        ok = carve.verify_table(str(adb2), serial2, work, self.logger.log)
        carve.cleanup(str(adb2), serial2)
        if not ok:
            raise CommandError(
                "回读校验未通过，请勿重启；用 backups\\gpt 的 rollback 快照回调后重试。"
            )

        after = probe_devices(self.paths, deep_android=True)
        if not after.has_darwin:
            raise CommandError("重启后仍看不到 darwin 分区，请检查分区表。")

        self.logger.log(
            "OK",
            f"已划出 {size_gib} GiB 独立分区（darwin）；Android 数据完好。"
            "现在可以执行「一键刷机」。",
        )
        if progress_cb:
            progress_cb(100, "划区完成")

    def _reboot_from_loader(self, fb: Path) -> None:
        """Leave the UEFI loader and let the phone boot Android.

        Only worth doing when the loader is actually there: fastboot waits a
        minute for a serial that does not exist, and by the time this runs the
        phone may already be back in Android (a second call, or a write that
        rebooted on its own). The presence check costs a few hundred ms.
        """
        try:
            out = subprocess.run([str(fb), "devices"], capture_output=True,
                                 text=True, timeout=15).stdout or ""
        except Exception:
            out = ""
        if XNU_LOADER_SERIAL not in out:
            self.logger.log("INFO", "加载器已不在，无需重启")
            return
        try:
            stream_subprocess(
                [str(fb), "-s", XNU_LOADER_SERIAL, "reboot"],
                self.logger, None, timeout=30.0, tag="LOADER-REBOOT",
            )
        except Exception as exc:
            self.logger.log("WARN", f"从加载器重启的指令没有成功（{exc}），继续等 Android 上线")

    def check_grow_data(self) -> Tuple[bool, str]:
        """Whether /data can be grown back here; the UI shows this before a restore."""
        from core import carve

        adb = self.paths.resolve("adb").path
        if adb is None:
            return False, "缺少 adb.exe"
        snap = probe_devices(self.paths, deep_android=True)
        if snap.mode != "android":
            return False, "需要手机回到 Android 才能判断"
        return carve.can_grow_data(str(adb), snap.serial)

    def _reboot_fastboot_to_android(
        self,
        fb: Path,
        adb: Path,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> str:
        """Take a phone that is in fastboot back into Android and wait for it.

        Returns the adb serial. Raises when Android never comes up, because every
        step that needs it -- backup, snapshot, carve -- would be skipped next.
        """
        serials = []
        rc, out = _run_quick([str(fb), "devices"], timeout=6.0)
        if rc == 0:
            for line in out.splitlines():
                parts = line.split()
                if len(parts) >= 2 and parts[1] == "fastboot":
                    serials.append(parts[0])
        if not serials:
            raise CommandError("手机不在 Fastboot 模式，无法自动重启进 Android。")
        target = serials[0]
        self.logger.log("INFO", f"手机在 Fastboot（{target}），先重启进 Android 再继续...")
        if progress_cb:
            progress_cb(3, "重启进入 Android...")
        _run_quick([str(fb), "-s", target, "reboot"], timeout=20.0)
        # A cold reboot takes a while; the wait itself reports progress.
        return self._wait_android_adb(adb, cancel_event, timeout=300.0)

    def _ensure_android(
        self,
        adb: Path,
        fb: Path,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> str:
        """Return an Android serial, rebooting out of fastboot when needed."""
        snap = probe_devices(self.paths, deep_android=True)
        if snap.mode == "android":
            return snap.serial
        if snap.mode == "fastboot":
            return self._reboot_fastboot_to_android(fb, adb, cancel_event, progress_cb)
        if snap.mode in USB_IOS_MODES:
            raise CommandError(
                "手机正在运行 iOS（USB 串口/MTP 模式），不是 Android。"
                "请重启到 Android（打开 USB 调试）后再试。"
            )
        raise CommandError(
            "手机既不在 Android 也不在 Fastboot。请正常开机进系统并打开 USB 调试后再试。"
        )

    def _wait_root_can_read_blocks(
        self,
        adb: Path,
        serial: str,
        cancel_event: Optional[threading.Event] = None,
        timeout: float = 120.0,
        steady: int = 3,
    ) -> bool:
        """Wait until root reads a partition *repeatedly*, not just once.

        A single successful read is not enough. On this phone the block devices
        become readable a moment before they stay readable: a probe passed, the
        backup started 0.4 s later, and all four partitions came back
        "Permission denied" -- the run stopped with no restore point.

        So the gate is `steady` consecutive successes, each a fresh `su` process,
        which is what the backup does anyway. Anything less and the caller is
        left guessing whether the next call will work.
        """
        started = time.monotonic()
        probe = "/data/local/tmp/.rootprobe.bin"
        streak = 0
        attempts = 0

        def one_probe() -> bool:
            rc, out = _run_quick(
                [str(adb), "-s", serial, "shell", "su", "-c",
                 # adb shell joins its arguments and the device's sh parses them
                 # again, so the compound body must arrive as ONE quoted word.
                 f"'dd if=/dev/block/by-name/boot of={probe} bs=512 count=1 2>/dev/null; "
                 f"wc -c < {probe} 2>/dev/null; rm -f {probe}'"],
                timeout=20.0,
            )
            for line in out.splitlines():
                digits = line.strip()
                if digits.isdigit() and int(digits) >= 512:
                    return True
            return False

        while time.monotonic() - started < timeout:
            if cancel_event is not None and cancel_event.is_set():
                raise FlashCancelled("已取消")
            attempts += 1
            if one_probe():
                streak += 1
                if streak >= steady:
                    self.logger.log(
                        "OK", f"root 连续 {streak} 次读取正常（共试 {attempts} 次）"
                    )
                    return True
            else:
                if streak:
                    self.logger.log(
                        "INFO", f"读分区又失败了（第 {attempts} 次），继续等 root 稳定"
                    )
                streak = 0
            time.sleep(2)

        self.logger.log(
            "WARN",
            f"等了 {int(timeout)} 秒，root 仍未能稳定读取分区（最后一次连续成功 {streak} 次）",
        )
        return False

    def backup_stock_partitions(
        self,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> Optional[Path]:
        """Backup boot, recovery, and dtbo via adb root dd into backups/."""
        adb = self.paths.resolve("adb")
        if not adb.exists or not adb.path:
            self.logger.log("WARN", "未找到 adb.exe，跳过自动备份。")
            return None

        snap = probe_devices(self.paths, deep_android=True)
        if snap.mode != "android":
            # Not a warning any more: without the stock images there is nothing
            # to restore to, so the caller has to decide, not be told "skipped".
            raise CommandError(
                "备份原厂分区需要在 Android 下进行，当前不在 Android 模式。\n"
                "这是刷机前的必要步骤：安装包不自带原厂镜像，跳过后就无法「一键还原」。"
            )
        if not snap.has_root:
            raise CommandError(
                "备份原厂分区需要 root。请在手机上授予 root 权限后重试。\n"
                "安装包不自带原厂镜像，没有备份就无法「一键还原」。"
            )

        self.logger.log("INFO", "等待系统稳定（刚开机时读分区会时好时坏）...")
        self._wait_system_settled(Path(str(adb.path)), snap.serial, cancel_event)

        self.logger.log("INFO", "确认 root 可以实际读取分区...")
        if not self._wait_root_can_read_blocks(Path(str(adb.path)), snap.serial, cancel_event):
            raise CommandError(
                "root 能应答，但读不了分区（Permission denied）。\n"
                "手机可能刚重启，root 服务还没就绪：等 10 秒再试一次即可。\n"
                "没有原厂备份就还原不了，所以这里不继续。"
            )
        self.logger.log("OK", "root 读取正常，开始备份")

        serial = snap.serial
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        bak_dir = BACKUPS_DIR / f"backup_{stamp}"
        latest_dir = BACKUPS_DIR / "latest"
        bak_dir.mkdir(parents=True, exist_ok=True)
        latest_dir.mkdir(parents=True, exist_ok=True)

        _, suffix_out = _run_quick([str(adb.path), "-s", serial, "shell", "getprop", "ro.boot.slot_suffix"])
        suffix = suffix_out.strip() if suffix_out.strip() in ("_a", "_b") else ""

        partitions = ["boot", "recovery", "dtbo", "vbmeta"]
        manifest: Dict[str, Dict[str, object]] = {}
        self.logger.log("INFO", f"开始备份原厂关键分区到 {bak_dir} ...")

        for idx, part in enumerate(partitions):
            if cancel_event is not None and cancel_event.is_set():
                raise FlashCancelled("备份已取消")
            if progress_cb:
                progress_cb(10 + idx * 10, f"备份 {part}.img")

            src_candidates = [f"/dev/block/by-name/{part}"]
            if suffix:
                src_candidates.insert(0, f"/dev/block/by-name/{part}{suffix}")

            remote_tmp = f"/data/local/tmp/.k30_bak_{part}.img"
            dumped = False
            last_reason = ""
            # Right after a reboot the root shell answers before /dev/block is
            # reachable through it, which reads as "Permission denied" on a node
            # that is in fact there. A few spaced attempts separate that from a
            # genuinely absent partition.
            for attempt in range(3):
                if cancel_event is not None and cancel_event.is_set():
                    raise FlashCancelled("备份已取消")
                for blk in src_candidates:
                    if cancel_event is not None and cancel_event.is_set():
                        raise FlashCancelled("备份已取消")
                    try:
                        stream_subprocess(
                            [
                                str(adb.path),
                                "-s",
                                serial,
                                "shell",
                                "su",
                                "-c",
                                # No `test -e` in front: that stat runs in the
                                # shell's context, which baseband_guard blocks,
                                # so it returns non-zero and `&&` short-circuits
                                # before dd ever starts -- while the error still
                                # reads like dd failed. dd reports a missing
                                # partition by itself, so the guard was not
                                # buying anything.
                                #
                                # The whole body must be ONE quoted word: adb
                                # shell joins its args and the device's sh
                                # parses them again. Unquoted, `&& chmod` ran
                                # as the unprivileged shell user on the
                                # root-owned file and failed with EPERM --
                                # reported as "备份分区 boot 失败".
                                f"'dd if={blk} of={remote_tmp} bs=4096 && chmod 644 {remote_tmp}'",
                            ],
                            self.logger,
                            cancel_event,
                            timeout=60.0,
                            tag=f"BAK-{part.upper()}",
                        )
                        dumped = True
                        break
                    except CommandError as exc:
                        text = str(exc)
                        if "Permission denied" in text:
                            last_reason = "root 尚未就绪（Permission denied）"
                        elif "No such file" in text:
                            last_reason = "该机型没有这个分区"
                        else:
                            last_reason = text.strip()[:120]
                        continue
                if dumped:
                    break
                if attempt < 2:
                    self.logger.log("INFO", f"备份 {part} 第 {attempt + 1} 次未成，2 秒后重试")
                    time.sleep(2.0)

            if not dumped:
                # Stopping here is deliberate. A half backup is worse than none:
                # the user would believe a restore point exists.
                raise CommandError(
                    f"备份分区 {part} 失败：{last_reason or '读取失败'}\n"
                    "没有完整的原厂备份就无法还原，因此本次刷机已停止，手机未被改动。"
                )

            local_file = bak_dir / f"{part}.img"
            stream_subprocess(
                [str(adb.path), "-s", serial, "pull", remote_tmp, str(local_file)],
                self.logger,
                cancel_event,
                timeout=90.0,
                tag=f"PULL-{part.upper()}",
            )
            _run_quick([str(adb.path), "-s", serial, "shell", "rm", "-f", remote_tmp])
            if local_file.is_file():
                digest = _sha256_file(local_file)
                size = local_file.stat().st_size
                manifest[part] = {"size": size, "sha256": digest, "file": local_file.name}
                latest_copy = latest_dir / f"{part}.img"
                latest_copy.write_bytes(local_file.read_bytes())
                self.logger.log("OK", f"已备份 {part}.img ({format_size(size)}, sha256={digest[:12]}...)")

        # The partition table and a readable layout record: the two things a
        # later restore cannot work without. Kept best-effort -- a backup that
        # could not reach them still returns the partition images above.
        if progress_cb:
            progress_cb(45, "记录分区表 (GPT) 快照与分区布局...")
        self._backup_partition_table(adb.path, serial, bak_dir)
        (bak_dir / "manifest.json").write_text(
            json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8"
        )
        return bak_dir

    def _backup_partition_table(self, adb: Path, serial: str, bak_dir: Path) -> None:
        """Copy both GPT copies and write a plain-text layout dump beside them.

        The files land in BACKUPS_DIR/gpt with the `<serial>-pre` names that
        gpt_restore() looks for, so a backup taken before carving is directly
        usable by "restore". When the table already contains darwin the copy is
        still kept (as evidence) but is reported as unusable for reclaiming space.
        """
        from core import gpt

        # Which label to save under. Overwriting a good `pre` snapshot with the
        # table of an already-carved phone destroys the only thing "restore"
        # can use -- and that is exactly what happened before: the carve saved a
        # clean one, then this ran during the install and replaced it. A clean
        # `pre` is therefore never touched; the current table goes to `evidence`
        # instead, which is what it is: a record, not a restore point.
        label = "pre"
        existing = sorted((BACKUPS_DIR / "gpt").glob(f"gpt-{serial}-pre-primary.bin"))
        if existing:
            try:
                have = gpt.load(existing[-1])
            except Exception:
                have = None
            if have is not None and have.ok and have.by_name("darwin") is None:
                label = "evidence"
                self.logger.log(
                    "INFO",
                    f"已有可用的划分前快照（{existing[-1].name}），本次不改写它，另存为 {label}。",
                )

        try:
            primary, backup = gpt.dump(adb, serial, BACKUPS_DIR / "gpt", label)
        except Exception as exc:
            self.logger.log("WARN", f"GPT 快照失败（不影响其它备份）：{exc}")
            return

        try:
            table = gpt.load(primary)
        except Exception as exc:
            self.logger.log("WARN", f"GPT 快照无法解析：{exc}")
            return

        layout = bak_dir / "partition-layout.txt"
        lines = [
            "# K30 Pro partition layout captured by the flasher",
            "serial: %s" % serial,
            "captured: %s" % datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
            "entries: %d" % len(table.entries),
            "primary: %s" % primary.name,
            "backup: %s" % backup.name,
            "",
            "%-4s %-24s %12s %12s" % ("idx", "name", "first_lba", "last_lba"),
        ]
        for e in table.entries:
            lines.append("%-4d %-24s %12d %12d" % (e.index, e.name or "(unnamed)", e.first_lba, e.last_lba))
        layout.write_text("\n".join(lines) + "\n", encoding="utf-8")

        darwin = table.by_name("darwin")
        userdata = table.by_name("userdata")
        self.logger.log("OK", f"GPT 快照已保存：{primary.name}（附分区布局 {layout.name}）")
        self.logger.log(
            "INFO",
            "userdata=%s；darwin=%s"
            % (
                f"{userdata.first_lba}..{userdata.last_lba}" if userdata else "无",
                f"{darwin.first_lba}..{darwin.last_lba}" if darwin else "无",
            ),
        )
        if darwin is not None:
            self.logger.log(
                "WARN",
                "这张表里已经有 darwin 分区：该快照不能用于「一键还原」回收空间"
                "（还原会拒绝含 darwin 的表）。",
            )
        else:
            self.logger.log("OK", "这张表不含 darwin，日后「一键还原」可据此回收 64GB。")

    def run_ram_pure(
        self,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> None:
        """Mode A1: Pure-RAM zero-write iOS boot (md0=system.apfs, md1=xnup, oem run 61)."""
        assets = self._require_assets("ram_pure")
        adb_exe = self.paths.resolve("adb").path
        fb_exe = assets["fastboot"]

        if progress_cb:
            progress_cb(5, "进入 XNU Loader (零写入准备)...")
        self.logger.log("INFO", "=== 启动 [RAM 临时刷 · 纯内存零写入模式 (oem run 61)] ===")
        self.logger.log("INFO", "提示：本模式绝不写入手机存储，重启后自动回到 Android。")

        self._enter_xnuloader(
            adb_exe, fb_exe, assets["boot_cam"], cancel_event,
            require_darwin=False, require_root=False,
        )

        if progress_cb:
            progress_cb(25, "上传 system.apfs 到内存 (约 2.8GB，耗时约 50-80s)...")
        stream_subprocess(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "ramdisk"],
            self.logger,
            cancel_event,
            timeout=30.0,
            tag="OEM-RAMDISK",
        )
        self._stage_with_retry(
            fb_exe,
            str(assets["system_apfs"]),
            "STAGE-SYSTEM",
            cancel_event,
            timeout=360.0,
            progress_cb=progress_cb,
            span=(25, 80),
        )

        if progress_cb:
            progress_cb(80, "上传 XNU 内核载荷 preview-cam5-open.xnup...")
        self._stage_with_retry(
            fb_exe,
            str(assets["kernel_xnup"]),
            "STAGE-XNUP",
            cancel_event,
            timeout=90.0,
            progress_cb=progress_cb,
            span=(80, 95),
        )

        if progress_cb:
            progress_cb(95, "执行 oem run 61 启动纯内存 iOS...")
        # 纯内存 /private/var 是空卷，开机的 RTC 会停在旧日期；先同步宿主时间再 boot。
        self._sync_loader_time(fb_exe)
        stream_subprocess(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "run", "61"],
            self.logger,
            cancel_event,
            timeout=30.0,
            tag="OEM-RUN-61",
        )
        if progress_cb:
            progress_cb(96, "等待 iOS 启动并自动记录开机日志...")
        self.capture_boot_log(cancel_event)
        if progress_cb:
            progress_cb(100, "纯内存 iOS 已启动！")
        self.logger.log("OK", "纯内存 iOS 引导命令已发送！手机屏幕即将进入 iOS，拔掉电源或长按重启即可回到 Android。")

    def _sync_loader_time(self, fb_exe: Path) -> None:
        """Best-effort sync host UTC epoch to xnuloader via `oem set-time`."""
        try:
            r = _run_quick([str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "set-time", str(int(time.time()))], timeout=5.0)
            if r.returncode == 0:
                self.logger.log("INFO", "已同步主机 UTC 时间至 XNU Loader (boot-epoch)")
        except Exception:
            pass

    def run_ram_fast(
        self,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> None:
        """Mode A2: Fast RAM boot reusing existing UFS `darwin` rootfs (`oem run 64`)."""
        assets = self._require_assets("ram_fast")
        adb_exe = self.paths.resolve("adb").path
        fb_exe = assets["fastboot"]

        if progress_cb:
            progress_cb(10, "进入 XNU Loader (快速调试模式)...")
        self.logger.log("INFO", "=== 启动 [RAM 临时刷 · 快速调试模式 (oem run 64)] ===")

        self._enter_xnuloader(
            adb_exe, fb_exe, assets["boot_cam"], cancel_event,
            require_darwin=True, require_root=False,
        )

        if progress_cb:
            progress_cb(45, "上传 cam-open.apfs...")
        stream_subprocess(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "ramdisk"],
            self.logger,
            cancel_event,
            timeout=30.0,
            tag="OEM-RAMDISK",
        )
        self._stage_with_retry(
            fb_exe,
            str(assets["cam_apfs"]),
            "STAGE-CAM-APFS",
            cancel_event,
            timeout=90.0,
            progress_cb=progress_cb,
            span=(45, 75),
        )

        if progress_cb:
            progress_cb(75, "上传 preview-cam5-open.xnup...")
        self._stage_with_retry(
            fb_exe,
            str(assets["kernel_xnup"]),
            "STAGE-XNUP",
            cancel_event,
            timeout=90.0,
            progress_cb=progress_cb,
            span=(75, 95),
        )

        if progress_cb:
            progress_cb(95, "执行 oem run 64...")
        self._sync_loader_time(fb_exe)
        stream_subprocess(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "run", "64"],
            self.logger,
            cancel_event,
            timeout=30.0,
            tag="OEM-RUN-64",
        )
        if progress_cb:
            progress_cb(96, "等待 iOS 启动并自动记录开机日志...")
        self.capture_boot_log(cancel_event)
        if progress_cb:
            progress_cb(100, "快速调试 iOS 已启动！")
        self.logger.log("OK", "快速调试引导成功！可在 [iOS 实时调试] 标签页抓取日志与屏幕截图。")

    def run_persist_install(
        self,
        do_backup: bool = True,
        install_ksu: bool = True,
        flash_recovery: bool = True,
        auto_boot_ios: bool = False,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> None:
        """Mode B: Persistent offline dual-boot install into darwin + recovery."""
        assets = self._require_assets("persist_full")
        adb_exe = self.paths.resolve("adb").path
        fb_exe = assets["fastboot"]

        self.logger.log("INFO", "=== 启动 [储存长期刷 · 离线双系统部署] ===")

        # Bring the phone to Android first. Backup, the GPT snapshot and the
        # carve all need a running system; skipping them here is what left a
        # phone with no darwin to write into.
        adb_path = self.paths.resolve("adb").path
        if adb_path is None:
            raise CommandError("缺少 adb.exe")
        self._ensure_android(adb_path, Path(str(fb_exe)), cancel_event, progress_cb)

        if do_backup:
            if progress_cb:
                progress_cb(5, "备份原厂分区 (boot/recovery/dtbo)...")
            self.backup_stock_partitions(cancel_event=cancel_event, progress_cb=progress_cb)

        # The partition table goes next: it is the only thing that cannot be
        # reconstructed after the carve, and whoever runs "restore" later needs it.
        if progress_cb:
            progress_cb(12, "记录划分前分区表 (GPT)...")
        self.gpt_snapshot_pre(cancel_event=cancel_event, progress_cb=None)

        snap = probe_devices(self.paths)
        if snap.mode != "xnuloader":
            if progress_cb:
                progress_cb(22, "进入 MIUI Fastboot 并校验设备...")
            fb_serial = self._enter_stock_fastboot(adb_exe, fb_exe, cancel_event, require_darwin=True)
            if flash_recovery:
                if progress_cb:
                    progress_cb(30, "安全写入 recovery 分区 (不动 boot/dtbo)...")
                stream_subprocess(
                    [str(fb_exe), "-s", fb_serial, "flash", "recovery", str(assets["boot_offline"])],
                    self.logger,
                    cancel_event,
                    timeout=60.0,
                    tag="FLASH-RECOVERY",
                )
            if progress_cb:
                progress_cb(38, "引导 boot-lmi-cam.img 进入 XNU Loader...")
            stream_subprocess(
                [str(fb_exe), "-s", fb_serial, "boot", str(assets["boot_cam"])],
                self.logger,
                cancel_event,
                timeout=60.0,
                tag="RAM-BOOT-LOADER",
            )
            self._wait_xnuloader(fb_exe, cancel_event)
        else:
            self.logger.log("WARN", "设备已在 XNU Loader：本次将执行 write-darwin / write-boot（无法直接写 recovery）。")

        if progress_cb:
            progress_cb(45, "上传 system.apfs (约 2.8GB)...")
        stream_subprocess(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "ramdisk"],
            self.logger,
            cancel_event,
            timeout=30.0,
            tag="OEM-RAMDISK",
        )
        self._stage_with_retry(
            fb_exe,
            str(assets["system_apfs"]),
            "STAGE-SYSTEM",
            cancel_event,
            timeout=360.0,
            progress_cb=progress_cb,
            span=(45, 68),
        )

        if progress_cb:
            progress_cb(68, "写入 UFS darwin 分区 (oem write-darwin + 回读校验，请耐心等待)...")
        # 2.6 GB from RAM into flash: minutes, not seconds, and silent without this.
        self._run_with_heartbeat(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "write-darwin"],
            "OEM-WRITE-DARWIN",
            "写入 darwin 分区中",
            cancel_event,
            timeout=360.0,
        )

        if progress_cb:
            progress_cb(82, "写入离线启动槽位 (cam-open.apfs + preview-cam5-open.xnup)...")
        stream_subprocess(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "ramdisk"],
            self.logger,
            cancel_event,
            timeout=30.0,
            tag="OEM-RAMDISK-BOOT",
        )
        self._stage_with_retry(
            fb_exe,
            str(assets["cam_apfs"]),
            "STAGE-CAM-APFS",
            cancel_event,
            timeout=90.0,
            progress_cb=progress_cb,
            span=(82, 88),
        )
        self._stage_with_retry(
            fb_exe,
            str(assets["kernel_xnup"]),
            "STAGE-XNUP",
            cancel_event,
            timeout=90.0,
            progress_cb=progress_cb,
            span=(88, 92),
        )
        self._run_with_heartbeat(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "write-boot"],
            "OEM-WRITE-BOOT",
            "写入离线启动槽中",
            cancel_event,
            timeout=120.0,
        )

        # The module and the first iOS boot are not alternatives: the module is
        # what lets the user switch systems from Android later, and the iOS boot
        # is what proves the install worked. Doing only one of them looks like a
        # half-finished job either way. Android first (the module needs it), then
        # back to the loader and straight into iOS.
        if install_ksu and adb_exe is not None and self.paths.resolve("ksu_zip").exists:
            if progress_cb:
                progress_cb(90, "重启至 Android 以安装 KernelSU 双系统切换模块...")
            stream_subprocess(
                [str(fb_exe), "-s", XNU_LOADER_SERIAL, "reboot"],
                self.logger,
                cancel_event,
                timeout=20.0,
                tag="REBOOT-ANDROID",
            )
            self._wait_android_adb(adb_exe, cancel_event)
            # A failed module must not turn a finished install into a failed
            # one: the port is already on the disk and boots without it.
            try:
                self.install_ksu_module(cancel_event=cancel_event)
            except Exception as exc:
                self.logger.log(
                    "WARN",
                    f"双系统切换模块没有装成（{str(exc)[:160]}），已跳过。"
                    "iOS 已部署完成，只是开机时不能从模块里切换系统。",
                )

        if auto_boot_ios:
            if progress_cb:
                progress_cb(96, "启动 iOS（加载离线启动槽）...")
            # Rebooting Android drops us out of the loader, so get back to it.
            snap = probe_devices(self.paths, deep_android=True)
            if snap.mode == "android":
                self.logger.log("INFO", "从 Android 重启到加载器，准备进入 iOS...")
                _run_quick([str(adb_exe), "-s", snap.serial, "reboot", "bootloader"], timeout=30.0)
                if not self._wait_stock_fastboot(Path(str(fb_exe)), cancel_event):
                    raise CommandError("重启后没有回到 Fastboot，无法启动 iOS。")
                _run_quick([str(fb_exe), "-s", snap.serial, "boot",
                            str(self.paths.resolve("boot_cam").path)], timeout=90.0)
                if not self._wait_xnuloader(Path(str(fb_exe)), cancel_event):
                    raise CommandError("加载器没有起来，无法启动 iOS。")
            stream_subprocess(
                [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "run-offline"],
                self.logger,
                cancel_event,
                timeout=30.0,
                tag="OEM-RUN-OFFLINE",
            )
            self.logger.log("OK", "iOS 已启动。iPhone 屏幕上应出现苹果标志。")
            self.capture_boot_log(cancel_event)

        if progress_cb:
            progress_cb(100, "储存长期刷全部完成！")
        self.logger.log("OK", "离线双系统长期刷部署完成！关机状态下按住 [音量上 + 电源键] 即可离线启动 iOS。")

    def run_persist_update_boot_only(
        self,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
        auto_boot_ios: bool = True,
    ) -> None:
        """Fast update: overwrite only the darwin offline boot slot (`oem write-boot`), preserving user data."""
        assets = self._require_assets("persist_boot_only")
        adb_exe = self.paths.resolve("adb").path
        fb_exe = assets["fastboot"]

        self.logger.log("INFO", "=== 启动 [仅更新离线启动载荷 (oem write-boot，保留 iOS /private/var 数据)] ===")
        if progress_cb:
            progress_cb(15, "进入 XNU Loader...")
        self._enter_xnuloader(adb_exe, fb_exe, assets["boot_cam"], cancel_event, require_darwin=True)

        if progress_cb:
            progress_cb(45, "上传 cam-open.apfs...")
        stream_subprocess(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "ramdisk"],
            self.logger,
            cancel_event,
            timeout=30.0,
            tag="OEM-RAMDISK",
        )
        self._stage_with_retry(
            fb_exe,
            str(assets["cam_apfs"]),
            "STAGE-CAM-APFS",
            cancel_event,
            timeout=90.0,
            progress_cb=progress_cb,
            span=(45, 70),
        )
        if progress_cb:
            progress_cb(70, "上传 preview-cam5-open.xnup...")
        self._stage_with_retry(
            fb_exe,
            str(assets["kernel_xnup"]),
            "STAGE-XNUP",
            cancel_event,
            timeout=90.0,
            progress_cb=progress_cb,
            span=(70, 90),
        )
        if progress_cb:
            progress_cb(90, "执行 oem write-boot...")
        self._sync_loader_time(fb_exe)
        self._run_with_heartbeat(
            [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "write-boot"],
            "OEM-WRITE-BOOT",
            "写入离线启动槽中",
            cancel_event,
            timeout=120.0,
        )
        if auto_boot_ios:
            if progress_cb:
                progress_cb(96, "启动 iOS（加载离线启动槽）...")
            self._sync_loader_time(fb_exe)
            stream_subprocess(
                [str(fb_exe), "-s", XNU_LOADER_SERIAL, "oem", "run-offline"],
                self.logger,
                cancel_event,
                timeout=30.0,
                tag="OEM-RUN-OFFLINE",
            )
            self.logger.log("OK", "离线启动载荷已更新并启动 iOS（系统数据与已安装 App 保持不变）。")
            self.capture_boot_log(cancel_event)
        else:
            self.logger.log("OK", "离线启动载荷已更新，系统数据与已安装 App 保持不变。")
        if progress_cb:
            progress_cb(100, "离线启动载荷更新完成，正在进入 iOS！" if auto_boot_ios else "离线启动载荷更新完成！")

    def run_restore_stock_recovery(
        self,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> None:
        """Restore stock recovery.img cleanly via fastboot."""
        assets = self._require_assets("restore_stock")
        adb_exe = self.paths.resolve("adb").path
        fb_exe = assets["fastboot"]

        self.logger.log("INFO", f"=== 启动 [还原原厂 Recovery]: {assets['stock_recovery']} ===")
        if progress_cb:
            progress_cb(25, "进入 MIUI Fastboot...")
        fb_serial = self._enter_stock_fastboot(adb_exe, fb_exe, cancel_event, require_darwin=False)

        if progress_cb:
            progress_cb(70, "刷回原厂 recovery.img...")
        stream_subprocess(
            [str(fb_exe), "-s", fb_serial, "flash", "recovery", str(assets["stock_recovery"])],
            self.logger,
            cancel_event,
            timeout=60.0,
            tag="RESTORE-RECOVERY",
        )
        # The stock recovery no longer clears the "boot into recovery" request that
        # Android leaves in misc -- and neither does anything else once recovery is
        # stock. Clear it here so the next boot goes to Android instead of recovery.
        self._erase_misc(fb_exe, fb_serial, cancel_event, progress_cb, 88)
        if progress_cb:
            progress_cb(100, "原厂 Recovery 已还原！")
        self.logger.log("OK", "原厂 Recovery 已还原，misc 启动标志已清除，重启即回 Android。")

    def _erase_misc(
        self,
        fb_exe: Path,
        fb_serial: str,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
        percent: int = 60,
    ) -> bool:
        """Wipe the bootloader control block in misc, so the next boot is a normal one."""
        if progress_cb:
            progress_cb(percent, "清除 misc 启动标志...")
        try:
            stream_subprocess(
                [str(fb_exe), "-s", fb_serial, "erase", "misc"],
                self.logger,
                cancel_event,
                timeout=60.0,
                tag="ERASE-MISC",
            )
        except FlashCancelled:
            raise
        except CommandError as exc:
            self.logger.log("WARN", f"清除 misc 失败（可忽略，重启后若仍进 recovery 再手动执行）：{exc}")
            return False
        self.logger.log("OK", "misc 启动标志已清除")
        return True

    def erase_misc_flag(
        self,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> None:
        """Standalone: put the phone in the stock bootloader and clear misc.

        The escape hatch for a phone that keeps booting into recovery (or into the
        offline iOS) after a "reboot recovery" from Android left the request behind.
        """
        fb_exe = self.paths.resolve("fastboot").path
        adb_exe = self.paths.resolve("adb").path
        if fb_exe is None:
            raise CommandError("缺少 fastboot.exe")
        self.logger.log("INFO", "=== 启动 [清除 misc 启动标志] ===")
        fb_serial = self._enter_stock_fastboot(adb_exe, fb_exe, cancel_event, require_darwin=False)
        if not self._erase_misc(fb_exe, fb_serial, cancel_event, progress_cb):
            raise CommandError("misc 未能清除")
        if progress_cb:
            progress_cb(100, "已清除，重启即回 Android")
        self.logger.log("OK", "可以重启了：现在按电源键会正常进入 Android。")

    def install_ksu_module(self, cancel_event: Optional[threading.Event] = None) -> None:
        """Push and install `ksu-hakios-switch.zip` onto rooted Android via ksud."""
        assets = self._require_assets("install_ksu")
        adb_exe = assets["adb"]
        ksu_zip = assets["ksu_zip"]

        snap = probe_devices(self.paths, deep_android=True)
        if snap.mode != "android":
            raise CommandError("请先将手机启动到 Android 并连接 ADB 调试，再安装切换模块。")

        remote_zip = "/data/local/tmp/ksu-hakios-switch.zip"
        # The module only switches between the two systems on reboot; the port
        # boots without it. So a failure here is reported and skipped rather
        # than aborting an install that is otherwise ready.
        try:
            stream_subprocess(
                [str(adb_exe), "-s", snap.serial, "push", str(ksu_zip), remote_zip],
                self.logger,
                cancel_event,
                timeout=30.0,
                tag="KSU-PUSH",
            )
            stream_subprocess(
                [
                    str(adb_exe),
                    "-s",
                    snap.serial,
                    "shell",
                    "su",
                    "-c",
                    # Same quoting rule as the uninstall: adb shell joins the
                    # words and the device's sh parses them again, so the body
                    # has to be one quoted word.
                    "'if command -v ksud >/dev/null 2>&1; then "
                    "ksud module install %s; "
                    "elif command -v magisk >/dev/null 2>&1; then "
                    "magisk --install-module %s; "
                    "else echo no-root-manager; fi'" % (remote_zip, remote_zip),
                ],
                self.logger,
                cancel_event,
                timeout=60.0,
                tag="KSU-INSTALL",
            )
        except CommandError as exc:
            self.logger.log(
                "WARN",
                f"双系统切换模块没有装成（{str(exc)[:160]}）。"
                "这不影响 iOS 与恢复；只是开机时不能从模块里切换系统。",
            )
        else:
            self.logger.log("OK", "双系统切换模块安装完成（下次重启 Android 后在模块中生效）。")
        finally:
            _run_quick([str(adb_exe), "-s", snap.serial, "shell", "rm", "-f", remote_zip])

    def xnu_fetch_log(self, cancel_event: Optional[threading.Event] = None) -> Path:
        """Pull the loader's ring buffer and append only the lines not seen yet.

        The kernel ring keeps about 2 MB and launchd fills that within seconds of boot, so
        two fetches half a minute apart overlap but do not align. Each fetch is appended to
        a per-day timeline after dropping the longest suffix of the previous fetch that the
        new one repeats, which keeps the earlier boot lines that the ring has already lost.
        """
        _snap0 = probe_devices(self.paths, deep_android=False)
        if _snap0.mode in USB_IOS_MODES:
            raise CommandError("手机在 iOS USB 串口/MTP 模式（不是 xnuloader）：请用「USB 串口取日志 (log)」按钮；或先在串口输入 return 回到加载器。")
        fb = self.paths.resolve("fastboot")
        if not fb.exists or not fb.path:
            raise CommandError("缺少 fastboot.exe")
        stamp = datetime.now()
        snap_path = LOGS_DIR / f"xnu_uart_{stamp:%Y%m%d_%H%M%S}.log"
        stream_subprocess(
            [str(fb.path), "-s", XNU_LOADER_SERIAL, "oem", "log"],
            self.logger,
            cancel_event,
            timeout=25.0,
            tag="OEM-LOG",
        )
        stream_subprocess(
            [str(fb.path), "-s", XNU_LOADER_SERIAL, "get_staged", str(snap_path)],
            self.logger,
            cancel_event,
            timeout=60.0,
            tag="GET-LOG",
        )
        text = snap_path.read_bytes().decode("utf-8", errors="replace")
        timeline = LOGS_DIR / f"xnu_timeline_{stamp:%Y%m%d}.log"

        previous: List[str] = []
        if timeline.exists():
            try:
                previous = timeline.read_text(encoding="utf-8", errors="replace").splitlines()
            except OSError:
                previous = []
        fresh = self._unseen_tail(previous, text.splitlines())
        if fresh:
            with timeline.open("a", encoding="utf-8") as fh:
                fh.write(f"===== {stamp:%H:%M:%S} =====\n")
                fh.write("\n".join(fresh) + "\n")
        self.logger.log(
            "OK",
            f"抓取 {len(text.splitlines())} 行，其中新增 {len(fresh)} 行；时间线 {timeline.name}",
        )
        preview = "\n".join(text.splitlines()[-20:])
        if preview:
            self.logger.log("INFO", f"XNU 内核日志末尾预览 ({snap_path.name})：\n{preview}")
        return timeline if fresh else snap_path

    @staticmethod
    def _unseen_tail(previous: List[str], current: List[str]) -> List[str]:
        """Lines of current not already at the end of previous (longest overlapping suffix)."""
        if not previous:
            return current
        limit = min(len(previous), len(current))
        for k in range(limit, 0, -1):
            if previous[-k:] == current[:k]:
                return current[k:]
        # No overlap at all: the ring wrapped clean past what we had, keep everything.
        return current

    def xnu_capture_screenshot(self, cancel_event: Optional[threading.Event] = None) -> Path:
        """Capture framebuffer from XNU Loader (`oem screenshot`) and save PNG."""
        _snap0 = probe_devices(self.paths, deep_android=False)
        if _snap0.mode in USB_IOS_MODES:
            raise CommandError("手机在 iOS USB 串口/MTP 模式（不是 xnuloader）：oem screenshot 只在加载器下有效；USB 串口的 shot 在当前移植只返回黑帧，暂不可用。请先在串口输入 return 回到 xnuloader。")
        fb = self.paths.resolve("fastboot")
        if not fb.exists or not fb.path:
            raise CommandError("缺少 fastboot.exe")
        _, geom = stream_subprocess(
            [str(fb.path), "-s", XNU_LOADER_SERIAL, "getvar", "screen"],
            self.logger,
            cancel_event,
            timeout=15.0,
            tag="GETVAR-SCREEN",
        )
        match = re.search(r"screen:\s*(\d+)\s+(\d+)\s+(\d+)", geom)
        if not match:
            raise CommandError(f"未能解析屏幕几何参数：{geom}")
        w, h, pitch = map(int, match.groups())

        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        raw_path = SCREENSHOTS_DIR / f"ios_{stamp}.bgrx"
        png_path = SCREENSHOTS_DIR / f"ios_{stamp}.png"

        stream_subprocess(
            [str(fb.path), "-s", XNU_LOADER_SERIAL, "oem", "screenshot"],
            self.logger,
            cancel_event,
            timeout=20.0,
            tag="OEM-SHOT",
        )
        stream_subprocess(
            [str(fb.path), "-s", XNU_LOADER_SERIAL, "get_staged", str(raw_path)],
            self.logger,
            cancel_event,
            timeout=60.0,
            tag="GET-SHOT",
        )
        bgrx_to_png(raw_path.read_bytes(), w, h, pitch, png_path)
        try:
            raw_path.unlink()
        except OSError:
            pass
        self.logger.log("OK", f"已保存 iOS 屏幕截图 ({w}x{h})：{png_path}")
        return png_path

    def xnu_stop_and_reboot(self, reboot_device: bool = False, cancel_event: Optional[threading.Event] = None) -> None:
        """Ask the running kernel to end, then optionally reboot into Android.

        `oem stop` runs the kernel's own quiesce sequence (the DSPs, the modem, the memory
        vote), and on this port that can take minutes -- or wedge outright, leaving the panel
        on its last frame. A wait that times out is therefore reported and the flow goes on;
        it is not a failed flash, and turning it into an exception only pushed the operator
        into clicking again.
        """
        _snap0 = probe_devices(self.paths, deep_android=False)
        if _snap0.mode in USB_IOS_MODES:
            raise CommandError("手机在 iOS USB 串口/MTP 模式：请用「USB 串口结束并回加载器 (return)」按钮，或「USB 串口结束并重启」。")
        fb = self.paths.resolve("fastboot")
        if not fb.exists or not fb.path:
            raise CommandError("缺少 fastboot.exe")
        stopped = False
        try:
            stream_subprocess(
                [str(fb.path), "-s", XNU_LOADER_SERIAL, "oem", "stop"],
                self.logger,
                cancel_event,
                timeout=120.0,
                tag="OEM-STOP",
            )
            stopped = True
        except FlashCancelled:
            raise
        except CommandError as exc:
            self.logger.log("WARN", f"oem stop 未在 120 秒内结束：{exc}")
            self.logger.log(
                "WARN",
                "内核可能仍停在退出流程里（画面会定格在最后一帧）。可以继续等待，"
                "或长按电源键 / 按住 [音量下+电源] 进 fastboot 后执行一次 fastboot erase misc 再重启。",
            )
        if stopped:
            self.logger.log("OK", "内核已交回加载器")
        if reboot_device:
            stream_subprocess(
                [str(fb.path), "-s", XNU_LOADER_SERIAL, "reboot"],
                self.logger,
                cancel_event,
                timeout=20.0,
                tag="REBOOT",
            )


    # --- iOS USB serial console modes (2026-12-17) -------------------------------------------------

    def _usb_serial_port(self) -> str:
        """COM port of the running iOS USB console (CDC-ACM 1209:0001 or composite 1209:0003)."""
        snap = probe_devices(self.paths, deep_android=False)
        if snap.mode == "usb_mtp" and snap.usb_mtp_port:
            return snap.usb_mtp_port
        if snap.mode == "usb_console" and snap.usb_console_port:
            return snap.usb_console_port
        if snap.mode not in USB_IOS_MODES:
            raise CommandError("当前不在 iOS USB 串口模式：请先让手机以 iOS USB 串口（或 USB 串口 + MTP）模式启动。")
        raise CommandError("检测到 iOS USB 模式，但没有可用的 COM 串口（USB 串口驱动未安装或 COM 口未枚举）。")

    @staticmethod
    def _open_usb_serial(port: str):
        """Open a COM port for the USB console; retry briefly while Windows brings the driver up."""
        import serial
        last: Optional[Exception] = None
        for _ in range(8):
            try:
                return serial.Serial(port, 115200, timeout=0.2, write_timeout=2.0)
            except Exception as exc:
                last = exc
                time.sleep(0.5)
        raise CommandError(f"打开串口 {port} 失败：{last}（是否被其他串口工具占用？）")

    def _wait_for_usb_serial_port(
        self, cancel_event: Optional[threading.Event] = None, timeout: float = 180.0
    ) -> str:
        """Wait until the iOS USB serial console enumerates; return its COM port or ''."""
        started = time.monotonic()
        while time.monotonic() - started < timeout:
            if cancel_event is not None and cancel_event.is_set():
                raise FlashCancelled("已取消")
            ports = _probe_usb_ios_ports()
            if ports:
                return ports.get("mtp") or ports.get("console") or ""
            time.sleep(2.0)
        return ""

    def capture_boot_log(
        self,
        cancel_event: Optional[threading.Event] = None,
        wait_seconds: float = 180.0,
        duration_seconds: float = 120.0,
    ) -> Optional[Path]:
        """Auto-record the iOS boot log by streaming the USB serial console.

        Waits for the iOS USB serial console to enumerate, then opens it AT ONCE
        and keeps writing every byte the console streams for `duration_seconds`
        (default 120 s) before closing it.  This is a live capture from the start
        of the boot -- not "sleep, then ask the kernel for its ring", which would
        miss whatever the ring had already dropped.  Never raises on a missing
        port/driver: the boot itself has already happened; just log a WARN so the
        operator knows to fetch it later from the "抓取日志（自动）" button.
        """
        self.logger.log(
            "INFO",
            f"自动记录开机日志：等待 iOS USB 串口出现（最长 {int(wait_seconds)} 秒）...",
        )
        port = self._wait_for_usb_serial_port(cancel_event, wait_seconds)
        if not port:
            self.logger.log(
                "WARN",
                "未等到 iOS 的 USB 串口（1209:0001/0003）：开机日志未自动记录；"
                "启动完成后可在「iOS 抓屏抓日志」页手动点「抓取日志（自动）」。",
            )
            return None
        stamp = datetime.now()
        raw_path = LOGS_DIR / f"usb_serial_boot_{stamp:%Y%m%d_%H%M%S}.log"
        self.logger.log(
            "OK",
            f"检测到 iOS USB 串口 {port}；开始实时抓取开机日志，持续 {int(duration_seconds)} 秒...",
        )
        try:
            ser = self._open_usb_serial(port)
        except FlashCancelled:
            raise
        except Exception as exc:
            self.logger.log("WARN", f"自动记录开机日志未成功（打不开串口，不影响刷机）：{exc}")
            return None
        data = bytearray()
        deadline = time.time() + duration_seconds
        try:
            with raw_path.open("wb") as fh:
                while time.time() < deadline:
                    if cancel_event is not None and cancel_event.is_set():
                        raise FlashCancelled("已取消")
                    try:
                        chunk = ser.read(65536)
                    except Exception as exc:
                        self.logger.log("WARN", f"开机日志抓取中断（串口读取失败）：{exc}")
                        break
                    if chunk:
                        data += chunk
                        fh.write(chunk)
                        fh.flush()
                    else:
                        time.sleep(0.02)
        finally:
            try:
                ser.close()
            except Exception:
                pass
        text = data.decode("utf-8", "replace")
        lines = text.splitlines()
        timeline = LOGS_DIR / f"usb_serial_timeline_{stamp:%Y%m%d}.log"
        fresh: List[str] = []
        try:
            previous: List[str] = []
            if timeline.exists():
                previous = timeline.read_text(encoding="utf-8", errors="replace").splitlines()
            fresh = self._unseen_tail(previous, lines)
            if fresh:
                with timeline.open("a", encoding="utf-8") as fh:
                    fh.write(f"===== {stamp:%H:%M:%S} (USB serial live boot {port}) =====\n")
                    fh.write("\n".join(fresh) + "\n")
        except OSError:
            fresh = []
        self.logger.log(
            "OK",
            f"开机日志已实时记录 {int(duration_seconds)} 秒：{len(lines)} 行 / {len(data)} 字节；"
            f"文件 {raw_path.name}" + (f"；时间线 {timeline.name}" if fresh else ""),
        )
        return raw_path

    def usb_serial_fetch_log(self, cancel_event: Optional[threading.Event] = None) -> Path:
        """Pull the running kernel's log through its USB serial console (the `log` command)."""
        try:
            import serial
        except Exception as exc:
            raise CommandError(f"缺少 pyserial：{exc}")
        port = self._usb_serial_port()
        stamp = datetime.now()
        raw_path = LOGS_DIR / f"usb_serial_log_{stamp:%Y%m%d_%H%M%S}.log"
        marker = b"usb: (end of what the kernel keeps; the rest was sent as it came)"
        self.logger.log("INFO", f"打开 USB 串口 {port}（115200 8N1），发送 log 取内核日志...")
        ser = self._open_usb_serial(port)
        data = bytearray()
        try:
            try:
                ser.reset_input_buffer()
            except Exception:
                pass
            ser.write(b"log\r")
            ser.flush()
            deadline = time.time() + 25.0
            while time.time() < deadline:
                if cancel_event is not None and cancel_event.is_set():
                    raise FlashCancelled()
                chunk = ser.read(65536)
                if chunk:
                    data += chunk
                    if marker in data or len(data) > 16 * 1024 * 1024:
                        break
                else:
                    time.sleep(0.02)
        finally:
            try:
                ser.close()
            except Exception:
                pass
        raw_path.write_bytes(data)
        text = data.decode("utf-8", "replace")
        lines = text.splitlines()
        if marker.decode("utf-8") not in text:
            self.logger.log("WARN", f"USB 串口日志未看到结束标记（已收 {len(data)} 字节）；可能超时或被取消，文件仍已保存。")
        timeline = LOGS_DIR / f"usb_serial_timeline_{stamp:%Y%m%d}.log"
        previous: List[str] = []
        if timeline.exists():
            try:
                previous = timeline.read_text(encoding="utf-8", errors="replace").splitlines()
            except OSError:
                previous = []
        fresh = self._unseen_tail(previous, lines)
        if fresh:
            with timeline.open("a", encoding="utf-8") as fh:
                fh.write(f"===== {stamp:%H:%M:%S} (USB serial {port}) =====\n")
                fh.write("\n".join(fresh) + "\n")
        self.logger.log("OK", f"USB 串口日志：{len(lines)} 行 / {len(data)} 字节；新增 {len(fresh)} 行；文件 {raw_path.name}" + (f"；时间线 {timeline.name}" if fresh else ""))
        preview = "\n".join(lines[-20:])
        if preview:
            self.logger.log("INFO", f"USB 串口日志末尾预览（{port}）：\n{preview}")
        return timeline if fresh else raw_path

    def usb_serial_capture_screenshot(self, cancel_event: Optional[threading.Event] = None) -> Path:
        """Ask the USB console for `shot 1` (full resolution) and save the RGB pixels as a PNG.

        The console streams the log since the command, then a text header
        `SHOT <w> <h> <rowbytes> rgb888 <bytes>\n`, the RGB data, and `END`.  This is
        the current panel frame from MiniIOMobileFramebuffer's composition buffer.
        `shot 1` takes every pixel of the 1080x2400 panel (7,776,000 bytes of RGB);
        `shot 4` used to be requested here and gave only 270x600.
        When the phone's screen is asleep the frame is all black -- the caller gets
        a warning for that, not an error.
        """
        port = self._usb_serial_port()
        self.logger.log("INFO", f"通过 USB 串口 {port} 请求 shot 1（全尺寸截屏）...")
        ser = self._open_usb_serial(port)
        data = bytearray()
        header = None
        try:
            try:
                ser.reset_input_buffer()
            except Exception:
                pass
            ser.write(b"shot 1\r")
            ser.flush()
            deadline = time.time() + 90.0
            rx = re.compile(rb"SHOT (\d+) (\d+) (\d+) rgb888 (\d+)\n")
            while time.time() < deadline:
                if cancel_event is not None and cancel_event.is_set():
                    raise FlashCancelled()
                chunk = ser.read(65536)
                if chunk:
                    data += chunk
                else:
                    time.sleep(0.02)
                m = rx.search(data)
                if m:
                    w, h, rowbytes, total = map(int, m.groups())
                    if len(data) >= m.end() + total + 4:
                        header = (m, w, h, rowbytes, total)
                        break
        finally:
            try:
                ser.close()
            except Exception:
                pass
        if header is None:
            raise CommandError("USB 串口没有在 90 秒内发来完整的 SHOT 截图（串口可能被占用或内核不支持 shot）。")
        m, w, h, rowbytes, total = header
        pixels = bytes(data[m.end():m.end() + total])
        if w <= 0 or h <= 0 or total != w * h * 3 or len(pixels) != total:
            raise CommandError(f"SHOT 头与像素大小不一致：{w}x{h} rgb888 {total} 字节")
        png_path = SCREENSHOTS_DIR / f"ios_usb_{datetime.now():%Y%m%d_%H%M%S}.png"
        try:
            from PIL import Image
            Image.frombytes("RGB", (w, h), pixels).save(png_path)
        except Exception as exc:
            raise CommandError(f"保存 USB 串口截图为 PNG 失败：{exc}")
        nonblack = sum(1 for x in pixels if x)
        if nonblack == 0:
            self.logger.log("WARN", "USB 串口截图为全黑——手机可能已锁屏/息屏；点亮屏幕后再点一次。")
        self.logger.log("OK", f"USB 串口截图 {w}x{h} 已保存：{png_path}")
        return png_path

    def usb_serial_return(self, reboot_device: bool = False, cancel_event: Optional[threading.Event] = None) -> None:
        """Send `return` on the iOS USB console, wait for xnuloader, optionally reboot."""
        try:
            import serial
        except Exception as exc:
            raise CommandError(f"缺少 pyserial：{exc}")
        port = self._usb_serial_port()
        self.logger.log("INFO", f"向 USB 串口 {port} 发送 return，让内核交回 USB...")
        ser = self._open_usb_serial(port)
        try:
            ser.write(b"return\r")
            ser.flush()
            time.sleep(0.3)
        finally:
            ser.close()
        deadline = time.time() + 150.0
        ok = False
        while time.time() < deadline:
            if cancel_event is not None and cancel_event.is_set():
                raise FlashCancelled()
            snap = probe_devices(self.paths, deep_android=False)
            if snap.mode == "xnuloader":
                ok = True
                break
            time.sleep(1.0)
        if not ok:
            raise CommandError("已发送 return，但 150 秒内没有看到 xnuloader。内核可能还在收尾；可稍等后点「检测详情」。")
        self.logger.log("OK", "内核已交回加载器（xnuloader 在线）")
        if reboot_device:
            fb = self.paths.resolve("fastboot")
            if fb.exists and fb.path:
                stream_subprocess(
                    [str(fb.path), "-s", XNU_LOADER_SERIAL, "reboot"],
                    self.logger,
                    cancel_event,
                    timeout=20.0,
                    tag="REBOOT",
                )

    # --- Unified iOS live-debug dispatchers: pick the transport from the current device mode -----------

    def ios_fetch_log(self, cancel_event: Optional[threading.Event] = None) -> Path:
        """Fetch the iOS kernel log from whichever transport is connected (xnuloader oem log or USB console log)."""
        snap = probe_devices(self.paths, deep_android=False)
        if snap.mode == "xnuloader":
            return self.xnu_fetch_log(cancel_event)
        if snap.mode in USB_IOS_MODES:
            return self.usb_serial_fetch_log(cancel_event)
        raise CommandError("当前没有连接可用的 iOS 调试通道：需要在 XNU Loader (xnuloader) 或 iOS USB 串口模式（USB 串口 Console / USB 串口 + MTP）。")

    def ios_capture_screenshot(self, cancel_event: Optional[threading.Event] = None) -> Path:
        """Capture the iOS screen: oem screenshot on xnuloader, or the USB console's shot in USB modes."""
        snap = probe_devices(self.paths, deep_android=False)
        if snap.mode == "xnuloader":
            return self.xnu_capture_screenshot(cancel_event)
        if snap.mode in USB_IOS_MODES:
            return self.usb_serial_capture_screenshot(cancel_event)
        raise CommandError("当前没有连接可用的 iOS 调试通道：需要在 XNU Loader (xnuloader) 或 iOS USB 串口模式（USB 串口 Console / USB 串口 + MTP）。")

    def ios_stop_or_reboot(self, reboot_device: bool = False, cancel_event: Optional[threading.Event] = None) -> None:
        """Stop the running iOS (oem stop on xnuloader, USB serial return on USB modes), optionally reboot."""
        snap = probe_devices(self.paths, deep_android=False)
        if snap.mode == "xnuloader":
            self.xnu_stop_and_reboot(reboot_device, cancel_event)
            return
        if snap.mode in USB_IOS_MODES:
            self.usb_serial_return(reboot_device, cancel_event)
            return
        raise CommandError("当前没有连接可用的 iOS 调试通道：需要在 XNU Loader (xnuloader) 或 iOS USB 串口模式（USB 串口 Console / USB 串口 + MTP）。")

    # --- 分区表快照与还原 -------------------------------------------------------

    def _require_android_root(self) -> Tuple[Path, str]:
        """Return (adb path, serial) or raise with the reason the phone cannot be used."""
        adb = self.paths.resolve("adb").path
        if adb is None:
            raise CommandError("缺少 adb.exe")
        snap = probe_devices(self.paths, deep_android=True)
        if snap.mode != "android":
            raise CommandError("此操作需要在 Android 下进行（先开机回到系统并连上 USB 调试）。")
        if not snap.has_root:
            raise CommandError("未获得 root 权限，无法读写分区表。请先安装 KernelSU/Magisk 并授予 root。")
        return adb, snap.serial

    def gpt_snapshot(
        self,
        label: str,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> Tuple[Path, Path]:
        """Dump both GPT copies, validate them, and keep them as `<label>` for later comparison."""
        from core import gpt

        adb, serial = self._require_android_root()
        if progress_cb:
            progress_cb(15, f"读取磁盘大小与分区表（{label}）...")
        dest = BACKUPS_DIR / "gpt"
        primary, backup = gpt.dump(adb, serial, dest, label)
        if progress_cb:
            progress_cb(70, "校验两份分区表...")
        p = gpt.load(primary)
        b = gpt.load(backup)
        if not p.ok:
            raise CommandError("主表校验失败：" + "；".join(p.problems) + "（快照不可用于还原）")
        if not b.ok:
            raise CommandError("备份表校验失败：" + "；".join(b.problems) + "（快照不可用于还原）")
        same = [(e.index, e.name, e.first_lba, e.last_lba) for e in p.entries] == \
               [(e.index, e.name, e.first_lba, e.last_lba) for e in b.entries]
        if not same:
            raise CommandError("主表与备份表的条目不一致，快照不可信，请勿用于还原。")
        userdata = p.by_name("userdata")
        darwin = p.by_name("darwin")
        self.logger.log("OK", f"GPT 快照已保存（{label}）：{primary.name}")
        self.logger.log(
            "INFO",
            f"分区 {len(p.entries)} 个；"
            f"userdata={f'{userdata.first_lba}..{userdata.last_lba}' if userdata else '无'}；"
            f"darwin={f'{darwin.first_lba}..{darwin.last_lba}' if darwin else '无'}",
        )
        if progress_cb:
            progress_cb(100, "快照完成")
        return primary, backup

    def gpt_verify(
        self,
        against: str = "post",
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> List[str]:
        """Compare the live table with a saved snapshot and print the differences."""
        from core import gpt

        adb, serial = self._require_android_root()
        dest = BACKUPS_DIR / "gpt"
        candidates = sorted(dest.glob(f"gpt-{serial}-{against}-primary.bin"))
        if not candidates:
            raise CommandError(f"找不到 {against} 快照，请先生成快照。")
        saved = gpt.load(candidates[-1])
        if not saved.ok:
            raise CommandError("快照本身校验未通过，不能作为比对基准。")
        if progress_cb:
            progress_cb(30, "读取当前分区表...")
        primary, _ = gpt.dump(adb, serial, dest, "current")
        live = gpt.load(primary)
        if not live.ok:
            raise CommandError("当前分区表校验未通过：" + "；".join(live.problems))
        changes = gpt.diff(saved, live)
        if not changes:
            self.logger.log("OK", f"当前分区表与 {against} 快照完全一致")
        else:
            for line in changes:
                self.logger.log("INFO", f"差异 {line}")
        if progress_cb:
            progress_cb(100, "比对完成")
        return changes

    def gpt_restore(
        self,
        confirm: str,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> None:
        """Write a saved pre-carve snapshot back, verifying before and after.

        Writing the partition table is the one operation here that can leave a phone unable
        to boot. It therefore requires an explicit confirmation word, refuses without a
        validated snapshot, and reads the table back before anything is rebooted.
        """
        from core import gpt

        if confirm != "RESTORE":
            raise CommandError("未确认：请传入 confirm=\"RESTORE\"。")
        adb, serial = self._require_android_root()
        dest = BACKUPS_DIR / "gpt"
        pres = sorted(dest.glob(f"gpt-{serial}-pre-primary.bin"))
        if not pres:
            raise CommandError("没有 pre 快照（划分前的分区表），不能还原。请先补一份。")
        target = gpt.load(pres[-1])
        if not target.ok:
            raise CommandError("pre 快照校验未通过，拒绝写回：" + "；".join(target.problems))
        if target.by_name("darwin") is not None:
            raise CommandError("这份 pre 快照里已经含 darwin 分区，它不是划分前的状态，拒绝写回。")

        if progress_cb:
            progress_cb(25, "写回前再存一份当前快照（回滚点）...")
        self.gpt_snapshot("rollback", cancel_event, progress_cb)

        # Android cannot write the whole disk: baseband_guard refuses every
        # userspace write to /dev/block/sda whatever the SELinux mode, so sgdisk
        # is not an option here. The RAM UEFI writer is the channel that works,
        # and it takes the same GPTW packet the carve path already uses.
        from core import carve

        fb = self.paths.resolve("fastboot").path
        if fb is None:
            raise CommandError("缺少 fastboot.exe")
        if not carve.GPT_WRITE_IMG.is_file():
            raise CommandError(
                "缺少 images\\boot-lmi-gpt-write.img（UEFI 写盘镜像），无法写回分区表。"
            )

        if progress_cb:
            progress_cb(55, "通过 UEFI 写回 pre 分区表...")
        work = dest
        # The packet's old_* halves must be what the disk holds now, and its
        # new_* halves the snapshot being restored.
        old_head, old_tail = carve.read_current_copies(str(adb), serial, work)
        (work / "gpt-head.new").write_bytes(pres[-1].read_bytes())
        backup_src = sorted(dest.glob(f"gpt-{serial}-pre-backup.bin"))
        if not backup_src:
            raise CommandError("pre 快照缺少备份表副本，拒绝写回（只有一半的表是坏的）。")
        (work / "gpt-tail.new").write_bytes(backup_src[-1].read_bytes())

        try:
            carve.write_table_via_uefi(str(fb), str(adb), serial, work, self.logger.log)
        finally:
            # The writer runs in RAM and stays there until told to leave; without
            # this every path out of the block above strands the phone in it.
            # (A second call after a successful write is harmless: the loader is
            # gone by then and the command just fails into the log.)
            self._reboot_from_loader(Path(str(fb)))

        if progress_cb:
            progress_cb(75, "等待 Android 上线并回读校验...")
        self._wait_android_adb(Path(str(adb)), cancel_event, timeout=300.0)
        adb2, serial2 = self._require_android_root()
        primary, _ = gpt.dump(adb2, serial2, dest, "after-restore")
        after = gpt.load(primary)
        if not after.ok:
            raise CommandError("写回后分区表校验失败！请立刻用 rollback 快照再写一次，不要重启。")
        if after.by_name("darwin") is not None:
            raise CommandError("写回后 darwin 仍然存在，还原未生效。请勿重启。")
        self.logger.log("OK", "分区表已还原，darwin 条目已消失；接下来可重启并扩回 userdata 文件系统")
        if progress_cb:
            progress_cb(100, "分区表还原完成")

    # --- 一键还原 -------------------------------------------------------------

    def restore_factory(
        self,
        confirm: str,
        do_partition: bool = True,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> List[str]:
        """Put the phone back the way it was before the port was installed.

        Order matters and is not the obvious one. The partition table is written first,
        because once darwin is gone its offline boot slot is gone with it; recovery --
        which holds the loader -- is overwritten afterwards, from the stock bootloader
        we are already standing in.

        Steps that cannot run (no pre snapshot, no stock recovery image) are skipped and
        reported rather than silently ignored.
        """
        if confirm != "RESTORE":
            raise CommandError("未确认：一键还原需要 confirm=\"RESTORE\"。")
        done: List[str] = []
        skipped: List[str] = []

        adb = self.paths.resolve("adb").path
        fb = self.paths.resolve("fastboot").path
        if adb is None or fb is None:
            raise CommandError("缺少 adb.exe 或 fastboot.exe")

        # Same courtesy as the install: a phone sitting in fastboot is one
        # reboot away from being usable, so take it there instead of refusing.
        self._ensure_android(Path(str(adb)), Path(str(fb)), cancel_event, progress_cb)
        adb, serial = self._require_android_root()
        snap = probe_devices(self.paths, deep_android=True)
        if snap.mode != "android":
            raise CommandError("一键还原需要先回到 Android（正常开机）并连接 USB 调试。")
        if not snap.has_root:
            raise CommandError("未获得 root 权限，无法还原分区表。请先授予 root 后再执行。")

        from core import carve as _carve

        try:
            android_ver = int(str(snap.android_version or "").strip().split(".")[0])
        except ValueError:
            android_ver = 0
        if android_ver <= 0:
            android_ver = _carve.android_release(str(adb), snap.serial)
        if android_ver > 0:
            rec_hint = _carve.find_temp_recovery(APP_DIR, android_ver)
            hint_name = rec_hint.name if rec_hint is not None else "无"
            branch = "低于 11（使用旧版 TWRP）" if android_ver < 11 else "Android 11 及以上（使用 A17 FBEv2 版 TWRP）"
            self.logger.log("INFO", f"还原前系统版本判断：Android {android_ver} -> {branch}（匹配 {hint_name}）")
        else:
            self.logger.log("WARN", "未能读取到 Android 版本号，扩容时将默认优先使用新版 TWRP。")

        if progress_cb:
            progress_cb(10, "卸载 Android 侧的双系统切换模块...")
        # adb shell hands the rest of the line to /system/bin/sh on the phone, so
        # the parentheses reach that outer shell and are a syntax error. Keep the
        # whole thing as one argument and let a single sh inside su parse it; the
        # removal is best-effort, so a missing module is not a failure.
        uninstall = (
            "if command -v ksud >/dev/null 2>&1; then "
            "ksud module uninstall hakios_ios_switch 2>/dev/null; "
            "elif command -v magisk >/dev/null 2>&1; then "
            "rm -rf /data/adb/modules/hakios_ios_switch; "
            "else "
            "rm -rf /data/adb/modules/hakios_ios_switch; "
            "fi; echo uninstall-done"
        )
        # adb shell joins its arguments and hands them to the device's sh, which
        # parses them again. A compound command therefore has to arrive as ONE
        # quoted word -- "su -c <unquoted>" dies with "syntax error: unexpected
        # then" because the outer sh sees the body first. Single quotes are what
        # survived on the device; the body itself contains no single quote.
        try:
            stream_subprocess(
                [str(adb), "-s", snap.serial, "shell", "su", "-c", "'%s'" % uninstall],
                self.logger, cancel_event, timeout=30.0, tag="UNINSTALL-KSU",
            )
        except CommandError as exc:
            self.logger.log("WARN", f"卸载切换模块没有成功（{str(exc)[:120]}），继续还原")
        done.append("已尝试卸载双系统切换模块")

        restored_table = False
        if do_partition:
            pre = sorted((BACKUPS_DIR / "gpt").glob(f"gpt-{snap.serial}-pre-primary.bin"))
            if pre:
                if progress_cb:
                    progress_cb(25, "还原分区表（删除 darwin，把空间还给 userdata）...")
                self.gpt_restore("RESTORE", cancel_event, progress_cb)
                restored_table = True
                done.append("分区表已还原，darwin 已删除")
            else:
                skipped.append(
                    "没有「划分前」的分区表快照，未动分区表 —— 64GB 仍被 darwin 占用"
                )

        if progress_cb:
            progress_cb(55, "重启到小米 Fastboot...")
        subprocess.run([str(adb), "-s", snap.serial, "reboot", "bootloader"], timeout=30)
        fb_serial = self._wait_stock_fastboot(fb, cancel_event)
        assets = self._require_assets("restore_stock")
        if progress_cb:
            progress_cb(70, "刷回原厂 Recovery...")
        stream_subprocess(
            [str(fb), "-s", fb_serial, "flash", "recovery", str(assets["stock_recovery"])],
            self.logger, cancel_event, timeout=120.0, tag="RESTORE-RECOVERY",
        )
        done.append("recovery 分区已恢复原厂")
        self._erase_misc(fb, fb_serial, cancel_event, progress_cb, 82)
        done.append("misc 启动标志已清除")

        if not restored_table:
            if progress_cb:
                progress_cb(88, "清除离线 iOS 启动槽...")
            cam = self.paths.resolve("boot_cam")
            if cam.exists and cam.path is not None:
                stream_subprocess(
                    [str(fb), "-s", fb_serial, "boot", str(cam.path)],
                    self.logger, cancel_event, timeout=60.0, tag="RAM-BOOT-LOADER",
                )
                self._wait_xnuloader(fb, cancel_event)
                stream_subprocess(
                    [str(fb), "-s", XNU_LOADER_SERIAL, "oem", "erase-boot"],
                    self.logger, cancel_event, timeout=60.0, tag="OEM-ERASE-BOOT",
                )
                done.append("离线启动槽已清除")
            else:
                skipped.append("找不到 boot-lmi-cam.img，未能清除离线启动槽")

        # Growing the filesystem back needs /data unmounted, which only a
        # recovery can do. Without one the table is still restored, so this is
        # reported rather than treated as a failed restore.
        grew = False
        if restored_table:
            from core import carve

            # Check first whether the phone already did it. /data is mounted with
            # the `check` flag, so the boot-time fsck.f2fs runs against a
            # partition now larger than its filesystem -- and fsck.f2fs grows in
            # that situation. Observed once: a restore whose grow step aborted
            # still came back with /data at the full partition size. So look
            # before committing to a recovery boot, which costs a minute.
            already = carve.data_matches_partition(str(adb), serial)
            if already:
                self.logger.log("OK", "重启后 /data 已经是分区大小，不需要扩")
                done.append("/data 已是分区大小（开机时自动扩好）")
                grew = True
            else:
                rec = carve.find_temp_recovery(APP_DIR, android_ver)
                if rec is None:
                    skipped.append(
                        "没有随包附带第三方 recovery，/data 未扩容（分区已归还，文件系统仍是旧大小）"
                    )
                else:
                    self.logger.log("INFO", f"已选择临时扩容 recovery：{rec.name}（Android {android_ver or '未知'}）")
                    if progress_cb:
                        progress_cb(90, f"临时启动 {rec.name} 扩容 /data...")
                    try:
                        grew = carve.grow_data(
                            str(fb), str(adb), snap.serial, rec, self.logger.log
                        )
                        if grew:
                            done.append("已把 /data 扩容回分区大小")
                        else:
                            skipped.append("/data 扩容后复核未通过，请手动检查可用空间")
                    except Exception as exc:
                        skipped.append("自动扩容失败：" + str(exc)[:160])

        self.logger.log("OK", "一键还原完成：" + "；".join(done))
        for s in skipped:
            self.logger.log("WARN", s)
        if not grew:
            self.logger.log(
                "INFO",
                "现在可以长按电源键重启。分区已归还给安卓，"
                "但文件系统可能仍是旧大小（把 TWRP 放进 images\\ 可自动扩容）。",
            )
        if progress_cb:
            progress_cb(100, "还原完成" if grew else "还原完成（未扩容）")
        return done + [f"跳过：{s}" for s in skipped]

    def preflight(
        self,
        mode: str,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> List["CheckItem"]:
        """Collect everything that decides whether this mode can run, before it uploads anything.

        The order is deliberate: the cheap local checks first, then the device, then the
        images -- so a missing file or a locked bootloader is named in seconds instead of
        halfway through a 2.8 GB upload.
        """
        items: List[CheckItem] = []
        if progress_cb:
            progress_cb(5, "自检：检查镜像指纹...")
        items.extend(self._preflight_images())

        if progress_cb:
            progress_cb(20, "自检：探测设备...")
        snap = probe_devices(self.paths, deep_android=True, probe_root=mode not in RAM_TEMP_MODES)
        items.append(CheckItem("设备连接", "ok" if snap.mode != "disconnected" else "fail", snap.summary_text))

        if snap.mode == "android_auth":
            items.append(CheckItem("ADB 授权", "fail", "手机未授权电脑调试，请在手机上点「允许」"))
        elif snap.mode == "xnuloader":
            answers = self._loader_answers(self.paths.resolve("fastboot").path)  # type: ignore[arg-type]
            items.append(
                CheckItem(
                    "加载器状态",
                    "ok" if answers else "fail",
                    "XNU Loader 在响应" if answers else "加载器无响应（no link），需长按电源 15 秒强制断电",
                )
            )
        elif snap.mode == "fastboot":
            fb = self.paths.resolve("fastboot").path
            if fb is not None:
                _, prod = _run_quick([str(fb), "-s", snap.serial, "getvar", "product"])
                m = re.search(r"product:\s*(\S+)", prod)
                matched = bool(m) and m.group(1) in SUPPORTED_CODENAMES
                items.append(CheckItem("机型", "ok" if matched else "fail", f"product={(m.group(1) if m else '未知')}"))
                _, unl = _run_quick([str(fb), "-s", snap.serial, "getvar", "unlocked"])
                locked = "unlocked: no" in unl.lower()
                items.append(
                    CheckItem("Bootloader 锁", "fail" if locked else "ok",
                              "未解锁，无法刷写" if locked else "已解锁（锁状态只能在 fastboot 读到）")
                )
        elif snap.mode == "android":
            # Temporary RAM boots only need an unlocked bootloader (checked in stock
            # fastboot), never root -- do not let the Android root probe block them.
            items.extend(self._preflight_android(snap, require_root=mode not in RAM_TEMP_MODES))
        elif snap.mode in USB_IOS_MODES:
            port = snap.usb_mtp_port if snap.mode == "usb_mtp" else snap.usb_console_port
            kind = "USB 串口 + MTP" if snap.mode == "usb_mtp" else "USB 串口 Console"
            items.append(CheckItem(
                "模式前置条件", "fail",
                f"手机正在运行 iOS（{kind}，{port}），不是刷机模式；请先重启到 Android（打开 USB 调试）或 Xiaomi Fastboot。"
                " 若串口 console 在运行，可在串口里输入 return 回到 xnuloader。"
            ))

        if progress_cb:
            progress_cb(80, "自检：汇总...")
        required = set(MODE_REQUIREMENTS.get(mode, ()))
        for item in items:
            if item.state == "fail" and item.name in ("设备连接", "ADB 授权", "机型", "Bootloader 锁"):
                self.logger.log("ERR", f"自检未通过：{item.name} — {item.detail}")
        if required and "fastboot" in required and snap.mode == "disconnected":
            items.append(CheckItem("模式前置条件", "fail", f"{mode} 需要先连上手机"))
        if progress_cb:
            progress_cb(100, "自检完成")
        return items

    def _preflight_images(self) -> List["CheckItem"]:
        from core.image_manifest import failures, verify_images

        results = verify_images(self.paths)
        out: List[CheckItem] = []
        for r in results:
            if r.state == "ok":
                out.append(CheckItem(f"镜像指纹：{r.label}", "ok", r.detail))
            elif r.state == "untracked":
                out.append(CheckItem(f"镜像指纹：{r.label}", "warn", r.detail))
            else:
                out.append(CheckItem(f"镜像指纹：{r.label}", "fail", r.detail))
        bad = failures(results)
        if bad:
            self.logger.log("ERR", f"{len(bad)} 个镜像与清单不符，见下方明细")
        return out

    def _preflight_android(
        self, snap: DeviceSnapshot, require_root: bool = True
    ) -> List["CheckItem"]:
        out: List[CheckItem] = []
        adb = self.paths.resolve("adb").path
        if adb is None:
            return [CheckItem("root", "fail", "缺少 adb.exe")]
        serial = snap.serial

        codename = (snap.product or "").strip()
        if codename:
            out.append(
                CheckItem("机型", "ok" if codename in SUPPORTED_CODENAMES else "fail",
                          f"ro.product.device={codename}")
            )

        rc, level = _run_quick([str(adb), "-s", serial, "shell", "dumpsys", "battery"])
        if rc == 0:
            m = re.search(r"level:\s*(\d+)", level)
            charging = "AC powered: true" in level or "USB powered: true" in level
            pct = int(m.group(1)) if m else -1
            if pct < 0:
                out.append(CheckItem("电量", "warn", "读不到电量"))
            elif pct < 30:
                out.append(CheckItem("电量", "fail", f"{pct}%，低于 30%，刷到一半可能断电"))
            elif pct < 50:
                out.append(CheckItem("电量", "warn", f"{pct}%，建议 50% 以上" + ("（正在充电）" if charging else "")))
            else:
                out.append(CheckItem("电量", "ok", f"{pct}%" + ("（正在充电）" if charging else "")))

        if require_root:
            rc_su, out_su = _run_quick([str(adb), "-s", serial, "shell", "su", "-c", "id"])
            rooted = rc_su == 0 and "uid=0" in out_su
            out.append(
                CheckItem("root 权限", "ok" if rooted else "fail",
                          "已授权" if rooted else "未获得 root：请先安装 KernelSU/Magisk 并授予授权")
            )

            if rooted:
                rc_dw, dw = _run_quick([str(adb), "-s", serial, "shell", "su", "-c", "ls /dev/block/by-name/darwin"])
                has_dw = rc_dw == 0 and "darwin" in dw and "No such file" not in dw
                out.append(
                    CheckItem("darwin 分区", "ok" if has_dw else "warn",
                              "已存在" if has_dw else "不存在：需先划分，或改走「纯内存零写入」模式")
                )
                rc_misc, misc = _run_quick(
                    [str(adb), "-s", serial, "shell", "su", "-c",
                     "'grep -q boot-recovery /dev/block/by-name/misc "
                     "&& echo FOUND || echo CLEAN'"]
                )
                dirty = rc_misc == 0 and "FOUND" in misc
                out.append(
                    CheckItem("misc 启动标志", "warn" if dirty else "ok",
                              "残留 boot-recovery：重启可能被带回 recovery/iOS，建议先「清除 misc 标志」"
                              if dirty else "干净")
                )
        else:
            # Temporary RAM boots stage everything over fastboot and never write a
            # partition, so root is irrelevant; the only gate is BL unlock, which can
            # only be read once the phone is in stock fastboot.
            out.append(CheckItem("root 权限", "skip", "临时试用不需要 root（跳过检测）"))
            out.append(CheckItem("Bootloader 锁", "skip", "进入 Fastboot 后检测 unlocked（临时试用只需 BL 已解锁）"))
        out.append(CheckItem("离线启动槽", "skip", "只能在加载器里检查，Android 下无法读取"))
        return out

    # --- 诊断包 -----------------------------------------------------------------

    def build_diagnostic_package(
        self,
        cancel_event: Optional[threading.Event] = None,
        progress_cb: Optional[ProgressCallback] = None,
    ) -> Path:
        """Collect logs, device state and image fingerprints into one zip for sharing."""
        import platform
        import zipfile
        from core.image_manifest import verify_images

        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        out_dir = SCREENSHOTS_DIR / f"diagnostic_{stamp}"
        out_dir.mkdir(parents=True, exist_ok=True)
        if progress_cb:
            progress_cb(10, "收集会话日志...")

        # 1. what this run logged
        log_path = out_dir / "session.log"
        log_path.write_text("\n".join(self.logger._history) + "\n", encoding="utf-8")

        # 2. device state, as far as each layer can answer
        snap = probe_devices(self.paths, deep_android=True)
        lines = [
            f"time          : {datetime.now().isoformat(timespec='seconds')}",
            f"mode          : {snap.mode}",
            f"serial        : {snap.serial}",
            f"product       : {snap.product or '-'}",
            f"android       : {snap.android_version or '-'}",
            f"has_root      : {snap.has_root}",
            f"has_darwin    : {snap.has_darwin}",
            f"adb devices   : {snap.adb_devices}",
            f"fastboot      : {snap.fastboot_devices}",
            f"python        : {platform.python_version()} on {platform.platform()}",
        ]
        fb = self.paths.resolve("fastboot").path
        if fb is not None:
            target = snap.serial or XNU_LOADER_SERIAL
            for var in ("product", "unlocked", "current-slot", "max-download-size"):
                rc, out = _run_quick([str(fb), "-s", target, "getvar", var], timeout=8.0)
                lines.append(f"getvar {var:<18}: rc={rc} {out.splitlines()[0] if out else ''}")
        (out_dir / "device.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")

        if progress_cb:
            progress_cb(35, "收集镜像指纹...")
        fp = verify_images(self.paths)
        (out_dir / "images.txt").write_text(
            "\n".join(f"[{r.state}] {r.label}: {r.detail}".replace("\n", " | ") for r in fp) + "\n",
            encoding="utf-8",
        )

        # 3. the kernel ring buffer, if the loader is up
        if snap.mode == "xnuloader" and fb is not None:
            if progress_cb:
                progress_cb(55, "抓取加载器日志...")
            try:
                self.xnu_fetch_log(cancel_event=cancel_event)
                newest = max(LOGS_DIR.glob("*.log"), key=lambda p: p.stat().st_mtime, default=None)
                if newest is not None:
                    (out_dir / "loader.log").write_bytes(newest.read_bytes())
            except Exception as exc:  # the package is still useful without it
                (out_dir / "loader.log").write_text(f"oem log 失败：{exc}\n", encoding="utf-8")

        if progress_cb:
            progress_cb(75, "打包...")
        zip_path = SCREENSHOTS_DIR / f"diagnostic_{stamp}.zip"
        with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as zf:
            for f in sorted(out_dir.rglob("*")):
                if f.is_file():
                    zf.write(f, f.relative_to(out_dir))
        if progress_cb:
            progress_cb(100, "诊断包已生成")
        self.logger.log("OK", f"诊断包：{zip_path}")
        return zip_path
