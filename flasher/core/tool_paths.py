"""Asset, executable, and configuration path management for K30 Pro Flasher."""

from __future__ import annotations

import json
import shutil
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Tuple


def get_app_dir() -> Path:
    """Return the application root directory (works for source and PyInstaller)."""
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    return Path(__file__).resolve().parent.parent


APP_DIR = get_app_dir()
CONFIG_PATH = APP_DIR / "config.json"
LOGS_DIR = APP_DIR / "logs"
BACKUPS_DIR = APP_DIR / "backups"
SCREENSHOTS_DIR = APP_DIR / "screenshots"
DEFAULT_LAN_DIR = APP_DIR / "lan_share"


@dataclass(frozen=True)
class AssetSpec:
    """Descriptor for an external binary tool or flashing image asset."""

    key: str
    label: str
    kind: str  # "tool" or "image"
    min_bytes: int
    candidates: Tuple[Path, ...]
    description: str


DEFAULT_ASSET_SPECS: Tuple[AssetSpec, ...] = (
    AssetSpec(
        key="adb",
        label="ADB 工具 (adb.exe)",
        kind="tool",
        min_bytes=100_000,
        candidates=(
            APP_DIR / "platform-tools" / "adb.exe",
            Path(r"C:\platform-tools\adb.exe"),
            Path(r"C:\Windows\System32\adb.exe"),
        ),
        description="Android Debug Bridge，用于检测设备、自动备份原厂分区及安装切换模块。",
    ),
    AssetSpec(
        key="fastboot",
        label="Fastboot 工具 (fastboot.exe)",
        kind="tool",
        min_bytes=100_000,
        candidates=(
            APP_DIR / "platform-tools" / "fastboot.exe",
            Path(r"C:\platform-tools\fastboot.exe"),
            Path(r"C:\Windows\System32\fastboot.exe"),
        ),
        description="Fastboot / XNU Loader 通信工具，用于内存引导与写入 darwin / recovery。",
    ),
    AssetSpec(
        key="boot_cam",
        label="临时/写入引导镜像 (boot-lmi-cam.img)",
        kind="image",
        min_bytes=500_000,
        candidates=(
            APP_DIR / "images" / "boot-lmi-cam.img",
        ),
        description="XNU Loader Fastboot 交互引导镜像（支持 oem run 61/64 与 write-darwin/boot）。",
    ),
    AssetSpec(
        key="boot_offline",
        label="离线长期双系统引导 (boot-lmi-ios-offline.img)",
        kind="image",
        min_bytes=500_000,
        candidates=(
            APP_DIR / "images" / "boot-lmi-ios-offline.img",
        ),
        description="刷入 recovery 分区的离线自启镜像（按音量上+电源键直进 iOS，不影响 Android）。",
    ),
    AssetSpec(
        key="system_apfs",
        label="iOS 主系统镜像 (system.apfs)",
        kind="image",
        min_bytes=500_000_000,
        candidates=(
            APP_DIR / "images" / "system.apfs",
        ),
        description="iOS 根文件系统镜像（纯内存模式作为 md0 ramdisk，长期模式写入 darwin 分区）。",
    ),
    AssetSpec(
        key="cam_apfs",
        label="引导修补叠加层 (cam-open.apfs)",
        kind="image",
        min_bytes=1_000_000,
        candidates=(
            APP_DIR / "images" / "cam-open.apfs",
        ),
        description="写入 darwin 启动槽位并包含相机/修复补丁的增量 APFS 镜像。",
    ),
    AssetSpec(
        key="kernel_xnup",
        label="XNU 内核载荷 (preview-cam5-open.xnup)",
        kind="image",
        min_bytes=10_000_000,
        candidates=(
            APP_DIR / "images" / "preview-cam5-open.xnup",
        ),
        description="包含动态调频与息屏降功耗优化的 K30 Pro XNU 内核打包文件。",
    ),
    AssetSpec(
        key="ksu_zip",
        label="KernelSU 切换模块 (ksu-hakios-switch.zip)",
        kind="image",
        min_bytes=100,
        candidates=(
            APP_DIR / "images" / "ksu-hakios-switch.zip",
        ),
        description="Android 下挂载 iOS 一键重启入口的 KernelSU/Magisk 模块。",
    ),
    AssetSpec(
        key="stock_recovery",
        label="原厂 Recovery 备份 (recovery.img)",
        kind="image",
        min_bytes=1_000_000,
        candidates=(
            BACKUPS_DIR / "latest" / "recovery.img",
        ),
        description="用于一键恢复原厂 MIUI/HyperOS Recovery 分区。",
    ),
    AssetSpec(
        key="stock_boot",
        label="原厂 Boot 备份 (boot.img)",
        kind="image",
        min_bytes=1_000_000,
        candidates=(
            BACKUPS_DIR / "latest" / "boot.img",
        ),
        description="原厂 Android boot 分区备份参考文件。",
    ),
    AssetSpec(
        key="stock_dtbo",
        label="原厂 DTBO 备份 (dtbo.img)",
        kind="image",
        min_bytes=100_000,
        candidates=(
            BACKUPS_DIR / "latest" / "dtbo.img",
        ),
        description="原厂 DTBO 分区备份参考文件。",
    ),
    AssetSpec(
        key="gpt_write",
        label="GPT 写盘镜像 (boot-lmi-gpt-write.img)",
        kind="image",
        min_bytes=500_000,
        candidates=(
            APP_DIR / "images" / "boot-lmi-gpt-write.img",
        ),
        description="划区时绕过 Android 内核写保护的 RAM-UEFI 镜像，仅在用户态写盘被拒绝时使用。",
    ),
)

