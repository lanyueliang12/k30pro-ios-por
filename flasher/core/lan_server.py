"""Multi-threaded LAN HTTP file server with HTTP 206 Range and mobile upload support."""

from __future__ import annotations

import html
import mimetypes
import os
import posixpath
import re
import socket
import socketserver
import threading
import time
import urllib.parse
from dataclasses import dataclass
from email.parser import BytesParser
from email.policy import default as email_policy
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from typing import Callable, Dict, List, Optional, Tuple

from core.tool_paths import format_size

LogCallback = Callable[[str, str], None]

CHUNK_SIZE = 256 * 1024
BADGE_MAP: Dict[str, Tuple[str, str]] = {
    ".ipa": ("IPA 应用包", "#38bdf8"),
    ".deb": ("DEB 插件", "#a78bfa"),
    ".tipa": ("TrollStore IPA", "#22d3ee"),
    ".zip": ("ZIP 压缩包", "#f59e0b"),
    ".apfs": ("APFS 镜像", "#34d399"),
    ".xnup": ("XNU 内核", "#f472b6"),
    ".img": ("分区镜像", "#fb923c"),
}


def get_local_ipv4_addresses() -> List[Tuple[str, str]]:
    """Return active LAN IPv4 addresses sorted with the primary outbound IP first."""
    candidates: List[str] = []
    primary_ip: Optional[str] = None

    # Determine the OS-selected default outbound interface without sending packets.
    for probe_target in ("192.168.1.1", "10.0.0.1", "8.8.8.8"):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.connect((probe_target, 80))
            ip = sock.getsockname()[0]
            if ip and not ip.startswith(("127.", "169.254.", "0.")):
                primary_ip = ip
                candidates.append(ip)
                break
        except OSError:
            pass
        finally:
            sock.close()

    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ip = info[4][0]
            if ip and not ip.startswith(("127.", "169.254.", "0.")) and ip not in candidates:
                candidates.append(ip)
    except OSError:
        pass

    tagged: List[Tuple[str, str]] = []
    for ip in candidates:
        label = "主局域网" if ip == primary_ip else "备用网卡"
        if ip.startswith("172.") or ip.startswith("10."):
            if ip != primary_ip:
                label = "内网/虚拟网卡"
        tagged.append((ip, label))
    return tagged


def _safe_resolve_under_root(root_dir: Path, url_path: str) -> Optional[Path]:
    """Resolve a URL path under root_dir, blocking any directory traversal attempt."""
    clean_path = url_path.split("?", 1)[0].split("#", 1)[0]
    decoded = urllib.parse.unquote(clean_path)
    if "\x00" in decoded or "\\" in decoded:
        return None
    segments = [seg for seg in decoded.split("/") if seg not in ("", ".")]
    if any(seg == ".." for seg in segments):
        return None
    normalized = posixpath.normpath("/" + "/".join(segments)).lstrip("/")
    root_real = os.path.realpath(root_dir)
    target_real = os.path.realpath(os.path.join(root_real, normalized))
    try:
        common = os.path.commonpath([root_real, target_real])
    except ValueError:
        return None
    if common != root_real:
        return None
    return Path(target_real)


def _parse_range_header(header_val: str, file_size: int) -> Optional[Tuple[int, int]]:
    """Parse a single byte-range specification. Returns (start, end) inclusive, or None."""
    if file_size <= 0:
        return None
    match = re.fullmatch(r"bytes=(\d*)-(\d*)", header_val.strip())
    if not match:
        return None
    start_s, end_s = match.groups()
    if not start_s and not end_s:
        return None
    if not start_s:
        suffix = int(end_s)
        if suffix <= 0:
            return None
        start = max(0, file_size - suffix)
        end = file_size - 1
    else:
        start = int(start_s)
        end = int(end_s) if end_s else file_size - 1
        if start >= file_size or start > end:
            return None
        end = min(end, file_size - 1)
    return start, end


