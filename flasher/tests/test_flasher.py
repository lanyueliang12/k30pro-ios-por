"""Automated offline verification suite for K30 Pro iOS Flasher."""

from __future__ import annotations

import json
import socket
import sys
import tempfile
import tkinter as tk
import unittest
import urllib.error
import urllib.request
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from core.device_ops import (  # noqa: E402
    FlasherWorkflows,
    SessionLogger,
    bgrx_to_png,
    parse_adb_devices,
    parse_fastboot_devices,
    stream_subprocess,
)
from core.lan_server import LanFileServer, get_local_ipv4_addresses  # noqa: E402
from core.tool_paths import PathManager, format_size  # noqa: E402
from ui.main_window import FlasherMainWindow  # noqa: E402


class TestTransferProgress(unittest.TestCase):
    """The upload progress must reach the log/UI without a phone attached."""

    def test_percent_callback_from_carriage_returns(self) -> None:
        import sys as _sys
        import tempfile

        with tempfile.TemporaryDirectory() as tmp:
            logger = SessionLogger(log_dir=Path(tmp))
            seen = []
            script = (
                "import sys;"
                "sys.stdout.write('Sending (12 KB)\\r');"
                "sys.stdout.write('  25%\\r');"
                "sys.stdout.write('  75%\\r');"
                "sys.stdout.write(' 100%\\r\\nOKAY\\n');"
                "sys.stdout.flush()"
            )
            rc, _ = stream_subprocess(
                [_sys.executable, "-c", script],
                logger,
                timeout=30.0,
                tag="FAKE-STAGE",
                progress=lambda p: seen.append(p),
            )
            self.assertEqual(rc, 0)
            self.assertEqual(seen, [25, 75, 100])
            # The raw percentage fastboot printed also reaches the log for a human.
            text = (Path(tmp) / logger.log_file.name).read_text(encoding="utf-8")
            self.assertIn("25%", text)

    def test_stage_reports_only_a_heartbeat(self) -> None:
        """The upload log shows a five-second heartbeat: no percentage, no size, no speed."""
        import sys as _sys
        import tempfile

        import core.device_ops as ops

        with tempfile.TemporaryDirectory() as tmp:
            logger = SessionLogger(log_dir=Path(tmp))
            target = Path(tmp) / "payload.bin"
            target.write_bytes(b"\0" * (4 << 20))

            def fake_stream(*args, **kwargs):
                prog = kwargs.get("progress")
                if prog:
                    for pct in (25, 55, 100):
                        prog(pct)
                return 0, ""

            original = ops.stream_subprocess
            ops.stream_subprocess = fake_stream  # type: ignore[assignment]
            try:
                wf = FlasherWorkflows(PathManager(config_path=Path(tmp) / "c.json"), logger)
                wf._device_alive = lambda *a, **k: True  # type: ignore[assignment]
                wf._stage_with_retry(Path("fastboot.exe"), target, "STAGE-TEST")
            finally:
                ops.stream_subprocess = original  # type: ignore[assignment]

            text = (Path(tmp) / logger.log_file.name).read_text(encoding="utf-8")
            self.assertIn("上传完成", text)
            prog_lines = [ln for ln in text.splitlines() if "[PROG]" in ln or "[OK  ]" in ln]
            self.assertTrue(prog_lines)
            for line in prog_lines:
                self.assertNotIn("%", line, f"percentage leaked into: {line}")
                self.assertNotIn("MB/s", line, f"a speed was computed anyway: {line}")
                self.assertNotIn("已传输", line, f"a transferred size was computed: {line}")

    def test_no_absurd_speed_on_instant_transfer(self) -> None:
        """A sub-second upload must not print a five-digit MB/s figure."""
        import sys as _sys
        import tempfile

        with tempfile.TemporaryDirectory() as tmp:
            logger = SessionLogger(log_dir=Path(tmp))
            import core.device_ops as ops

            target = Path(tmp) / "payload.bin"
            target.write_bytes(b"\0" * (2 << 20))

            calls = {"n": 0}

            def fake_stream(*args, **kwargs):
                calls["n"] += 1
                prog = kwargs.get("progress")
                if prog:
                    prog(100)
                return 0, ""

            original = ops.stream_subprocess
            ops.stream_subprocess = fake_stream  # type: ignore[assignment]
            try:
                wf = FlasherWorkflows(PathManager(config_path=Path(tmp) / "c.json"), logger)
                wf._device_alive = lambda *a, **k: True  # type: ignore[assignment]
                wf._stage_with_retry(Path("fastboot.exe"), target, "STAGE-TEST")
            finally:
                ops.stream_subprocess = original  # type: ignore[assignment]

            text = (Path(tmp) / logger.log_file.name).read_text(encoding="utf-8")
            self.assertIn("上传完成", text)
            self.assertNotIn("MB/s", text, "no speed should be computed for the transfer")

    def test_percent_parser_is_lenient(self) -> None:
        from core.device_ops import _percent_in

        self.assertEqual(_percent_in("  45%"), 45)
        self.assertEqual(_percent_in("100% done"), 100)
        self.assertIsNone(_percent_in("no number here"))
        self.assertIsNone(_percent_in("250%"))