SPEC_BY_KEY: Dict[str, AssetSpec] = {spec.key: spec for spec in DEFAULT_ASSET_SPECS}

MODE_REQUIREMENTS: Dict[str, Tuple[str, ...]] = {
    "ram_pure": ("fastboot", "boot_cam", "system_apfs", "kernel_xnup"),
    "ram_fast": ("fastboot", "boot_cam", "cam_apfs", "kernel_xnup"),
    "persist_full": (
        "fastboot",
        "boot_cam",
        "boot_offline",
        "system_apfs",
        "cam_apfs",
        "kernel_xnup",
    ),
    "persist_boot_only": ("fastboot", "boot_cam", "cam_apfs", "kernel_xnup"),
    "persist_recovery_only": ("fastboot", "boot_offline"),
    "restore_stock": ("fastboot", "stock_recovery"),
    "install_ksu": ("adb", "ksu_zip"),
    "carve": ("adb", "boot_cam"),
}


def format_size(num_bytes: int) -> str:
    """Format byte count into human-readable string."""
    size = float(max(0, num_bytes))
    for unit in ("B", "KB", "MB", "GB"):
        if size < 1024.0 or unit == "GB":
            return f"{int(size)} {unit}" if unit == "B" else f"{size:.2f} {unit}"
        size /= 1024.0
    return f"{size:.2f} GB"


@dataclass
class ResolvedAsset:
    """Resolution state for a configured tool or image asset."""

    spec: AssetSpec
    path: Optional[Path]
    exists: bool
    size_bytes: int
    valid: bool
    source: str  # "override", "auto", "which", "missing"