def _unique_target_path(directory: Path, raw_filename: str) -> Optional[Path]:
    """Sanitize an uploaded filename and avoid clobbering existing files."""
    name = raw_filename.replace("\\", "/").split("/")[-1].strip()
    name = re.sub(r"[\x00-\x1f<>:\"|?*]", "_", name)
    if not name or name in (".", ".."):
        return None
    candidate = directory / name
    if not candidate.exists():
        return candidate
    stem = candidate.stem
    suffix = candidate.suffix
    for idx in range(1, 1000):
        alt = directory / f"{stem}_{idx}{suffix}"
        if not alt.exists():
            return alt
    return None


@dataclass
class LanServerStats:
    """Thread-safe byte and request counters for the LAN file server."""

    total_requests: int = 0
    bytes_sent: int = 0
    bytes_received: int = 0
    uploads_count: int = 0


class _LanRequestHandler(BaseHTTPRequestHandler):
    """HTTP request handler serving directory listings, Range downloads, and uploads."""

    protocol_version = "HTTP/1.1"
    timeout = 20.0

    @property
    def lan_server(self) -> "LanFileServer":
        return self.server.lan_owner  # type: ignore[attr-defined]

    def setup(self) -> None:
        self.request.settimeout(self.timeout)
        super().setup()

    def address_string(self) -> str:
        # Never perform reverse DNS lookup on client IP addresses.
        return str(self.client_address[0])

    def handle(self) -> None:
        try:
            super().handle()
        except (socket.timeout, ConnectionError, OSError):
            pass

    def log_message(self, format: str, *args: object) -> None:
        # Silence BaseHTTPRequestHandler's default stderr spam; we emit structured logs.
        return

    def _emit(self, level: str, msg: str) -> None:
        self.lan_server.emit_log(level, f"[LAN {self.client_address[0]}] {msg}")

    def _send_bytes(self, status: int, content_type: str, body: bytes) -> None:
        self.close_connection = True
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD" and body:
            self.wfile.write(body)
        self.wfile.flush()

    def do_HEAD(self) -> None:
        self._handle_get_or_head(send_body=False)

    def do_GET(self) -> None:
        self._handle_get_or_head(send_body=True)

    def _handle_get_or_head(self, send_body: bool) -> None:
        self.lan_server.record_request()
        root = self.lan_server.root_dir
        parsed = urllib.parse.urlsplit(self.path)
        if parsed.path == "/favicon.ico":
            self._send_bytes(204, "image/x-icon", b"")
            return
        if parsed.path == "/health":
            self._send_bytes(200, "application/json; charset=utf-8", b'{"ok":true}')
            return

        target = _safe_resolve_under_root(root, parsed.path)
        if target is None:
            self._emit("WARN", f"403 拦截越权路径: {parsed.path}")
            self._send_bytes(403, "text/plain; charset=utf-8", b"403 Forbidden")
            return

        if not target.exists():
            self._emit("WARN", f"404 未找到: {parsed.path}")
            self._send_bytes(404, "text/plain; charset=utf-8", b"404 Not Found")
            return

        if target.is_dir():
            query = urllib.parse.parse_qs(parsed.query)
            html_bytes = self._render_directory_html(target, parsed.path, query).encode("utf-8")
            self._send_bytes(200, "text/html; charset=utf-8", html_bytes)
            if send_body:
                self._emit("INFO", f"浏览目录 {parsed.path or '/'}")
            return

        self._serve_file(target, parsed.path, send_body=send_body,
                         force_download="download" in urllib.parse.parse_qs(parsed.query))

    def _serve_file(self, target: Path, req_path: str, send_body: bool,
                    force_download: bool = False) -> None:
        size = target.stat().st_size
        ext = target.suffix.lower()
        mime = mimetypes.guess_type(target.name)[0] or "application/octet-stream"
        if ext in (".ipa", ".tipa", ".apfs", ".xnup", ".img"):
            mime = "application/octet-stream"

        range_header = self.headers.get("Range")
        start = 0
        end = max(0, size - 1)
        status = 200

        if range_header and size > 0:
            parsed_range = _parse_range_header(range_header, size)
            if parsed_range is None:
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{size}")
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                self._emit("WARN", f"416 无效 Range ({range_header}): {target.name}")
                return
            start, end = parsed_range
            status = 206

        length = (end - start + 1) if size > 0 else 0
        encoded_name = urllib.parse.quote(target.name)
        ascii_fallback = target.name.encode("ascii", "ignore").decode("ascii") or "download.bin"

        self.close_connection = True
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(length))
        # "inline" lets a phone open video/audio/pdf in place, which is what a browser does
        # with those types; "?download=1" is the explicit "save this file" answer to that.
        disposition = "attachment" if force_download else "inline"
        self.send_header(
            "Content-Disposition",
            f'{disposition}; filename="{ascii_fallback}"; filename*=UTF-8\'\'{encoded_name}',
        )
        if status == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.flush()

        if not send_body or length == 0:
            return

        sent = 0
        try:
            with target.open("rb") as fh:
                fh.seek(start)
                remaining = length
                while remaining > 0:
                    chunk = fh.read(min(CHUNK_SIZE, remaining))
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    sent += len(chunk)
                    remaining -= len(chunk)
            self.wfile.flush()
            self.lan_server.record_sent(sent)
            range_info = f" [206 {start}-{end}]" if status == 206 else ""
            self._emit("OK", f"传输完成 {target.name}{range_info} ({format_size(sent)})")
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            self.lan_server.record_sent(sent)
            self._emit("INFO", f"客户端中断连接 {target.name}（已传输 {format_size(sent)}）")

    def do_POST(self) -> None:
        self.lan_server.record_request()
        parsed = urllib.parse.urlsplit(self.path)
        if parsed.path != "/upload":
            self._send_bytes(404, "text/plain; charset=utf-8", b"404 Not Found")
            return

        if not self.lan_server.allow_upload:
            self._emit("WARN", "403 收到上传请求但上传功能已关闭")
            self._send_bytes(403, "text/plain; charset=utf-8", b"Upload disabled")
            return

        content_type = self.headers.get("Content-Type", "")
        content_len_raw = self.headers.get("Content-Length")
        if not content_len_raw or not content_len_raw.isdigit():
            self._send_bytes(411, "text/plain; charset=utf-8", b"Length Required")
            return

        content_len = int(content_len_raw)
        if content_len <= 0 or content_len > 2 * 1024 * 1024 * 1024:
            self._send_bytes(413, "text/plain; charset=utf-8", b"Payload Too Large")
            return

        raw_body = self._read_exact(content_len)
        if raw_body is None:
            self._emit("WARN", "上传请求在接收完成前断开")
            return

        saved_files = self._save_multipart_files(content_type, raw_body)
        if not saved_files:
            self._emit("WARN", "上传失败：未解析到有效文件字段")
            self._send_bytes(400, "text/plain; charset=utf-8", b"No valid file part")
            return

        for fname, fsize in saved_files:
            self.lan_server.record_upload(fsize)
            self._emit("OK", f"收到手机上传: _uploads/{fname} ({format_size(fsize)})")

        accept = self.headers.get("Accept", "")
        if "application/json" in accept:
            names = ", ".join(f'"{html.escape(n)}"' for n, _ in saved_files)
            self._send_bytes(200, "application/json; charset=utf-8", f'{{"saved":[{names}]}}'.encode("utf-8"))
            return

        names_q = urllib.parse.quote(", ".join(n for n, _ in saved_files))
        self.send_response(303)
        self.send_header("Location", f"/?uploaded={names_q}")
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()

    def _read_exact(self, total: int) -> Optional[bytes]:
        buf = bytearray()
        while len(buf) < total:
            chunk = self.rfile.read(min(CHUNK_SIZE, total - len(buf)))
            if not chunk:
                return None
            buf.extend(chunk)
        return bytes(buf)

    def _save_multipart_files(self, content_type: str, body: bytes) -> List[Tuple[str, int]]:
        header_block = f"Content-Type: {content_type}\r\nMIME-Version: 1.0\r\n\r\n".encode("latin1")
        msg = BytesParser(policy=email_policy).parsebytes(header_block + body)
        if not msg.is_multipart():
            return []

        upload_dir = self.lan_server.root_dir / "_uploads"
        upload_dir.mkdir(parents=True, exist_ok=True)
        saved: List[Tuple[str, int]] = []
        for part in msg.iter_parts():
            filename = part.get_filename()
            if not filename:
                continue
            target = _unique_target_path(upload_dir, filename)
            if target is None:
                continue
            payload = part.get_payload(decode=True)
            if payload is None:
                continue
            target.write_bytes(payload)
            saved.append((target.name, len(payload)))
        return saved

    def _render_directory_html(
        self,
        directory: Path,
        req_path: str,
        query: Dict[str, List[str]],
    ) -> str:
        rel_url = "/" + "/".join(
            urllib.parse.quote(p) for p in req_path.strip("/").split("/") if p
        )
        if not rel_url.endswith("/"):
            rel_url += "/"
        rel_display = urllib.parse.unquote(rel_url)

        uploaded_notice = ""
        if "uploaded" in query and query["uploaded"]:
            uploaded_name = html.escape(query["uploaded"][0])
            uploaded_notice = (
                f'<div class="banner">已上传到电脑 <code>_uploads/</code>：{uploaded_name}</div>'
            )

        entries: List[Tuple[bool, str, int, str]] = []
        try:
            for entry in directory.iterdir():
                if entry.name.startswith("."):
                    continue
                is_dir = entry.is_dir()
                try:
                    stat = entry.stat()
                    size = 0 if is_dir else stat.st_size
                    mtime = time.strftime("%m-%d %H:%M", time.localtime(stat.st_mtime))
                except OSError:
                    size = 0
                    mtime = "--"
                entries.append((is_dir, entry.name, size, mtime))
        except OSError:
            entries = []

        entries.sort(key=lambda item: (not item[0], item[1].lower()))

        rows: List[str] = []
        if rel_url != "/":
            parent = posixpath.dirname(rel_url.rstrip("/"))
            parent_href = "/" if not parent else parent + "/"
            rows.append(
                f'<a class="item" style="padding:11px 12px" href="{html.escape(parent_href)}">'
                '<div class="name"><span class="badge dir">目录</span>.. 返回上级</div>'
                '<div class="meta">上级目录</div></a>'
            )

        for is_dir, name, size, mtime in entries:
            href = rel_url + urllib.parse.quote(name) + ("/" if is_dir else "")
            ext = Path(name).suffix.lower()
            if is_dir:
                badge_text, badge_color = ("文件夹", "#64748b")
                meta = mtime
            else:
                badge_text, badge_color = BADGE_MAP.get(ext, (ext.lstrip(".").upper() or "FILE", "#94a3b8"))
                meta = f"{format_size(size)} · {mtime}"
            rows.append(
                f'<div class="item" data-name="{html.escape(name.lower())}">'
                f'<a class="hit" href="{html.escape(href)}">'
                f'<div class="name"><span class="badge" style="background:{badge_color}22;color:{badge_color};'
                f'border-color:{badge_color}55">{html.escape(badge_text)}</span>{html.escape(name)}</div>'
                f'<div class="meta">{html.escape(meta)}</div></a>'
                + (
                    ""
                    if is_dir
                    else f'<a class="dl" href="{html.escape(href)}?download=1" '
                         f'title="强制保存到手机，不在浏览器里打开">下载</a>'
                )
                + "</div>"
            )

        if not rows:
            rows.append('<div class="empty">当前目录暂无文件。请把 .ipa / .deb 放入电脑共享目录，或在下方直接上传。</div>')

        upload_block = ""
        if self.lan_server.allow_upload:
            upload_block = (
                '<form class="upload-box" action="/upload" method="post" enctype="multipart/form-data">'
                '<div class="upload-title">从手机上传文件到电脑 (<code>_uploads/</code>)</div>'
                '<div class="upload-row">'
                '<input type="file" name="file" multiple required>'
                '<button type="submit">上传到电脑</button>'
                '</div></form>'
            )

        return f"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>K30 Pro iOS 局域网传包服务</title>