class TestGptModule(unittest.TestCase):
    """The partition-table logic must be verifiable without a phone attached."""

    @staticmethod
    def build_gpt(entries):
        """Minimal but valid GPT: header + 128 entries with correct CRCs."""
        import binascii
        import struct

        n, esz = 128, 128
        arr = bytearray(n * esz)
        for idx, (name, first, last, tguid, uguid) in enumerate(entries):
            e = bytearray(esz)
            e[0:16] = tguid
            e[16:32] = uguid
            struct.pack_into("<QQQ", e, 32, first, last, 0)
            enc = name.encode("utf-16-le")[:72]
            e[56:56 + len(enc)] = enc
            arr[idx * esz:(idx + 1) * esz] = e
        ents_crc = binascii.crc32(bytes(arr)) & 0xFFFFFFFF

        hdr = bytearray(92)
        hdr[0:8] = b"EFI PART"
        struct.pack_into("<III", hdr, 8, 0x00010000, 92, 0)
        struct.pack_into("<QQQQ", hdr, 24, 1, 33, 34, 111_669_806)
        hdr[56:72] = bytes(range(16))
        struct.pack_into("<QIII", hdr, 72, 2, n, esz, ents_crc)
        crc = binascii.crc32(bytes(hdr)) & 0xFFFFFFFF
        struct.pack_into("<I", hdr, 16, crc)
        return bytes(hdr) + bytes(arr)

    def test_parse_validate_and_diff(self) -> None:
        import struct

        from core import gpt

        zero = bytes(16)
        user_t = bytes.fromhex("0b8b6f83" "e6f1" "4a4f" + "a1b2" + "c3d4e5f60718")
        before_raw = self.build_gpt([("userdata", 1000, 5000, user_t, zero)])
        before = gpt.parse(before_raw)
        self.assertTrue(before.ok, before.problems)
        self.assertEqual(len(before.entries), 1)
        self.assertEqual(before.by_name("userdata").blocks, 4001)
        self.assertIsNone(before.by_name("darwin"))

        after_raw = self.build_gpt([
            ("userdata", 1000, 3000, user_t, zero),
            ("darwin", 3001, 5000, gpt.DARWIN_TYPE, gpt.DARWIN_UNIQ),
        ])
        after = gpt.parse(after_raw)
        self.assertTrue(after.ok, after.problems)
        self.assertIsNotNone(after.by_name("darwin"))
        only_carve, changes = gpt.compare_tables(before, after)
        self.assertTrue(only_carve, changes)

        # A change that is neither "darwin appears" nor "userdata grows" must be rejected.
        odd_raw = self.build_gpt([
            ("userdata", 900, 3000, user_t, zero),
            ("darwin", 3001, 5000, gpt.DARWIN_TYPE, gpt.DARWIN_UNIQ),
        ])
        clean, _ = gpt.compare_tables(before, gpt.parse(odd_raw))
        self.assertFalse(clean)

        # Flip one byte of the entries array: the CRC check has to notice.
        broken = bytearray(before_raw)
        broken[92 + 40] ^= 0xFF
        self.assertFalse(gpt.parse(bytes(broken)).entries_crc_ok)

        # And a header that is not a header at all.
        with self.assertRaises(gpt.GptError):
            gpt.parse(b"not a gpt at all" + b"\0" * 200)

    def test_diff_reports_the_two_expected_lines(self) -> None:
        from core import gpt

        zero = bytes(16)
        user_t = bytes.fromhex("0b8b6f83" "e6f1" "4a4f" + "a1b2" + "c3d4e5f60718")
        a = gpt.parse(self.build_gpt([("userdata", 1000, 5000, user_t, zero)]))
        b = gpt.parse(self.build_gpt([
            ("userdata", 1000, 3000, user_t, zero),
            ("darwin", 3001, 5000, gpt.DARWIN_TYPE, gpt.DARWIN_UNIQ),
        ]))
        lines = gpt.diff(a, b)
        self.assertEqual(len(lines), 2, lines)
        self.assertTrue(any(l.startswith("+ 新增 darwin") for l in lines))
        self.assertTrue(any(l.startswith("~ userdata") for l in lines))


class TestToolPaths(unittest.TestCase):
    def test_override_persistence_and_validation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            cfg_path = tmp_path / "config.json"
            dummy_boot = tmp_path / "boot-lmi-cam.img"
            dummy_boot.write_bytes(b"A" * 600_000)

            pm = PathManager(config_path=cfg_path)
            pm.set_override("boot_cam", str(dummy_boot))

            pm2 = PathManager(config_path=cfg_path)
            res = pm2.resolve("boot_cam")
            self.assertTrue(res.exists)
            self.assertTrue(res.valid)
            self.assertEqual(res.source, "override")

            pm2.set_override("ksu_zip", str(tmp_path / "missing.zip"))
            ok, errs, _ = pm2.validate_mode("install_ksu")
            self.assertFalse(ok)
            self.assertTrue(any("ksu-hakios-switch.zip" in e for e in errs))
            self.assertEqual(format_size(1536), "1.50 KB")


