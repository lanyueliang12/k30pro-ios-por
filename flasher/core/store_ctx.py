"""Convert, validate, and login-generate Apple Store context (ctx.json) for Zero-VM STDRDL/STDQ support."""

from __future__ import annotations

import hashlib
import json
import os
import plistlib
import subprocess
import tempfile
from pathlib import Path
from typing import Any, Callable, Dict, Optional

from core.device_ops import CREATE_NO_WINDOW


REQUIRED_STRING_FIELDS = ("dsid", "guid", "passwordToken", "storefront", "purchaseUrl")


def normalize_store_ctx(raw: Any) -> Dict[str, Any]:
    """Validate and normalize parsed ``ctx.json`` payload into a binary-plist-ready dict."""
    if not isinstance(raw, dict):
        raise ValueError("ctx.json 顶层必须是 JSON 对象")

    out: Dict[str, Any] = {}
    for key in REQUIRED_STRING_FIELDS:
        val = str(raw.get(key, "") or "").strip()
        if not val:
            raise ValueError(f"ctx.json 缺少必要字段: {key}")
        out[key] = val

    cookies = raw.get("storeCookies")
    if not isinstance(cookies, dict) or not cookies:
        raise ValueError("ctx.json 缺少非空的 storeCookies 字典")
    if "mz_at0_fr" not in cookies:
        raise ValueError("storeCookies 中缺少 mz_at0_fr，请使用 apple-auth-store ios-context 重新导出")

    out["storeCookies"] = {str(k): str(v) for k, v in cookies.items()}
    return out