<style>
  :root {{ color-scheme: dark; }}
  body {{ margin: 0; padding: 16px; background: #0f172a; color: #e2e8f0; font-family: -apple-system, BlinkMacSystemFont, "PingFang SC", "Microsoft YaHei", sans-serif; }}
  .wrap {{ max-width: 760px; margin: 0 auto; }}
  .card {{ background: #1e293b; border: 1px solid #334155; border-radius: 14px; padding: 16px; margin-bottom: 14px; }}
  h1 {{ margin: 0 0 6px; font-size: 19px; color: #f8fafc; }}
  .sub {{ font-size: 13px; color: #94a3b8; line-height: 1.5; }}
  .tip {{ margin-top: 8px; padding: 8px 10px; border-radius: 8px; background: #0ea5e91a; border: 1px solid #38bdf844; font-size: 12px; color: #bae6fd; }}
  .banner {{ padding: 10px 12px; border-radius: 10px; background: #10b98122; border: 1px solid #34d39955; color: #a7f3d0; font-size: 13px; margin-bottom: 12px; }}
  .search {{ width: 100%; box-sizing: border-box; padding: 10px 12px; border-radius: 10px; border: 1px solid #475569; background: #0f172a; color: #f8fafc; font-size: 14px; margin-bottom: 10px; }}
  .list {{ display: flex; flex-direction: column; gap: 8px; }}
  .item {{ display: flex; justify-content: space-between; align-items: center; gap: 0; text-decoration: none; color: inherit; background: #0f172a88; border: 1px solid #334155; border-radius: 10px; padding: 0; overflow: hidden; }}
  .item:active {{ background: #334155; }}
  .item .hit {{ display: flex; flex: 1; justify-content: space-between; align-items: center; gap: 10px; text-decoration: none; color: inherit; padding: 11px 12px; min-width: 0; }}
  .item .dl {{ flex: 0 0 auto; align-self: stretch; display: flex; align-items: center; padding: 0 14px; text-decoration: none; color: #f8fafc; background: #2563eb; font-size: 13px; font-weight: 600; white-space: nowrap; }}
  .item .dl:active {{ background: #1d4ed8; }}
  .name {{ font-size: 14px; font-weight: 500; word-break: break-all; display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }}
  .meta {{ font-size: 12px; color: #94a3b8; white-space: nowrap; }}
  .badge {{ font-size: 11px; padding: 2px 7px; border-radius: 999px; border: 1px solid transparent; font-weight: 600; }}
  .badge.dir {{ background: #64748b22; color: #cbd5e1; border-color: #64748b55; }}
  .upload-box {{ background: #1e293b; border: 1px solid #334155; border-radius: 14px; padding: 14px; }}
  .upload-title {{ font-size: 13px; color: #cbd5e1; margin-bottom: 10px; }}
  .upload-row {{ display: flex; gap: 8px; flex-wrap: wrap; align-items: center; }}
  input[type=file] {{ flex: 1; min-width: 180px; color: #cbd5e1; font-size: 13px; }}
  button {{ background: #2563eb; color: #fff; border: 0; border-radius: 9px; padding: 9px 16px; font-size: 14px; font-weight: 600; cursor: pointer; }}
  .empty {{ padding: 24px 12px; text-align: center; color: #94a3b8; font-size: 13px; }}
  @media (max-width: 560px) {{ .item {{ flex-direction: column; align-items: flex-start; }} }}
</style>
</head>
<body>
<div class="wrap">
  <div class="card">
    <h1>K30 Pro iOS 局域网文件服务</h1>
    <div class="sub">当前路径：<code>{html.escape(rel_display)}</code></div>
    <div class="tip">Safari 点击 <b>.ipa</b> 下载后点“更多”→ <b>TrollStore / Filza</b> 安装；大文件支持 HTTP 206 断点续传。</div>
  </div>
  {uploaded_notice}
  <div class="card">
    <input class="search" type="search" placeholder="搜索文件名 (例如 .ipa / Filza / TrollStore)..." oninput="filterList(this.value)">
    <div class="list" id="file-list">
      {''.join(rows)}
    </div>
  </div>
  {upload_block}
</div>
<script>
function filterList(q) {{
  var needle = (q || '').trim().toLowerCase();
  var items = document.querySelectorAll('#file-list .item[data-name]');
  for (var i = 0; i < items.length; i++) {{
    var name = items[i].getAttribute('data-name') || '';
    items[i].style.display = !needle || name.indexOf(needle) !== -1 ? 'flex' : 'none';
  }}
}}
</script>
</body>
</html>"""


class _ThreadingLanHTTPServer(socketserver.ThreadingMixIn, HTTPServer):
    allow_reuse_address = True
    daemon_threads = True
    block_on_close = False
    request_queue_size = 64

    def __init__(self, server_address: Tuple[str, int], owner: "LanFileServer") -> None:
        self.lan_owner = owner
        super().__init__(server_address, _LanRequestHandler)

    def server_bind(self) -> None:
        # Skip HTTPServer's socket.getfqdn() reverse lookup so bind never stalls UI.
        socketserver.TCPServer.server_bind(self)
        host, port = self.server_address[:2]
        self.server_name = host
        self.server_port = port

    def handle_error(self, request: object, client_address: object) -> None:
        # Avoid writing tracebacks to stderr (None in --windowed builds).
        return


class LanFileServer:
    """Lifecycle wrapper around the threaded HTTP LAN file sharing server."""

    def __init__(
        self,
        root_dir: Path,
        host: str = "0.0.0.0",
        port: int = 8899,
        allow_upload: bool = True,
        log_callback: Optional[LogCallback] = None,
    ) -> None:
        self.root_dir = Path(root_dir)
        self.host = host
        self.port = int(port)
        self.allow_upload = allow_upload
        self.log_callback = log_callback
        self._lock = threading.Lock()
        self._httpd: Optional[_ThreadingLanHTTPServer] = None
        self._thread: Optional[threading.Thread] = None
        self.stats = LanServerStats()

    @property
    def is_running(self) -> bool:
        return self._httpd is not None and self._thread is not None and self._thread.is_alive()

    @property
    def bound_port(self) -> int:
        if self._httpd is not None:
            return int(self._httpd.server_address[1])
        return self.port

    def emit_log(self, level: str, msg: str) -> None:
        if self.log_callback is not None:
            self.log_callback(level, msg)

    def record_request(self) -> None:
        with self._lock:
            self.stats.total_requests += 1

    def record_sent(self, num_bytes: int) -> None:
        with self._lock:
            self.stats.bytes_sent += num_bytes

    def record_upload(self, num_bytes: int) -> None:
        with self._lock:
            self.stats.uploads_count += 1
            self.stats.bytes_received += num_bytes

    def get_stats(self) -> LanServerStats:
        with self._lock:
            return LanServerStats(
                total_requests=self.stats.total_requests,
                bytes_sent=self.stats.bytes_sent,
                bytes_received=self.stats.bytes_received,
                uploads_count=self.stats.uploads_count,
            )

    def start(self, root_dir: Optional[Path] = None, port: Optional[int] = None, allow_upload: Optional[bool] = None) -> int:
        """Start the LAN HTTP server on a background daemon thread and return bound port."""
        if self.is_running:
            return self.bound_port
        if root_dir is not None:
            self.root_dir = Path(root_dir)
        if port is not None:
            self.port = int(port)
        if allow_upload is not None:
            self.allow_upload = bool(allow_upload)
        self.root_dir.mkdir(parents=True, exist_ok=True)
        self._httpd = _ThreadingLanHTTPServer((self.host, self.port), self)
        self.port = int(self._httpd.server_address[1])
        self._thread = threading.Thread(
            target=self._httpd.serve_forever,
            name="lan-file-server",
            daemon=True,
        )
        self._thread.start()
        ips = get_local_ipv4_addresses()
        first_url = f"http://{ips[0][0]}:{self.port}/" if ips else f"http://127.0.0.1:{self.port}/"
        self.emit_log("OK", f"局域网文件服务已启动：{first_url} -> {self.root_dir}")
        return self.port

    def stop(self) -> None:
        """Shut down the LAN HTTP server cleanly."""
        httpd = self._httpd
        thread = self._thread
        self._httpd = None
        self._thread = None
        if httpd is not None:
            try:
                httpd.shutdown()
            except OSError:
                pass
            try:
                httpd.server_close()
            except OSError:
                pass
        if thread is not None and thread.is_alive():
            thread.join(timeout=2.0)
        self.emit_log("INFO", "局域网文件服务已停止")