class PathManager:
    """Manages tool/image discovery, user path overrides, and persistent config."""

    def __init__(self, config_path: Path = CONFIG_PATH) -> None:
        self.config_path = Path(config_path)
        self.overrides: Dict[str, str] = {}
        self.lan_dir: str = str(DEFAULT_LAN_DIR)
        self.lan_port: int = 8899
        self.lan_allow_upload: bool = True
        self.auto_backup: bool = True
        self.ensure_runtime_dirs()
        self.load()

    def ensure_runtime_dirs(self) -> None:
        """Create local working directories if they do not exist."""
        for folder in (LOGS_DIR, BACKUPS_DIR, SCREENSHOTS_DIR, DEFAULT_LAN_DIR):
            folder.mkdir(parents=True, exist_ok=True)

    def load(self) -> None:
        """Load persisted configuration from disk if present."""
        if not self.config_path.is_file():
            return
        try:
            data = json.loads(self.config_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            return
        if isinstance(data.get("overrides"), dict):
            self.overrides = {
                str(k): str(v)
                for k, v in data["overrides"].items()
                if k in SPEC_BY_KEY and isinstance(v, str) and v.strip()
            }
        if isinstance(data.get("lan_dir"), str) and data["lan_dir"].strip():
            self.lan_dir = data["lan_dir"].strip()
        if isinstance(data.get("lan_port"), int) and 1 <= data["lan_port"] <= 65535:
            self.lan_port = data["lan_port"]
        if isinstance(data.get("lan_allow_upload"), bool):
            self.lan_allow_upload = data["lan_allow_upload"]
        if isinstance(data.get("auto_backup"), bool):
            self.auto_backup = data["auto_backup"]

    def save(self) -> None:
        """Persist current configuration to JSON."""
        self.config_path.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "overrides": self.overrides,
            "lan_dir": self.lan_dir,
            "lan_port": self.lan_port,
            "lan_allow_upload": self.lan_allow_upload,
            "auto_backup": self.auto_backup,
        }
        self.config_path.write_text(
            json.dumps(payload, indent=2, ensure_ascii=False),
            encoding="utf-8",
        )

    def set_override(self, key: str, path: Optional[str]) -> None:
        """Set or clear a manual path override for a tool or asset."""
        if key not in SPEC_BY_KEY:
            raise KeyError(f"Unknown asset key: {key}")
        if path and path.strip():
            self.overrides[key] = path.strip()
        else:
            self.overrides.pop(key, None)
        self.save()

    def resolve(self, key: str) -> ResolvedAsset:
        """Resolve a single asset key against overrides, known paths, and PATH."""
        spec = SPEC_BY_KEY[key]
        override = self.overrides.get(key)
        if override:
            candidate = Path(override)
            if candidate.is_file():
                size = candidate.stat().st_size
                return ResolvedAsset(
                    spec=spec,
                    path=candidate,
                    exists=True,
                    size_bytes=size,
                    valid=size >= spec.min_bytes,
                    source="override",
                )
            return ResolvedAsset(
                spec=spec,
                path=candidate,
                exists=False,
                size_bytes=0,
                valid=False,
                source="override",
            )

        for candidate in spec.candidates:
            if candidate.is_file():
                size = candidate.stat().st_size
                return ResolvedAsset(
                    spec=spec,
                    path=candidate,
                    exists=True,
                    size_bytes=size,
                    valid=size >= spec.min_bytes,
                    source="auto",
                )

        if spec.kind == "tool":
            exe = shutil.which(key)
            if exe:
                candidate = Path(exe)
                size = candidate.stat().st_size if candidate.is_file() else 0
                return ResolvedAsset(
                    spec=spec,
                    path=candidate,
                    exists=candidate.is_file(),
                    size_bytes=size,
                    valid=size >= spec.min_bytes,
                    source="which",
                )

        return ResolvedAsset(
            spec=spec,
            path=None,
            exists=False,
            size_bytes=0,
            valid=False,
            source="missing",
        )

    def resolve_all(self) -> Dict[str, ResolvedAsset]:
        """Resolve every known asset and tool."""
        return {spec.key: self.resolve(spec.key) for spec in DEFAULT_ASSET_SPECS}

    def validate_mode(self, mode: str) -> Tuple[bool, List[str], Dict[str, ResolvedAsset]]:
        """Check whether all prerequisites for a given mode exist and meet minimum size."""
        required_keys = MODE_REQUIREMENTS.get(mode, ())
        resolved = {key: self.resolve(key) for key in required_keys}
        errors: List[str] = []
        for key in required_keys:
            item = resolved[key]
            if not item.exists or item.path is None:
                errors.append(f"缺少 {item.spec.label}")
            elif not item.valid:
                errors.append(
                    f"{item.spec.label} 文件异常（{format_size(item.size_bytes)}，预期至少 {format_size(item.spec.min_bytes)}）"
                )
        return len(errors) == 0, errors, resolved


def resolve_apple_auth_store_exe() -> Optional[Path]:
    """Locate bundled or local ``apple-auth-store.exe`` (PyInstaller _MEIPASS, bin/, or PATH)."""
    candidates: List[Path] = []
    meipass = getattr(sys, "_MEIPASS", None)
    if meipass:
        candidates.append(Path(meipass) / "bin" / "apple-auth-store.exe")
    candidates.append(APP_DIR / "bin" / "apple-auth-store.exe")
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    for name in ("apple-auth-store.exe", "apple-auth-store"):
        found = shutil.which(name)
        if found:
            p = Path(found)
            if p.is_file():
                return p
    return None