class TestLanServer(unittest.TestCase):
    def test_video_can_be_forced_to_download(self) -> None:
        """A phone opens .mp4 in place; ?download=1 must turn it into a save."""
        with tempfile.TemporaryDirectory() as tmp:
            root_dir = Path(tmp) / "share"
            root_dir.mkdir()
            clip = root_dir / "演示 视频.mp4"
            clip.write_bytes(b"\0" * 4096)

            srv = LanFileServer(
                root_dir=root_dir, host="127.0.0.1", port=0, allow_upload=False,
                log_callback=lambda lvl, msg: None,
            )
            port = srv.start()
            try:
                base = f"http://127.0.0.1:{port}"
                quoted = urllib.parse.quote(clip.name)

                with urllib.request.urlopen(f"{base}/{quoted}") as resp:
                    self.assertEqual(resp.status, 200)
                    self.assertIn("inline", resp.headers.get("Content-Disposition", ""))

                with urllib.request.urlopen(f"{base}/{quoted}?download=1") as resp:
                    self.assertEqual(resp.status, 200)
                    self.assertIn("attachment", resp.headers.get("Content-Disposition", ""))

                with urllib.request.urlopen(f"{base}/") as resp:
                    body = resp.read().decode("utf-8")
                    self.assertIn("?download=1", body)
                    self.assertIn("下载", body)
            finally:
                srv.stop()

    def test_range_directory_upload_and_traversal_block(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root_dir = Path(tmp) / "share"
            root_dir.mkdir()
            secret = Path(tmp) / "secret.txt"
            secret.write_text("TOP_SECRET", encoding="utf-8")

            sample = root_dir / "Filza_测试包.ipa"
            payload = b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
            sample.write_bytes(payload)

            logs = []
            srv = LanFileServer(
                root_dir=root_dir,
                host="127.0.0.1",
                port=0,
                allow_upload=True,
                log_callback=lambda lvl, msg: logs.append((lvl, msg)),
            )
            port = srv.start()
            try:
                base = f"http://127.0.0.1:{port}"

                # 1. Directory HTML + favicon 204
                with urllib.request.urlopen(f"{base}/") as resp:
                    self.assertEqual(resp.status, 200)
                    body = resp.read().decode("utf-8")
                    self.assertIn("Filza_测试包.ipa", body)
                    self.assertIn("IPA 应用包", body)
                with urllib.request.urlopen(f"{base}/favicon.ico") as resp:
                    self.assertEqual(resp.status, 204)

                # 2. Range 206 partial download
                req = urllib.request.Request(
                    f"{base}/Filza_%E6%B5%8B%E8%AF%95%E5%8C%85.ipa",
                    headers={"Range": "bytes=10-19"},
                )
                with urllib.request.urlopen(req) as resp:
                    self.assertEqual(resp.status, 206)
                    self.assertEqual(resp.headers.get("Content-Range"), f"bytes 10-19/{len(payload)}")
                    self.assertEqual(resp.read(), payload[10:20])

                # 3. Path traversal blocked
                for bad_path in ("/../secret.txt", "/%2e%2e/secret.txt"):
                    with self.assertRaises(urllib.error.HTTPError) as ctx:
                        urllib.request.urlopen(f"{base}{bad_path}")
                    self.assertEqual(ctx.exception.code, 403)

                # 4. Multipart upload with traversal filename sanitization
                boundary = "----TestBoundary12345"
                multipart = (
                    f"--{boundary}\r\n"
                    'Content-Disposition: form-data; name="file"; filename="../../demo.deb"\r\n'
                    "Content-Type: application/octet-stream\r\n\r\n"
                    "DEB_CONTENT"
                    f"\r\n--{boundary}--\r\n"
                ).encode("utf-8")
                up_req = urllib.request.Request(
                    f"{base}/upload",
                    data=multipart,
                    headers={
                        "Content-Type": f"multipart/form-data; boundary={boundary}",
                        "Accept": "application/json",
                    },
                    method="POST",
                )
                with urllib.request.urlopen(up_req) as resp:
                    self.assertEqual(resp.status, 200)
                    up_json = json.loads(resp.read().decode("utf-8"))
                    self.assertEqual(up_json["saved"], ["demo.deb"])

                saved_file = root_dir / "_uploads" / "demo.deb"
                self.assertTrue(saved_file.is_file())
                self.assertEqual(saved_file.read_bytes(), b"DEB_CONTENT")
                self.assertTrue(any("demo.deb" in msg for _, msg in logs))
                self.assertIsInstance(get_local_ipv4_addresses(), list)
            finally:
                srv.stop()


class TestDeviceOpsAndWorkflows(unittest.TestCase):
    def test_parsers_and_bgrx_png(self) -> None:
        adb_out = "List of devices attached\nTESTSERIAL\tdevice\n* daemon started\n"
        self.assertEqual(parse_adb_devices(adb_out), [("TESTSERIAL", "device")])
        fb_out = "TESTSERIAL\tfastboot\nxnuloader\tfastboot\n"
        self.assertEqual(
            parse_fastboot_devices(fb_out),
            [("TESTSERIAL", "fastboot"), ("xnuloader", "fastboot")],
        )

        # 2x2 BGRX framebuffer (pitch=12 with padding) -> PNG
        with tempfile.TemporaryDirectory() as tmp:
            raw = (
                b"\x00\x00\xff\xff" + b"\x00\xff\x00\xff" + b"\xaa\xaa\xaa\xaa"
                + b"\xff\x00\x00\xff" + b"\xff\xff\xff\xff" + b"\xaa\xaa\xaa\xaa"
            )
            png_path = Path(tmp) / "shot.png"
            w, h = bgrx_to_png(raw, 2, 2, 12, png_path)
            self.assertEqual((w, h), (2, 2))
            self.assertTrue(png_path.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))

    def test_usb_ios_modes_are_recognized(self) -> None:
        """CDC-ACM console (1209:0001) and composite MTP+serial (1209:0003) show up as modes."""
        from core import device_ops

        class _Port:
            def __init__(self, device, vid, pid, hwid):
                self.device = device
                self.vid = vid
                self.pid = pid
                self.hwid = hwid

        fake_ports = [
            _Port("COM7", 0x1209, 0x0001, "USB VID:PID=1209:0001 SER=0"),
            _Port("COM10", 0x1209, 0x0003, "USB VID:PID=1209:0003 SER=0"),
        ]
        with mock.patch.object(device_ops, "_present_serial_ports", return_value=fake_ports):
            self.assertEqual(
                device_ops._probe_usb_ios_ports(), {"console": "COM7", "mtp": "COM10"}
            )

        class _DummyPaths:
            def resolve(self, key):
                return mock.Mock(exists=True, path=Path(sys.executable))

        with mock.patch.object(device_ops, "_run_quick", return_value=(0, "")), \
             mock.patch.object(device_ops, "_probe_usb_ios_ports", return_value={"console": "COM7"}):
            snap = device_ops.probe_devices(_DummyPaths())
            self.assertEqual(snap.mode, "usb_console")
            self.assertEqual(snap.usb_console_port, "COM7")
            self.assertIn("COM7", snap.summary_text)
        with mock.patch.object(device_ops, "_run_quick", return_value=(0, "")), \
             mock.patch.object(device_ops, "_probe_usb_ios_ports", return_value={"mtp": "COM10"}):
            snap = device_ops.probe_devices(_DummyPaths())
            self.assertEqual(snap.mode, "usb_mtp")
            self.assertEqual(snap.usb_mtp_port, "COM10")
            self.assertIn("COM10", snap.summary_text)

    def test_usb_serial_log_fetch(self) -> None:
        from core import device_ops

        class _FakeSerial:
            def __init__(self, *a, **k):
                self.chunks = [
                    b"usb> log\r\nusb: the kernel's log from its start:\r\nold line\r\n",
                    b"usb: (end of what the kernel keeps; the rest was sent as it came)\r\n",
                ]
                self.writes = []

            def reset_input_buffer(self):
                pass

            def write(self, b):
                self.writes.append(b)

            def flush(self):
                pass

            def read(self, n):
                return self.chunks.pop(0) if self.chunks else b""

            def close(self):
                pass

        with tempfile.TemporaryDirectory() as tmp:
            log_dir = Path(tmp)
            logger = SessionLogger(log_dir=log_dir / "logs")
            wf = FlasherWorkflows(device_ops.PathManager(), logger)
            holder = {}

            def _factory(*a, **k):
                holder["s"] = _FakeSerial(*a, **k)
                return holder["s"]

            with mock.patch.object(device_ops, "LOGS_DIR", log_dir), \
                 mock.patch.object(device_ops.FlasherWorkflows, "_usb_serial_port", return_value="COM10"), \
                 mock.patch("serial.Serial", side_effect=_factory):
                out = wf.usb_serial_fetch_log()
            self.assertEqual(holder["s"].writes[0], b"log\r")
            self.assertTrue(out.exists())
            self.assertTrue(out.name.startswith("usb_serial_timeline_"))
            blob = out.read_text(encoding="utf-8", errors="replace")
            self.assertIn("old line", blob)
            self.assertTrue(any(log_dir.glob("usb_serial_log_*.log")))

            with mock.patch.object(device_ops, "probe_devices", return_value=mock.Mock(mode="usb_mtp", usb_mtp_port="COM10", usb_console_port="")):
                self.assertEqual(wf._usb_serial_port(), "COM10")
            with mock.patch.object(device_ops, "probe_devices", return_value=mock.Mock(mode="usb_console", usb_mtp_port="", usb_console_port="COM7")):
                self.assertEqual(wf._usb_serial_port(), "COM7")

    def test_usb_serial_screenshot(self) -> None:
        from core import device_ops

        class _FakeSerial:
            def __init__(self):
                self.data = b"usb> shot 1\r\nSHOT 2 2 6 rgb888 12\n" + bytes([255, 0, 0] * 4) + b"END\n"
                self.reads = 0
                self.writes = []

            def reset_input_buffer(self):
                pass

            def write(self, b):
                self.writes.append(b)

            def flush(self):
                pass

            def read(self, n):
                self.reads += 1
                return self.data if self.reads == 1 else b""

            def close(self):
                pass

        fake = _FakeSerial()
        with tempfile.TemporaryDirectory() as tmp:
            logger = SessionLogger(log_dir=Path(tmp) / "logs")
            wf = FlasherWorkflows(device_ops.PathManager(), logger)
            with mock.patch.object(device_ops, "SCREENSHOTS_DIR", Path(tmp)), \
                 mock.patch.object(device_ops.FlasherWorkflows, "_usb_serial_port", return_value="COM10"), \
                 mock.patch.object(device_ops.FlasherWorkflows, "_open_usb_serial", return_value=fake):
                out = wf.usb_serial_capture_screenshot()
            self.assertEqual(fake.writes[0], b"shot 1\r")
            self.assertTrue(out.exists())
            self.assertTrue(out.name.startswith("ios_usb_"))
            from PIL import Image
            self.assertEqual(Image.open(out).size, (2, 2))

    def test_stream_subprocess_and_mocked_workflows(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            logger = SessionLogger(log_dir=tmp_path / "logs")
            code, out = stream_subprocess(
                [sys.executable, "-c", "print('line1'); import sys; sys.stdout.write('prog 50%\\rline2\\n')"],
                logger,
                tag="PYTEST",
            )
            self.assertEqual(code, 0)
            self.assertIn("line1", out)
            self.assertIn("line2", out)
            exported = logger.export_to(tmp_path / "exported.log")
            self.assertIn("line1", exported.read_text(encoding="utf-8"))

            # Build fake assets for workflow dry-run assertions
            pm = PathManager(config_path=tmp_path / "cfg.json")
            fake_files = {
                "adb": 200_000,
                "fastboot": 200_000,
                "boot_cam": 600_000,
                "boot_offline": 600_000,
                "system_apfs": 500_000_001,
                "cam_apfs": 2_000_000,
                "kernel_xnup": 12_000_000,
                "ksu_zip": 500,
            }
            for key, size in fake_files.items():
                fp = tmp_path / f"{key}.bin"
                with fp.open("wb") as fh:
                    fh.seek(size - 1)
                    fh.write(b"\x00")
                pm.set_override(key, str(fp))

            wf = FlasherWorkflows(pm, logger)
            recorded_cmds = []

            def fake_stream(cmd, *_args, **_kwargs):
                recorded_cmds.append([Path(c).name if i == 0 else c for i, c in enumerate(cmd)])
                return 0, "OKAY"

            with mock.patch("core.device_ops.stream_subprocess", side_effect=fake_stream), mock.patch.object(
                wf, "_enter_xnuloader", return_value="xnuloader"
            ), mock.patch.object(wf, "capture_boot_log", return_value=None):
                wf.run_ram_pure()

            # Verify zero flash writes and exact cp61 pure-RAM order
            flat = [" ".join(c) for c in recorded_cmds]
            self.assertFalse(any("flash " in s or "write-darwin" in s or "write-boot" in s for s in flat))
            self.assertTrue(any(s.endswith("oem ramdisk") for s in flat))
            self.assertTrue(any("oem run 61" in s for s in flat))

            recorded_cmds.clear()
            with mock.patch("core.device_ops.stream_subprocess", side_effect=fake_stream), mock.patch.object(
                wf, "_ensure_android", side_effect=lambda *a, **k: "TESTSERIAL"
            ), mock.patch.object(
                wf, "_enter_stock_fastboot", return_value="TESTSERIAL"
            ), mock.patch.object(wf, "_wait_xnuloader", return_value="xnuloader"):
                wf.run_persist_install(do_backup=False, install_ksu=False, flash_recovery=True, auto_boot_ios=False)

            flat_p = [" ".join(c) for c in recorded_cmds]
            self.assertTrue(any("flash recovery " in s for s in flat_p))
            self.assertFalse(any("flash boot " in s or "flash dtbo " in s for s in flat_p))
            self.assertTrue(any("oem write-darwin" in s for s in flat_p))
            self.assertTrue(any("oem write-boot" in s for s in flat_p))

            recorded_cmds.clear()
            with mock.patch("core.device_ops.stream_subprocess", side_effect=fake_stream), mock.patch.object(
                wf, "_enter_xnuloader", return_value="xnuloader"
            ), mock.patch.object(wf, "capture_boot_log", return_value=None):
                wf.run_persist_update_boot_only()

            flat_u = [" ".join(c) for c in recorded_cmds]
            self.assertTrue(any("oem ramdisk" in s for s in flat_u))
            self.assertTrue(any("oem write-boot" in s for s in flat_u))
            self.assertTrue(any("oem run-offline" in s for s in flat_u))

    def test_temp_ram_boot_does_not_require_root(self) -> None:
        """Temporary RAM boots must pass preflight on a non-rooted Android; persist still fails."""
        from core import device_ops

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            logger = SessionLogger(log_dir=tmp_path / "logs")
            pm = PathManager(config_path=tmp_path / "cfg.json")
            adb = tmp_path / "adb.bin"
            adb.write_bytes(b"x")
            pm.set_override("adb", str(adb))
            wf = FlasherWorkflows(pm, logger)

            snap = device_ops.DeviceSnapshot(
                mode="android", serial="SER1", product="lmi", summary_text="Android 运行中"
            )
            calls = []

            def fake_quick(cmd, timeout=8.0):
                calls.append(list(cmd))
                if "dumpsys" in cmd:
                    return 0, "level: 80\nUSB powered: true"
                if "su" in cmd:
                    return 1, "su: not found"          # no root
                return 1, ""

            with mock.patch.object(device_ops, "probe_devices", return_value=snap), \
                 mock.patch.object(device_ops, "_run_quick", side_effect=fake_quick), \
                 mock.patch.object(device_ops.FlasherWorkflows, "_preflight_images", return_value=[]):
                ram_items = wf.preflight("ram_pure")
                fast_items = wf.preflight("ram_fast")
                self.assertFalse(any("su" in c for c in calls), calls)   # no su probe for RAM modes
                calls.clear()
                persist_items = wf.preflight("persist_full")
                self.assertTrue(any("su" in c for c in calls))          # persist still probes root

            self.assertFalse([i for i in ram_items if i.state == "fail"], ram_items)
            self.assertFalse([i for i in fast_items if i.state == "fail"], fast_items)
            self.assertTrue(any(i.name == "root 权限" and i.state == "skip" for i in ram_items))
            self.assertTrue(any(i.name == "Bootloader 锁" and i.state == "skip" for i in ram_items))
            self.assertEqual(
                next(i for i in persist_items if i.name == "root 权限").state, "fail"
            )

    def test_ram_fast_verify_android_without_root(self) -> None:
        """ram_fast (oem run 64) must not demand root: plain-shell ls may confirm darwin."""
        from core import device_ops

        with tempfile.TemporaryDirectory() as tmp:
            logger = SessionLogger(log_dir=Path(tmp) / "logs")
            wf = FlasherWorkflows(device_ops.PathManager(), logger)

            def fake_quick(cmd, timeout=8.0):
                joined = " ".join(cmd)
                if "getprop" in joined:
                    return 0, "lmi"
                if "su" in cmd:
                    return 1, ""
                if "ls" in cmd and "darwin" in joined:
                    return 0, "/dev/block/by-name/darwin"
                return 1, ""

            with mock.patch.object(device_ops, "_run_quick", side_effect=fake_quick):
                self.assertTrue(
                    wf._verify_android_lmi(Path("adb"), "SER1", require_darwin=True, require_root=False)
                )
            with mock.patch.object(device_ops, "_run_quick", side_effect=fake_quick):
                with self.assertRaises(device_ops.CommandError):
                    wf._verify_android_lmi(Path("adb"), "SER1", require_darwin=True, require_root=True)


class TestGuiSmoke(unittest.TestCase):
    def test_window_instantiation_and_lan_toggle(self) -> None:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            free_port = s.getsockname()[1]

        with tempfile.TemporaryDirectory() as tmp:
            pm = PathManager(config_path=Path(tmp) / "cfg.json")
            pm.lan_dir = str(Path(tmp) / "lan")
            pm.lan_port = free_port
            root = tk.Tk()
            root.withdraw()
            win = None
            try:
                win = FlasherMainWindow(root, paths=pm)
                win._on_toggle_lan_server()
                self.assertTrue(win.lan_server.is_running)
                win._on_toggle_lan_server()
                self.assertFalse(win.lan_server.is_running)
                win._drain_ui_queue()
            finally:
                if win is not None and win.lan_server.is_running:
                    win.lan_server.stop()
                root.destroy()


class TestRecoveryVersionSelection(unittest.TestCase):
    @unittest.skipUnless(
        (ROOT / "images" / "twrp-lmi.img").is_file()
        and (ROOT / "images" / "twrp-lmi-a17-fbev2.img").is_file(),
        "image binaries are not carried by the source repository",
    )
    def test_find_temp_recovery_by_android_version(self) -> None:
        from core import carve

        self.assertEqual(carve.find_temp_recovery(ROOT, 10).name, "twrp-lmi.img")
        self.assertEqual(carve.find_temp_recovery(ROOT, 11).name, "twrp-lmi-a17-fbev2.img")
        self.assertEqual(carve.find_temp_recovery(ROOT, 16).name, "twrp-lmi-a17-fbev2.img")
        self.assertEqual(carve.find_temp_recovery(ROOT, 0).name, "twrp-lmi-a17-fbev2.img")

    def test_frozen_carve_preserves_sys_exit_message(self) -> None:
        from core import carve

        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp) / "fake_carve.py"
            fake.write_text("import sys\nprint('before-exit')\nsys.exit('exact-failure-reason')\n", encoding="utf-8")
            with mock.patch.object(carve, "CARVE_SCRIPT", fake), mock.patch.object(sys, "frozen", True, create=True):
                rc, out = carve._run_carve_script(Path(tmp), 64)
            self.assertEqual(rc, 1)
            self.assertIn("before-exit", out)
            self.assertIn("exact-failure-reason", out)

    def test_metadata_encryption_logs_and_aborts(self) -> None:
        from core import carve

        with tempfile.TemporaryDirectory() as tmp:
            sb = Path(tmp) / "userdata-meta-before.bin"
            sb.write_bytes(b"\xaa" * 4096)
            logged = []
            with mock.patch.object(carve, "_run", return_value=(0, "true\n")):
                with self.assertRaises(carve.CarveError) as ctx:
                    carve._raise_if_non_plain_f2fs(
                        "adb", "SER", sb, "dm-41", "f2fs", lambda lvl, msg: logged.append((lvl, msg))
                    )
            self.assertIn("Metadata 进行了加密", str(ctx.exception))
            self.assertTrue(any(lvl == "ERR" and "Metadata 进行了加密" in msg for lvl, msg in logged))

    def test_gpt_dump_uses_data_local_tmp_not_sdcard(self) -> None:
        from core import gpt

        cmds = []
        pulls = []

        def fake_hidden(cmd, capture_output=False, text=False, timeout=60, **kw):
            s = " ".join(str(x) for x in cmd)
            if "pull" in cmd:
                pulls.append(cmd[cmd.index("pull") + 1])
                Path(cmd[-1]).write_bytes(b"\x00" * (4096 * 8))
                return mock.Mock(returncode=0, stdout="", stderr="")
            cmds.append(s)
            if "/sys/class/block/sda/size" in s:
                return mock.Mock(returncode=0, stdout="122142720\n", stderr="")
            if "dd if=/dev/block/sda" in s:
                return mock.Mock(returncode=0, stdout="records out\n", stderr="")
            return mock.Mock(returncode=0, stdout="", stderr="")

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(
            gpt, "_hidden", side_effect=fake_hidden
        ), mock.patch.object(gpt, "total_sectors", return_value=488570880):
            try:
                gpt.dump(Path("adb"), "SER", Path(tmp), "pre")
            except gpt.GptError:
                pass
        self.assertTrue(pulls)
        self.assertTrue(all(p.startswith("/data/local/tmp/") for p in pulls))
        self.assertTrue(any("chmod 644 /data/local/tmp/.gpt_probe.bin" in c for c in cmds))
        self.assertFalse(any("/sdcard/" in c for c in cmds))

    def _make_carve_fixture(self, work: Path, valid_per_seg_fn) -> None:
        import struct, uuid, zlib

        total_4k = 62_175_232
        part_first = 2_883_584
        part_blocks = 59_291_643
        entries = bytearray(128 * 128)
        u = 0
        entries[u * 128 : u * 128 + 16] = uuid.UUID("11111111-1111-1111-1111-111111111111").bytes_le
        entries[u * 128 + 16 : u * 128 + 32] = uuid.UUID("22222222-2222-2222-2222-222222222222").bytes_le
        struct.pack_into("<QQQ", entries, u * 128 + 32, part_first, part_first + part_blocks - 1, 0)
        entries[u * 128 + 56 : u * 128 + 72] = "userdata".encode("utf-16le")

        ent_crc = zlib.crc32(entries) & 0xFFFFFFFF

        def make_hdr(my_lba: int, alt_lba: int, ent_lba: int) -> bytes:
            h = bytearray(4096)
            struct.pack_into("<8sIIIIQQQQ", h, 0, b"EFI PART", 0x00010000, 92, 0, 0, my_lba, alt_lba, 6, part_first + part_blocks - 1)
            struct.pack_into("<QIII", h, 72, ent_lba, 128, 128, ent_crc)
            struct.pack_into("<I", h, 16, zlib.crc32(h[:92]) & 0xFFFFFFFF)
            return bytes(h)

        head = bytearray(8 * 4096)
        head[4096:8192] = make_hdr(1, total_4k - 1, 2)
        head[8192 : 8192 + len(entries)] = entries
        (work / "gpt-head.bin").write_bytes(bytes(head))

        tail = bytearray(8 * 4096)
        tail[3 * 4096 : 3 * 4096 + len(entries)] = entries
        tail[7 * 4096 : 8 * 4096] = make_hdr(total_4k - 1, 1, total_4k - 5)
        (work / "gpt-tail.bin").write_bytes(bytes(tail))

        sb = bytearray(4096)
        sb_off = 1024
        struct.pack_into("<I", sb, sb_off + 0, 0xF2F52010)
        struct.pack_into("<II", sb, sb_off + 16, 12, 9)
        struct.pack_into("<Q", sb, sb_off + 36, part_blocks)
        segs_main = 115454
        struct.pack_into("<I", sb, sb_off + 68, segs_main)
        struct.pack_into("<I", sb, sb_off + 92, 178688)
        (work / "userdata-meta-before.bin").write_bytes(bytes(sb))

        seg_lines = []
        for s in range(0, segs_main, 6):
            vals = [f"0|{valid_per_seg_fn(seg, segs_main)}" for seg in range(s, min(s + 6, segs_main))]
            seg_lines.append(f"{s} " + " ".join(vals))
        (work / "segment_info-before.txt").write_text("\n".join(seg_lines) + "\n", encoding="utf-8")

    def test_carve_script_allows_tail_relocation_when_data_fits(self) -> None:
        from core import carve

        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            self._make_carve_fixture(work, lambda seg, segs_main: 10 if seg >= segs_main - 6 else 0)
            rc, out = carve._run_carve_script(work, 64)
            self.assertEqual(rc, 0, out)
            self.assertIn("F2FS_IOC_RESIZE_FS will relocate", out)
            self.assertTrue((work / "gpt-head.new").is_file())

    def test_carve_script_rejects_when_valid_data_exceeds_target(self) -> None:
        from core import carve

        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            # Fill every segment almost full (~220 GiB valid data), shrinking by 64 GiB (~162 GiB target) must fail.
            self._make_carve_fixture(work, lambda seg, segs_main: 500)
            rc, out = carve._run_carve_script(work, 64)
            self.assertNotEqual(rc, 0)
            self.assertIn("does not fit into", out)

    def test_grow_data_verifies_partition_size_instead_of_df_bang(self) -> None:
        from core import carve

        logged = []
        with mock.patch.object(carve, "_hidden", return_value=mock.Mock(returncode=1, stdout="resize err\n", stderr="")), \
             mock.patch.object(carve, "_wait_fastboot", return_value=True), \
             mock.patch.object(carve, "_wait_adb_any", return_value=True), \
             mock.patch.object(carve, "_wait_android_boot", return_value=True), \
             mock.patch.object(carve, "_run", return_value=(0, "/dev/block/dm-5 162G 10G 152G 6% /data\n")), \
             mock.patch.object(carve, "data_matches_partition", return_value=False):
            # Must override _hidden specifically for fastboot boot rc=0 vs shell rc=1
            calls = {"n": 0}
            def fake_hidden(cmd, **kw):
                calls["n"] += 1
                if "boot" in cmd and "reboot" not in cmd:
                    return mock.Mock(returncode=0, stdout="", stderr="")
                if "sh /tmp/grow-data.sh" in cmd:
                    return mock.Mock(returncode=1, stdout="resize failed\n", stderr="")
                return mock.Mock(returncode=0, stdout="", stderr="")
            with mock.patch.object(carve, "_hidden", side_effect=fake_hidden):
                res = carve.grow_data("fb", "adb", "SER", Path("rec.img"), lambda l, m: logged.append((l, m)))
        self.assertFalse(res)
        self.assertTrue(any(l == "WARN" and "异常退出码" in m for l, m in logged))