def convert_ctx_json_to_plist(src_json: Path, dst_plist: Path) -> Dict[str, Any]:
    """Parse ``src_json`` and write binary ``cfg_store_ctx.plist`` without leaking secrets."""
    try:
        raw = json.loads(src_json.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise ValueError(f"无法解析 ctx.json: {exc}") from exc

    normalized = normalize_store_ctx(raw)
    dst_plist.parent.mkdir(parents=True, exist_ok=True)
    with dst_plist.open("wb") as fh:
        plistlib.dump(normalized, fh, fmt=plistlib.FMT_BINARY)

    return {
        "dsid": normalized["dsid"],
        "guid": normalized["guid"],
        "storefront": normalized["storefront"],
        "cookie_count": len(normalized["storeCookies"]),
        "output": str(dst_plist),
    }


def _wipe_file(path: Path) -> None:
    try:
        if path.is_file():
            sz = path.stat().st_size
            if sz > 0:
                path.write_bytes(b"\0" * sz)
            path.unlink()
    except OSError:
        pass


def write_store_creds_plist(
    email: str, password: str, country: str, dst_plist: Path
) -> Dict[str, Any]:
    """Write ``store_creds.plist`` for on-device ``lmi_anisetted /v1/store/refresh`` auto-renewal."""
    clean_email = email.strip()
    clean_country = (country or "cn").strip().lower() or "cn"
    if not clean_email or "@" not in clean_email:
        raise ValueError("请输入有效的 Apple ID 邮箱地址")
    if not password:
        raise ValueError("请输入 Apple ID 密码")
    payload = {
        "email": clean_email,
        "password": password,
        "country": clean_country,
    }
    dst_plist.parent.mkdir(parents=True, exist_ok=True)
    with dst_plist.open("wb") as fh:
        plistlib.dump(payload, fh, fmt=plistlib.FMT_BINARY)
    return {"country": clean_country, "output": str(dst_plist)}


def login_and_generate_store_ctx(
    exe_path: Path,
    email: str,
    password: str,
    country: str,
    dst_plist: Path,
    code_provider: Callable[[str], Optional[str]],
    state_root: Path,
    proxy: str = "",
    log_cb: Optional[Callable[[str], None]] = None,
    popen_factory: Callable[..., subprocess.Popen] = subprocess.Popen,
) -> Dict[str, Any]:
    """Run ``apple-auth-store configurator-login`` + ``ios-context`` and emit ``cfg_store_ctx.plist``.

    Credentials and intermediate ``session.plist`` / ``ctx.json`` live strictly in a short-lived
    temporary directory and are zero-wiped upon exit.
    """
    clean_email = email.strip()
    clean_country = (country or "cn").strip().lower() or "cn"
    if not clean_email or "@" not in clean_email:
        raise ValueError("请输入有效的 Apple ID 邮箱地址")
    if not password:
        raise ValueError("请输入 Apple ID 密码")
    if not exe_path.is_file():
        raise ValueError(f"找不到 apple-auth-store 工具：{exe_path}")

    acct_tag = hashlib.sha256(clean_email.lower().encode("utf-8")).hexdigest()[:12]
    state_dir = state_root / acct_tag
    state_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    clean_proxy = proxy.strip()
    if clean_proxy:
        for k in ("HTTP_PROXY", "HTTPS_PROXY", "http_proxy", "https_proxy"):
            env[k] = clean_proxy

    with tempfile.TemporaryDirectory(prefix="lmi_store_login_") as tmp:
        tmp_dir = Path(tmp)
        creds_file = tmp_dir / "creds.txt"
        session_plist = tmp_dir / "session.plist"
        ctx_json = tmp_dir / "ctx.json"
        creds_file.write_bytes(f"{clean_email}\n{password}\n".encode("utf-8"))

        try:
            if log_cb:
                log_cb("正在通过 Configurator 协议向 Apple 服务器认证…")
            cmd_login = [
                str(exe_path),
                "configurator-login",
                str(state_dir),
                str(creds_file),
                str(session_plist),
            ]
            kwargs: Dict[str, Any] = {
                "stdin": subprocess.PIPE,
                "stdout": subprocess.PIPE,
                "stderr": subprocess.STDOUT,
                "bufsize": 0,
                "env": env,
            }
            if os.name == "nt":
                kwargs["creationflags"] = CREATE_NO_WINDOW

            proc = popen_factory(cmd_login, **kwargs)
            assert proc.stdout is not None and proc.stdin is not None
            buf = bytearray()
            transcript = bytearray()
            prompted = False

            while True:
                ch = proc.stdout.read(1)
                if not ch:
                    break
                buf.extend(ch)
                transcript.extend(ch)
                if b"Verification code:" in buf:
                    buf.clear()
                    prompted = True
                    if log_cb:
                        log_cb("Apple 服务器要求双重认证，等待输入 6 位验证码…")
                    code = code_provider("请输入收到的 6 位 Apple ID 双重认证验证码：")
                    if not code or not code.strip():
                        try:
                            proc.terminate()
                        except OSError:
                            pass
                        raise ValueError("已取消 Apple ID 双重认证登录")
                    proc.stdin.write((code.strip() + "\n").encode("utf-8"))
                    proc.stdin.flush()

            rc = proc.wait(timeout=30)
            if rc != 0 or not session_plist.is_file():
                err_txt = transcript.decode("utf-8", errors="replace").strip()
                err_lines = [ln.strip() for ln in err_txt.splitlines() if ln.strip()]
                detail = err_lines[-1] if err_lines else f"exit={rc}"
                raise ValueError(
                    f"Apple ID 登录失败：{detail}"
                    + ("" if prompted else "（若地区网络超时，可尝试填写本地 HTTP 代理后重试）")
                )

            if log_cb:
                log_cb(f"登录成功，正在导出 {clean_country.upper()} 区 App Store 上下文…")

            cmd_ctx = [
                str(exe_path),
                "ios-context",
                str(session_plist),
                clean_country,
                str(ctx_json),
            ]
            ctx_kwargs: Dict[str, Any] = {
                "capture_output": True,
                "text": True,
                "env": env,
                "timeout": 60,
            }
            if os.name == "nt":
                ctx_kwargs["creationflags"] = CREATE_NO_WINDOW
            r_ctx = subprocess.run(cmd_ctx, **ctx_kwargs)
            if r_ctx.returncode != 0 or not ctx_json.is_file():
                err = (r_ctx.stderr or r_ctx.stdout or f"exit={r_ctx.returncode}").strip()
                raise ValueError(f"导出 ios-context 失败：{err}")

            return convert_ctx_json_to_plist(ctx_json, dst_plist)
        finally:
            _wipe_file(creds_file)
            _wipe_file(session_plist)
            _wipe_file(ctx_json)
