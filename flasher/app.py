"""Entry point for K30 Pro (lmi) iOS one-click flasher & LAN file server."""

from __future__ import annotations

import ctypes
import os
import sys
import tkinter as tk
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent
if str(ROOT_DIR) not in sys.path:
    sys.path.insert(0, str(ROOT_DIR))

from ui.main_window import FlasherMainWindow  # noqa: E402


def _ensure_stdio() -> None:
    """Prevent crashes when running in PyInstaller --windowed mode where stdio is None."""
    if sys.stdout is None:
        sys.stdout = open(os.devnull, "w", encoding="utf-8")
    if sys.stderr is None:
        sys.stderr = open(os.devnull, "w", encoding="utf-8")


def _enable_hidpi() -> None:
    """Improve font sharpness on high-DPI Windows displays."""
    try:
        ctypes.windll.shcore.SetProcessDpiAwareness(1)  # type: ignore[attr-defined]
    except Exception:
        pass


def main() -> int:
    """Launch the desktop flasher application."""
    _ensure_stdio()
    _enable_hidpi()
    root = tk.Tk()
    FlasherMainWindow(root)
    root.mainloop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
