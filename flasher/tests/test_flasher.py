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
        adb_out = "List of devices attached\nTESTDEV1\tdevice\n* daemon started\n"
        self.assertEqual(parse_adb_devices(adb_out), [("TESTDEV1", "device")])
        fb_out = "TESTDEV1\tfastboot\nxnuloader\tfastboot\n"
        self.assertEqual(
            parse_fastboot_devices(fb_out),
            [("TESTDEV1", "fastboot"), ("xnuloader", "fastboot")],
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
            ):
                wf.run_ram_pure()

            # Verify zero flash writes and exact cp61 pure-RAM order
            flat = [" ".join(c) for c in recorded_cmds]
            self.assertFalse(any("flash " in s or "write-darwin" in s or "write-boot" in s for s in flat))
            self.assertTrue(any(s.endswith("oem ramdisk") for s in flat))
            self.assertTrue(any("oem run 61" in s for s in flat))

            recorded_cmds.clear()
            with mock.patch("core.device_ops.stream_subprocess", side_effect=fake_stream), mock.patch.object(
                wf, "_enter_stock_fastboot", return_value="TESTDEV1"
            ), mock.patch.object(wf, "_wait_xnuloader", return_value="xnuloader"):
                wf.run_persist_install(do_backup=False, install_ksu=False, flash_recovery=True, auto_boot_ios=False)

            flat_p = [" ".join(c) for c in recorded_cmds]
            self.assertTrue(any("flash recovery " in s for s in flat_p))
            self.assertFalse(any("flash boot " in s or "flash dtbo " in s for s in flat_p))
            self.assertTrue(any("oem write-darwin" in s for s in flat_p))
            self.assertTrue(any("oem write-boot" in s for s in flat_p))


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


if __name__ == "__main__":
    unittest.main(verbosity=2)
