"""内容指纹: record and verify the sha256 of every flashing image.

The asset check in tool_paths only compares file size, so an image that was truncated
or rebuilt from the wrong source still passes. This keeps a small manifest next to the
executable -- hash, size, build time and a note -- and compares against it before a
flash and after a fresh build.
"""

from __future__ import annotations

import hashlib
import json
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from core.tool_paths import APP_DIR, DEFAULT_ASSET_SPECS, PathManager, format_size

MANIFEST_PATH = APP_DIR / "image-manifest.json"
CHUNK = 4 << 20


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            block = fh.read(CHUNK)
            if not block:
                break
            h.update(block)
    return h.hexdigest()


def short_hash(value: str, width: int = 16) -> str:
    return value[:width] if value else ""


@dataclass
class CheckResult:
    key: str
    label: str
    state: str          # ok | mismatch | missing | untracked
    detail: str = ""


def image_keys() -> List[str]:
    return [spec.key for spec in DEFAULT_ASSET_SPECS if spec.kind == "image"]


def load_manifest() -> Dict[str, Dict[str, object]]:
    if not MANIFEST_PATH.exists():
        return {}
    try:
        data = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    entries = data.get("images") if isinstance(data, dict) else None
    return entries if isinstance(entries, dict) else {}


def build_manifest(paths: PathManager, notes: Optional[Dict[str, str]] = None) -> Path:
    """Hash every image that resolves and write the manifest."""
    notes = notes or {}
    existing = load_manifest()
    images: Dict[str, Dict[str, object]] = {}
    for key in image_keys():
        item = paths.resolve(key)
        if not item.exists or item.path is None:
            continue
        stat = item.path.stat()
        entry = {
            "sha256": sha256_file(item.path),
            "size": stat.st_size,
            "built_at": time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(stat.st_mtime)),
            "path": str(item.path),
        }
        note = notes.get(key) or existing.get(key, {}).get("note")
        if note:
            entry["note"] = note
        images[key] = entry
    payload = {
        "generated_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        "generated_by": "k30pro-ios-flasher",
        "images": images,
    }
    MANIFEST_PATH.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    return MANIFEST_PATH


def verify_images(paths: PathManager, keys: Optional[List[str]] = None) -> List[CheckResult]:
    """Compare the images on disk with the manifest. Untracked keys are not failures."""
    manifest = load_manifest()
    labels = {spec.key: spec.label for spec in DEFAULT_ASSET_SPECS}
    results: List[CheckResult] = []
    for key in keys or image_keys():
        label = labels.get(key, key)
        item = paths.resolve(key)
        record = manifest.get(key)
        if record is None:
            results.append(CheckResult(key, label, "untracked", "清单里没有这一项（点「生成镜像清单」记录）"))
            continue
        if not item.exists or item.path is None:
            results.append(CheckResult(key, label, "missing", "文件不存在"))
            continue
        size = item.path.stat().st_size
        expected = str(record.get("sha256", ""))
        if not expected:
            results.append(CheckResult(key, label, "untracked", "清单条目没有 sha256"))
            continue
        actual = sha256_file(item.path)
        if actual == expected:
            note = record.get("note") or ""
            built = record.get("built_at") or ""
            detail = f"{short_hash(actual)} · {built}" + (f" · {note}" if note else "")
            results.append(CheckResult(key, label, "ok", detail))
        else:
            detail = (
                f"sha256 不符\n  记录 {short_hash(expected)} ({format_size(int(record.get('size', 0) or 0))})\n"
                f"  实际 {short_hash(actual)} ({format_size(size)})"
            )
            results.append(CheckResult(key, label, "mismatch", detail))
    return results


def failures(results: List[CheckResult]) -> List[CheckResult]:
    return [r for r in results if r.state in ("mismatch", "missing")]


def describe(entry: Dict[str, object]) -> str:
    """One line for the asset panel: hash, build time, note."""
    bits = []
    if entry.get("sha256"):
        bits.append(short_hash(str(entry["sha256"])))
    if entry.get("built_at"):
        bits.append(str(entry["built_at"]))
    if entry.get("note"):
        bits.append(str(entry["note"]))
    return " · ".join(bits)