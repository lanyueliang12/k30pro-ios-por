# -*- coding: utf-8 -*-
"""Regression check: the asset panel on the flash tab must scroll with the wheel.

Reproduces the reported layout at 1000x650 (the asset canvas ends up shorter than the 11
rows, so `iOS 主系统镜像 (system.apfs)` is clipped at the panel edge), then verifies that
synthetic wheel events reach both that row and the final `dtbo.img` row. Saves screenshots.
"""

from __future__ import annotations

import sys
import time
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PROJECT))

import tkinter as tk  # noqa: E402

from PIL import Image, ImageDraw, ImageFont  # noqa: E402

from ui.main_window import FlasherMainWindow  # noqa: E402

OUT_DIR = PROJECT / "screenshots"
TARGET_TEXT = "iOS 主系统镜像 (system.apfs)"
LAST_TEXT = "原厂 DTBO 备份 (dtbo.img)"


def find_label(widget, text: str):
    if isinstance(widget, tk.Label) and str(widget.cget("text")).startswith(text):
        return widget
    for child in widget.winfo_children():
        found = find_label(child, text)
        if found is not None:
            return found
    return None


def pump(root: tk.Tk, seconds: float = 0.2) -> None:
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        root.update_idletasks()
        root.update()
        time.sleep(0.02)


def grab(root: tk.Tk) -> Image.Image:
    """Grab the window client area from the primary display."""
    from PIL import ImageGrab

    screen = ImageGrab.grab()  # primary display, physical pixels
    scale = screen.size[0] / root.winfo_screenwidth()
    x = int(root.winfo_rootx() * scale)
    y = int(root.winfo_rooty() * scale)
    w = int(root.winfo_width() * scale)
    h = int(root.winfo_height() * scale)
    box = (max(0, x), max(0, y), min(screen.size[0], x + w), min(screen.size[1], y + h))
    return screen.crop(box)


def fully_visible(label: tk.Label, canvas: tk.Canvas) -> bool:
    top = label.winfo_rooty()
    bottom = top + label.winfo_height()
    ctop = canvas.winfo_rooty()
    cbottom = ctop + canvas.winfo_height()
    return top >= ctop and bottom <= cbottom


def wheel(canvas: tk.Canvas, root: tk.Tk, notches: int) -> None:
    canvas.event_generate("<MouseWheel>", delta=-120 * notches, x=10, y=10)
    pump(root, 0.05)


def main() -> int:
    root = tk.Tk()
    root.geometry("1000x720+60+40")
    app = FlasherMainWindow(root)
    pump(root, 0.8)
    # Drag the splitter down to the top pane's minimum: that is the layout the user
    # reported, where the asset canvas ends right below `cam-open.apfs` and the
    # `system.apfs` row is cut in half by the panel edge.
    app._main_paned.sash_place(0, 0, 392)
    pump(root, 0.4)

    canvas = app._asset_canvas
    inner = next(w for w in canvas.winfo_children() if isinstance(w, tk.Frame))
    target = find_label(inner, TARGET_TEXT)
    last = find_label(inner, LAST_TEXT)
    if target is None or last is None:
        print("FAIL: asset rows not built")
        return 1

    region = canvas.bbox("all")
    content_h = region[3] - region[1] if region else 0
    view_h = canvas.winfo_height()
    print(f"canvas: {canvas.winfo_width()}x{view_h}  content_h={content_h}")
    print(f"initial yview={canvas.yview()}")

    if content_h <= view_h:
        print("FAIL: content fits the pane; the reported clipping does not reproduce")
        return 1
    if fully_visible(target, canvas):
        print(f"FAIL: {TARGET_TEXT} already visible before scrolling")
        return 1
    before_shot = grab(root)
    print(f"before: {TARGET_TEXT} clipped by the pane edge")

    # 1. A single notch must move the view at all.
    wheel(canvas, root, 1)
    if canvas.yview()[0] <= 0.0:
        print(f"FAIL: wheel handler did not move the view  yview={canvas.yview()}")
        return 1
    print(f"one notch: yview={canvas.yview()}")

    # 2. Wheel down until the reported row is fully inside the pane.
    for _ in range(8):
        if fully_visible(target, canvas):
            break
        wheel(canvas, root, 1)
    if not fully_visible(target, canvas):
        print(f"FAIL: {TARGET_TEXT} still clipped after wheel scrolling")
        return 1
    after_shot = grab(root)
    print(f"after: {TARGET_TEXT} fully visible  yview={canvas.yview()}")

    # 3. The final row of the list must be reachable too.
    for _ in range(40):
        if canvas.yview()[1] >= 0.999:
            break
        wheel(canvas, root, 1)
    if not fully_visible(last, canvas):
        print(f"FAIL: {LAST_TEXT} unreachable  yview={canvas.yview()}")
        return 1
    print(f"bottom: {LAST_TEXT} visible  yview={canvas.yview()}")

    # 4. Wheel back up returns to the top.
    for _ in range(40):
        if canvas.yview()[0] <= 0.0001:
            break
        canvas.event_generate("<MouseWheel>", delta=120, x=10, y=10)
        pump(root, 0.03)
    if canvas.yview()[0] > 0.0001:
        print(f"FAIL: wheel up did not return to the top  yview={canvas.yview()}")
        return 1
    print("wheel up: yview=(0.0, ...)")

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    before_path = OUT_DIR / "ui-scroll-before.png"
    after_path = OUT_DIR / "ui-scroll-after.png"
    before_shot.save(before_path)
    after_shot.save(after_path)

    font = ImageFont.truetype(r"C:\Windows\Fonts\msyh.ttc", 22)
    bar = 40
    combined = Image.new("RGB", (after_shot.width, before_shot.height + after_shot.height + bar * 2 + 8), "#0b1220")
    draw = ImageDraw.Draw(combined)
    draw.text((12, 8), "滚动前：iOS 主系统镜像 (system.apfs) 被面板底边挡住", fill="#fbbf24", font=font)
    combined.paste(before_shot, (0, bar))
    draw.text((12, bar + before_shot.height + 8), "滚动后：滚轮下滑即完整显示，可继续到最后一项", fill="#34d399", font=font)
    combined.paste(after_shot, (0, bar + before_shot.height + bar + 8))
    combined_path = OUT_DIR / "ui-scroll-check.png"
    combined.save(combined_path)
    print(f"screenshots: {combined_path}")
    print("PASS: asset panel scrolls to every row")

    root.destroy()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())