class TestStoreContextAndManifest(unittest.TestCase):
    """Store context conversion and manifest validation for merged images."""

    def test_convert_ctx_json_to_binary_plist(self) -> None:
        import plistlib
        from core.store_ctx import convert_ctx_json_to_plist

        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "ctx.json"
            dst = Path(tmp) / "cfg_store_ctx.plist"
            src.write_text(
                json.dumps(
                    {
                        "dsid": 123456789,
                        "guid": "0CAD2327068E",
                        "passwordToken": "SYNTHETIC_TOKEN_PLACEHOLDER",
                        "storefront": "143465-2,34",
                        "purchaseUrl": "https://p35-buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/buyProduct",
                        "storeCookies": {"mz_at0_fr": "SYNTHETIC_COOKIE", "X-Dsid": "123456789"},
                    }
                ),
                encoding="utf-8",
            )
            summary = convert_ctx_json_to_plist(src, dst)
            self.assertEqual(summary["dsid"], "123456789")
            self.assertEqual(summary["cookie_count"], 2)
            loaded = plistlib.loads(dst.read_bytes())
            self.assertEqual(loaded["guid"], "0CAD2327068E")
            self.assertEqual(loaded["storeCookies"]["mz_at0_fr"], "SYNTHETIC_COOKIE")

    def test_convert_ctx_rejects_missing_mz_at0_fr(self) -> None:
        from core.store_ctx import convert_ctx_json_to_plist

        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "ctx.json"
            src.write_text(
                json.dumps(
                    {
                        "dsid": "1",
                        "guid": "0CAD2327068E",
                        "passwordToken": "T",
                        "storefront": "143465-2,34",
                        "purchaseUrl": "https://p35-buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/buyProduct",
                        "storeCookies": {"X-Dsid": "1"},
                    }
                ),
                encoding="utf-8",
            )
            with self.assertRaises(ValueError):
                convert_ctx_json_to_plist(src, Path(tmp) / "out.plist")

    def test_manifest_matches_cam_and_kernel_images(self) -> None:
        from core.image_manifest import failures, verify_images

        pm = PathManager()
        res = verify_images(pm, keys=["boot_cam", "boot_offline", "cam_apfs", "kernel_xnup"])
        self.assertEqual(failures(res), [])

    def test_login_and_generate_store_ctx_with_2fa(self) -> None:
        import io
        import plistlib
        import subprocess
        from core.store_ctx import login_and_generate_store_ctx

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fake_exe = root / "apple-auth-store.exe"
            fake_exe.write_bytes(b"MZ")
            dst_plist = root / "cfg_store_ctx.plist"
            state_root = root / "state"
            written_stdin = bytearray()

            class FakeStdin:
                def write(self, data: bytes) -> int:
                    written_stdin.extend(data)
                    return len(data)

                def flush(self) -> None:
                    pass

            class FakeProc:
                def __init__(self, cmd, **kwargs):
                    self.cmd = cmd
                    self.stdin = FakeStdin()
                    self.stdout = io.BytesIO(b"Starting...\nVerification code: ")
                    self.returncode = 0
                    # Simulate session.plist written by configurator-login
                    Path(cmd[4]).write_bytes(b"bplist00_stub")

                def wait(self, timeout=None):
                    return 0

                def terminate(self):
                    pass

            def fake_run(cmd, **kwargs):
                self.assertEqual(cmd[1], "ios-context")
                Path(cmd[4]).write_text(
                    json.dumps(
                        {
                            "dsid": "999888777",
                            "guid": "0CAD2327068E",
                            "passwordToken": "SYNTHETIC_TOK",
                            "storefront": "143465-19,29",
                            "purchaseUrl": "https://p35-buy.itunes.apple.com/WebObjects/MZFinance.woa/wa/buyProduct",
                            "storeCookies": {"mz_at0_fr": "SYNTHETIC_FR"},
                        }
                    ),
                    encoding="utf-8",
                )
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

            prompts = []
            with mock.patch("core.store_ctx.subprocess.run", side_effect=fake_run):
                summary = login_and_generate_store_ctx(
                    exe_path=fake_exe,
                    email="test@example.com",
                    password="SYNTHETIC_PASSWORD",
                    country="cn",
                    dst_plist=dst_plist,
                    code_provider=lambda p: prompts.append(p) or "654321",
                    state_root=state_root,
                    popen_factory=FakeProc,
                )

            self.assertEqual(len(prompts), 1)
            self.assertEqual(bytes(written_stdin), b"654321\n")
            self.assertEqual(summary["dsid"], "999888777")
            loaded = plistlib.loads(dst_plist.read_bytes())
            self.assertEqual(loaded["storeCookies"]["mz_at0_fr"], "SYNTHETIC_FR")
            # Temporary creds / session / ctx files must be cleaned up.
            self.assertFalse(list(root.glob("lmi_store_login_*")))

    def test_resolve_apple_auth_store_exe_prefers_local_bin(self) -> None:
        from core import tool_paths

        with tempfile.TemporaryDirectory() as tmp:
            app_dir = Path(tmp)
            bin_dir = app_dir / "bin"
            bin_dir.mkdir(parents=True, exist_ok=True)
            fake_exe = bin_dir / "apple-auth-store.exe"
            fake_exe.write_bytes(b"MZ")
            with mock.patch.object(tool_paths, "APP_DIR", app_dir):
                resolved = tool_paths.resolve_apple_auth_store_exe()
            self.assertEqual(resolved, fake_exe)

    def test_write_store_creds_plist(self) -> None:
        import plistlib
        from core.store_ctx import write_store_creds_plist

        with tempfile.TemporaryDirectory() as tmp:
            dst = Path(tmp) / "store_creds.plist"
            info = write_store_creds_plist("user@example.com", "SYNTHETIC_PASS", "CN", dst)
            self.assertEqual(info["country"], "cn")
            loaded = plistlib.loads(dst.read_bytes())
            self.assertEqual(loaded["email"], "user@example.com")
            self.assertEqual(loaded["password"], "SYNTHETIC_PASS")
            self.assertEqual(loaded["country"], "cn")


class TestCarveSizesAndBootLog(unittest.TestCase):
    def test_carve_size_choices(self) -> None:
        from core import carve

        self.assertEqual(carve.CARVE_SIZES_GIB, (24, 32, 48, 64, 96, 128, 192, 256))
        self.assertIn(carve.RECOMMENDED_CARVE_GIB, carve.CARVE_SIZES_GIB)
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(carve.CarveError):
                carve.plan(16, Path(tmp), lambda *a, **k: None)

    def test_capture_boot_log_streams_from_port_open(self) -> None:
        """After a boot it opens the serial port at once, streams for the duration, then stops."""
        from core import device_ops

        class _FakeSer:
            def __init__(self):
                self.chunks = [b"boot line 1\r\n", b"boot line 2\r\n"]
                self.closed = False

            def read(self, n):
                return self.chunks.pop(0) if self.chunks else b""

            def close(self):
                self.closed = True

        with tempfile.TemporaryDirectory() as tmp:
            logger = SessionLogger(log_dir=Path(tmp) / "logs")
            wf = FlasherWorkflows(device_ops.PathManager(), logger)
            fake = _FakeSer()
            opened = []

            def fake_open(port):
                opened.append(port)
                return fake

            with mock.patch.object(wf, "_wait_for_usb_serial_port", return_value="COM10"), \
                 mock.patch.object(wf, "_open_usb_serial", side_effect=fake_open), \
                 mock.patch.object(device_ops, "LOGS_DIR", Path(tmp)):
                out = wf.capture_boot_log(duration_seconds=0.3)
            self.assertEqual(opened, ["COM10"])
            self.assertTrue(fake.closed)
            self.assertIsNotNone(out)
            blob = out.read_text(encoding="utf-8")
            self.assertIn("boot line 1", blob)
            self.assertIn("boot line 2", blob)


if __name__ == "__main__":
    unittest.main(verbosity=2)
