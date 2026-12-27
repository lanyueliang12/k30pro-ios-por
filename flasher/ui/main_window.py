"""Desktop GUI for K30 Pro (lmi) iOS one-click flasher, LAN file server, and live logs."""

from __future__ import annotations

import os
import queue
import shutil
import subprocess
import threading
import time
import tkinter as tk
import webbrowser
from pathlib import Path
from tkinter import filedialog, messagebox, simpledialog, ttk
from typing import Callable, Dict, List, Optional, Tuple

from core.device_ops import (
    CREATE_NO_WINDOW,
    CommandError,
    FlashCancelled,
    FlasherWorkflows,
    SessionLogger,
    probe_devices,
)
from core.lan_server import LanFileServer, get_local_ipv4_addresses
from core.carve import CARVE_SIZES_GIB, RECOMMENDED_CARVE_GIB
from core.store_ctx import (
    convert_ctx_json_to_plist,
    login_and_generate_store_ctx,
    write_store_creds_plist,
)
from core.tool_paths import (
    BACKUPS_DIR,
    DEFAULT_ASSET_SPECS,
    LOGS_DIR,
    PathManager,
    format_size,
    resolve_apple_auth_store_exe,
)

try:
    from PIL import Image, ImageTk
except ImportError:  # pragma: no cover
    Image = None  # type: ignore[assignment]
    ImageTk = None  # type: ignore[assignment]

COLORS = {
    "bg": "#0f172a",
    "card": "#1e293b",
    "well": "#0b1220",
    "border": "#334155",
    "fg": "#f8fafc",
    "muted": "#94a3b8",
    "blue": "#2563eb",
    "blue_hover": "#1d4ed8",
    "emerald": "#059669",
    "teal": "#0d9488",
    "purple": "#7c3aed",
    "amber": "#d97706",
    "red": "#dc2626",
    "slate_btn": "#334155",
}

LOG_TAGS = {
    "INFO": "#e2e8f0",
    "CMD": "#38bdf8",
    "DEV": "#cbd5e1",
    "PROG": "#7dd3fc",
    "OK": "#34d399",
    "WARN": "#fbbf24",
    "ERR": "#fb7185",
}


class FlasherMainWindow:
    """Main Tkinter application window coordinating flashing, LAN sharing, and live logging."""

    def __init__(self, root: tk.Tk, paths: Optional[PathManager] = None) -> None:
        self.root = root
        self.paths = paths or PathManager()

        self._ui_queue: "queue.Queue[Tuple[str, object]]" = queue.Queue()
        self.logger = SessionLogger(
            log_dir=LOGS_DIR,
            ui_callback=lambda lvl, msg: self._ui_queue.put(("log", (lvl, msg))),
        )
        self.workflows = FlasherWorkflows(self.paths, self.logger)
        self.lan_server = LanFileServer(
            root_dir=Path(self.paths.lan_dir),
            port=self.paths.lan_port,
            allow_upload=self.paths.lan_allow_upload,
            log_callback=self.logger.log,
        )

        self._busy = False
        self._cancel_event = threading.Event()
        self._task_started_at: Optional[float] = None
        self._action_buttons: List[tk.Button] = []
        self._asset_labels: Dict[str, Tuple[tk.Label, tk.Label]] = {}
        self._shot_photo: Optional[object] = None
        self._last_shot_path: Optional[Path] = None

        self._configure_window()
        self._build_styles()
        self._build_layout()
        self.refresh_assets_ui()
        self.refresh_network_interfaces()
        self.refresh_lan_file_list()

        self.logger.log("INFO", f"工具已就绪，本次日志文件：{self.logger.log_file}")
        self.root.after(100, self._drain_ui_queue)
        self.root.after(600, self._poll_device_loop)
        self.root.after(1200, self.refresh_device_state)
        self.root.after(500, self._tick_timer_and_stats)
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)

    def _configure_window(self) -> None:
        self.root.title("K30 Pro (lmi) iOS 双模式一键刷机工具 & 局域网文件服务")
        self.root.geometry("1180x760")
        self.root.minsize(1040, 700)
        self.root.configure(bg=COLORS["bg"])

    def _build_styles(self) -> None:
        style = ttk.Style(self.root)
        try:
            style.theme_use("clam")
        except tk.TclError:
            pass
        style.configure("TNotebook", background=COLORS["bg"], borderwidth=0)
        style.configure(
            "TNotebook.Tab",
            background=COLORS["card"],
            foreground=COLORS["muted"],
            padding=(16, 8),
            font=("Microsoft YaHei UI", 10, "bold"),
        )
        style.map(
            "TNotebook.Tab",
            background=[("selected", COLORS["blue"])],
            foreground=[("selected", "#ffffff")],
        )
        style.configure(
            "Dark.Treeview",
            background=COLORS["well"],
            foreground=COLORS["fg"],
            fieldbackground=COLORS["well"],
            borderwidth=0,
            rowheight=24,
            font=("Microsoft YaHei UI", 9),
        )
        style.configure(
            "Dark.Treeview.Heading",
            background=COLORS["card"],
            foreground=COLORS["fg"],
            font=("Microsoft YaHei UI", 9, "bold"),
        )
        style.configure(
            "Dark.Horizontal.TProgressbar",
            troughcolor=COLORS["well"],
            background=COLORS["blue"],
            borderwidth=0,
            thickness=10,
        )

    def _make_btn(
        self,
        parent: tk.Widget,
        text: str,
        command: Callable[[], None],
        bg: str = COLORS["blue"],
        fg: str = "#ffffff",
        lock_during_flash: bool = False,
        font_size: int = 10,
    ) -> tk.Button:
        btn = tk.Button(
            parent,
            text=text,
            command=command,
            bg=bg,
            fg=fg,
            activebackground=bg,
            activeforeground=fg,
            disabledforeground="#94a3b8",
            relief=tk.FLAT,
            bd=0,
            cursor="hand2",
            padx=12,
            pady=7,
            font=("Microsoft YaHei UI", font_size, "bold"),
        )
        if lock_during_flash:
            self._action_buttons.append(btn)
        return btn

    def _build_layout(self) -> None:
        # 1. Top status header
        header = tk.Frame(self.root, bg=COLORS["card"], height=56, highlightthickness=1, highlightbackground=COLORS["border"])
        header.pack(fill=tk.X, padx=12, pady=(10, 6))

        left_h = tk.Frame(header, bg=COLORS["card"])
        left_h.pack(side=tk.LEFT, padx=14, pady=8)
        tk.Label(
            left_h,
            text="Redmi K30 Pro (lmi) · iOS 双模式一键刷机助手",
            bg=COLORS["card"],
            fg=COLORS["fg"],
            font=("Microsoft YaHei UI", 13, "bold"),
        ).pack(anchor="w")
        tk.Label(
            left_h,
            text="插上手机、点一个按钮就行：自动检查 → 自动备份 → 自动刷入 → 自动校验",
            bg=COLORS["card"],
            fg=COLORS["muted"],
            font=("Microsoft YaHei UI", 9),
        ).pack(anchor="w")

        right_h = tk.Frame(header, bg=COLORS["card"])
        right_h.pack(side=tk.RIGHT, padx=12, pady=8)

        self.dev_badge = tk.Label(
            right_h,
            text="● 检测设备中...",
            bg="#334155",
            fg="#e2e8f0",
            padx=12,
            pady=5,
            font=("Microsoft YaHei UI", 9, "bold"),
        )
        self.dev_badge.pack(side=tk.LEFT, padx=(0, 8))

        self._make_btn(
            right_h, "检测详情", self._on_inspect_device, bg=COLORS["slate_btn"], lock_during_flash=True, font_size=9
        ).pack(side=tk.LEFT, padx=4)
        self._make_btn(
            right_h, "备份目录", lambda: self._open_folder(BACKUPS_DIR), bg=COLORS["slate_btn"], font_size=9
        ).pack(side=tk.LEFT, padx=4)
        self._make_btn(
            right_h, "日志目录", lambda: self._open_folder(LOGS_DIR), bg=COLORS["slate_btn"], font_size=9
        ).pack(side=tk.LEFT, padx=(4, 0))

        # 2. Main center area: Notebook + Bottom Log via PanedWindow
        paned = tk.PanedWindow(
            self.root,
            orient=tk.VERTICAL,
            bg=COLORS["bg"],
            sashwidth=6,
            sashrelief=tk.FLAT,
            bd=0,
        )
        paned.pack(fill=tk.BOTH, expand=True, padx=12, pady=(0, 10))
        self._main_paned = paned

        top_pane = tk.Frame(paned, bg=COLORS["bg"])
        self.notebook = ttk.Notebook(top_pane)
        self.notebook.pack(fill=tk.BOTH, expand=True)

        tab_flash = tk.Frame(self.notebook, bg=COLORS["bg"])
        tab_lan = tk.Frame(self.notebook, bg=COLORS["bg"])
        tab_debug = tk.Frame(self.notebook, bg=COLORS["bg"])
        tab_tools = tk.Frame(self.notebook, bg=COLORS["bg"])

        self.notebook.add(tab_flash, text="  一键刷机  ")
        self.notebook.add(tab_lan, text="  局域网传文件  ")
        self.notebook.add(tab_debug, text="  iOS 抓屏抓日志  ")
        self.notebook.add(tab_tools, text="  高级与维护  ")

        self._build_flash_tab(tab_flash)
        self._build_lan_tab(tab_lan)
        self._build_debug_tab(tab_debug)
        self._build_tools_tab(tab_tools)

        # Progress bar strip
        prog_bar_frame = tk.Frame(top_pane, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        prog_bar_frame.pack(fill=tk.X, pady=(6, 0))

        self.progress_var = tk.IntVar(value=0)
        self.progress_text_var = tk.StringVar(value="就绪 · 请先连接手机或启动局域网服务")
        self.timer_var = tk.StringVar(value="00:00")

        tk.Label(
            prog_bar_frame,
            textvariable=self.progress_text_var,
            bg=COLORS["card"],
            fg=COLORS["fg"],
            font=("Microsoft YaHei UI", 9, "bold"),
        ).pack(side=tk.LEFT, padx=10, pady=6)

        self.cancel_btn = self._make_btn(
            prog_bar_frame, "中止任务", self._on_cancel_task, bg=COLORS["red"], font_size=9
        )
        self.cancel_btn.configure(state=tk.DISABLED)
        self.cancel_btn.pack(side=tk.RIGHT, padx=8, pady=4)

        tk.Label(
            prog_bar_frame,
            textvariable=self.timer_var,
            bg=COLORS["card"],
            fg="#38bdf8",
            font=("Consolas", 10, "bold"),
        ).pack(side=tk.RIGHT, padx=6)

        self.progressbar = ttk.Progressbar(
            prog_bar_frame,
            variable=self.progress_var,
            maximum=100,
            style="Dark.Horizontal.TProgressbar",
            length=220,
        )
        self.progressbar.pack(side=tk.RIGHT, padx=8, pady=6)

        # Bottom Live Log Panel
        log_pane = tk.Frame(paned, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        self._build_log_panel(log_pane)

        paned.add(top_pane, stretch="always", minsize=390)
        paned.add(log_pane, stretch="never", minsize=190)

    def _build_flash_tab(self, parent: tk.Frame) -> None:
        container = tk.Frame(parent, bg=COLORS["bg"])
        container.pack(fill=tk.BOTH, expand=True, pady=(8, 0))
        container.columnconfigure(0, weight=12)
        container.columnconfigure(1, weight=10)
        container.rowconfigure(0, weight=1)

        left_wrap = tk.Frame(container, bg=COLORS["bg"])
        left_wrap.grid(row=0, column=0, sticky="nsew", padx=(0, 8))
        left_wrap.rowconfigure(0, weight=1)
        left_wrap.columnconfigure(0, weight=1)

        # The cards stack taller than a laptop window at 150% scaling, so the left column
        # scrolls; without this the lower cards (and their buttons) simply are not on screen.
        left_canvas = tk.Canvas(left_wrap, bg=COLORS["bg"], highlightthickness=0)
        left_scroll = ttk.Scrollbar(left_wrap, orient="vertical", command=left_canvas.yview)
        left_col = tk.Frame(left_canvas, bg=COLORS["bg"])
        left_window = left_canvas.create_window((0, 0), window=left_col, anchor="nw")
        left_col.bind("<Configure>",
                      lambda e: left_canvas.configure(scrollregion=left_canvas.bbox("all")))
        left_canvas.bind("<Configure>",
                         lambda e: left_canvas.itemconfigure(left_window, width=e.width))
        left_canvas.configure(yscrollcommand=left_scroll.set)
        left_canvas.grid(row=0, column=0, sticky="nsew")
        left_scroll.grid(row=0, column=1, sticky="ns")

        def _wheel(event) -> None:
            # bind_all is needed because the wheel lands on the child widget under the
            # pointer; the bounds check keeps it from scrolling this column when the
            # pointer is over the log or the asset panel.
            x, y = event.x_root, event.y_root
            cx, cy = left_canvas.winfo_rootx(), left_canvas.winfo_rooty()
            if cx <= x <= cx + left_canvas.winfo_width() and cy <= y <= cy + left_canvas.winfo_height():
                left_canvas.yview_scroll(int(-event.delta / 120), "units")

        left_canvas.bind_all("<MouseWheel>", _wheel)

        right_col = tk.Frame(container, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        right_col.grid(row=0, column=1, sticky="nsew")

        # Card A: RAM Temporary Flash
        card_a = tk.Frame(left_col, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        card_a.pack(fill=tk.X, pady=(0, 8))
        tk.Label(
            card_a,
            text="① 先试一下（不改动手机）：只在内存里跑一遍，重启就回安卓",
            bg=COLORS["card"],
            fg="#34d399",
            font=("Microsoft YaHei UI", 10, "bold"),
        ).pack(anchor="w", padx=12, pady=(10, 2))
        tk.Label(
            card_a,
            text="什么都不改，只在内存里跑一遍 iOS。重启就回到安卓，装的 App 和下载的文件都不会保留。\n"
            "第一次用先点这个，确认能开机再往下走。",
            bg=COLORS["card"],
            fg=COLORS["muted"],
            justify=tk.LEFT,
            font=("Microsoft YaHei UI", 9),
            wraplength=560,
        ).pack(anchor="w", padx=12, pady=(0, 8))

        row_a = tk.Frame(card_a, bg=COLORS["card"])
        row_a.pack(fill=tk.X, padx=12, pady=(0, 10))
        self._make_btn(
            row_a,
            "① 临时试用（不写入手机，重启即回安卓）",
            self._on_ram_pure,
            bg=COLORS["emerald"],
            lock_during_flash=True,
        ).pack(side=tk.LEFT, fill=tk.X, expand=True)

        # Card B: Persistent Dual Boot
        card_b = tk.Frame(left_col, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        card_b.pack(fill=tk.X, pady=(0, 8))
        tk.Label(
            card_b,
            text="② 一键刷机（推荐）：装成双系统，以后开机不用再插电脑",
            bg=COLORS["card"],
            fg="#60a5fa",
            font=("Microsoft YaHei UI", 10, "bold"),
        ).pack(anchor="w", padx=12, pady=(10, 2))
        tk.Label(
            card_b,
            text="② 一键刷机（推荐）——把 iOS 装进手机的独立分区，安卓照常使用。\n"
            "刷完后：正常开机进安卓；关机后按住 [音量上 + 电源键] 直接进 iOS。以后不需要再插电脑。",
            bg=COLORS["card"],
            fg=COLORS["muted"],
            justify=tk.LEFT,
            font=("Microsoft YaHei UI", 9),
            wraplength=560,
        ).pack(anchor="w", padx=12, pady=(0, 6))

        self.var_auto_backup = tk.BooleanVar(value=True)
        self.var_flash_recovery = tk.BooleanVar(value=True)
        self.var_install_ksu = tk.BooleanVar(value=True)
        self.var_boot_ios_after = tk.BooleanVar(value=True)
        self.var_carve_size = tk.IntVar(value=64)

        # The four switches stay but move out of sight: they are the defaults a novice
        # never needs to touch, and every one of them is safe.
        opts = tk.Frame(card_b, bg=COLORS["card"])
        opts.pack(fill=tk.X, padx=10, pady=(0, 4))
        tk.Label(
            opts,
            text="自动完成：备份原厂分区 ✓　写入离线启动 ✓　安装双系统切换模块 ✓",
            bg=COLORS["card"], fg="#34d399", font=("Microsoft YaHei UI", 8),
        ).pack(anchor="w")

        size_row = tk.Frame(card_b, bg=COLORS["card"])
        size_row.pack(fill=tk.X, padx=10, pady=(2, 4))
        tk.Label(
            size_row,
            text="iOS 独立空间：",
            bg=COLORS["card"], fg=COLORS["fg"], font=("Microsoft YaHei UI", 9),
        ).pack(side=tk.LEFT)
        size_choices = tk.Frame(size_row, bg=COLORS["card"])
        size_choices.pack(side=tk.LEFT, padx=(6, 0))
        for idx, gib in enumerate(CARVE_SIZES_GIB):
            note = f"{gib} GB" + ("（推荐）" if gib == RECOMMENDED_CARVE_GIB else "")
            tk.Radiobutton(
                size_choices,
                text=note,
                variable=self.var_carve_size,
                value=gib,
                bg=COLORS["card"],
                fg=COLORS["fg"],
                selectcolor=COLORS["well"],
                activebackground=COLORS["card"],
                activeforeground=COLORS["fg"],
                font=("Microsoft YaHei UI", 9),
            ).grid(row=idx // 4, column=idx % 4, sticky="w", padx=(8, 0), pady=1)
        tk.Label(
            size_row,
            text="（手机已有独立分区时此项不生效）",
            bg=COLORS["card"], fg=COLORS["muted"], font=("Microsoft YaHei UI", 8),
        ).pack(side=tk.LEFT, padx=(8, 0))
        self._advanced_opts = tk.Frame(card_b, bg=COLORS["card"])
        for var, label, r, c in (
            (self.var_auto_backup, "刷前自动 Root 备份原厂 boot/recovery/dtbo", 0, 0),
            (self.var_flash_recovery, "写入 offline 镜像到 recovery 分区", 0, 1),
            (self.var_install_ksu, "完成后安装 KernelSU 切换模块", 1, 0),
            (self.var_boot_ios_after, "刷机完成后自动进入 iOS（关掉则回 Android 装模块）", 1, 1),
        ):
            tk.Checkbutton(
                self._advanced_opts,
                text=label,
                variable=var,
                bg=COLORS["card"],
                fg=COLORS["fg"],
                selectcolor=COLORS["well"],
                activebackground=COLORS["card"],
                activeforeground=COLORS["fg"],
                font=("Microsoft YaHei UI", 9),
            ).grid(row=r, column=c, sticky="w", padx=4, pady=1)

        row_b = tk.Frame(card_b, bg=COLORS["card"])
        row_b.pack(fill=tk.X, padx=12, pady=(2, 10))
        self._make_btn(
            row_b,
            "② 一键刷机（自动备份 · 自动校验 · 完成后可用双系统）",
            self._on_persist_full,
            bg=COLORS["purple"],
            lock_during_flash=True,
        ).pack(side=tk.LEFT, fill=tk.X, expand=True, padx=(0, 6))
        self._make_btn(
            row_b,
            "只更新系统文件（保留我的资料）",
            self._on_persist_boot_only,
            bg=COLORS["blue"],
            lock_during_flash=True,
        ).pack(side=tk.LEFT, fill=tk.X, expand=True)

        # Card B2: one-click restore
        card_r = tk.Frame(left_col, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        card_r.pack(fill=tk.X, pady=(0, 8))
        tk.Label(
            card_r,
            text="③ 一键还原（回到刷机前的样子）",
            bg=COLORS["card"],
            fg="#fbbf24",
            font=("Microsoft YaHei UI", 10, "bold"),
        ).pack(anchor="w", padx=12, pady=(10, 2))
        tk.Label(
            card_r,
            text="删掉 iOS 占用的分区（把 64GB 还给安卓）、恢复原厂 recovery、清除启动标志、卸载切换模块。\n"
            "iOS 里的资料会全部丢失，且无法找回。",
            bg=COLORS["card"],
            fg=COLORS["muted"],
            justify=tk.LEFT,
            font=("Microsoft YaHei UI", 9),
            wraplength=560,
        ).pack(anchor="w", padx=12, pady=(0, 6))
        self._make_btn(
            card_r,
            "③ 一键还原（需要 root · 不可撤销）",
            self._on_restore_factory,
            bg=COLORS["amber"],
            lock_during_flash=True,
        ).pack(fill=tk.X, padx=12, pady=(0, 10))

        # Card C: novice guidance -- what to do if the button above refuses to run
        card_c = tk.Frame(left_col, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        card_c.pack(fill=tk.X, pady=(8, 0))
        tk.Label(
            card_c,
            text="出问题怎么办",
            bg=COLORS["card"],
            fg="#fbbf24",
            font=("Microsoft YaHei UI", 10, "bold"),
        ).pack(anchor="w", padx=12, pady=(10, 4))
        tk.Label(
            card_c,
            text="• 点「一键刷机」前会自动检查手机状态，有问题会直接用中文告诉你缺什么、怎么补。\n"
            "• 刷机中途失败会自动生成一个诊断包（screenshots\\diagnostic_*.zip），把它发给帮你刷机的人即可。\n"
            "• 想回到原样：点「一键还原」。备份、分区表快照、日志都在后台自动完成，不需要你自己管。\n"
            "• 更细的工具（单独备份、分区表快照、抓屏抓日志）在「高级与维护」页，平时用不到。",
            bg=COLORS["card"],
            fg=COLORS["muted"],
            justify=tk.LEFT,
            font=("Microsoft YaHei UI", 9),
            wraplength=560,
        ).pack(anchor="w", padx=12, pady=(0, 10))

        # Right Column: Asset & Path Readiness Panel
        top_r = tk.Frame(right_col, bg=COLORS["card"])
        top_r.pack(fill=tk.X, padx=12, pady=(10, 4))
        tk.Label(
            top_r,
            text="刷机组件与镜像状态",
            bg=COLORS["card"],
            fg=COLORS["fg"],
            font=("Microsoft YaHei UI", 10, "bold"),
        ).pack(side=tk.LEFT)
        tk.Label(
            top_r,
            text="滚轮 / 拖动滚动条查看全部",
            bg=COLORS["card"],
            fg=COLORS["muted"],
            font=("Microsoft YaHei UI", 8),
        ).pack(side=tk.LEFT, padx=(8, 0))
        self._make_btn(top_r, "刷新校验", self.refresh_assets_ui, bg=COLORS["slate_btn"], font_size=8).pack(side=tk.RIGHT)

        list_frame = tk.Frame(right_col, bg=COLORS["well"])
        list_frame.pack(fill=tk.BOTH, expand=True, padx=10, pady=(2, 10))

        canvas = tk.Canvas(list_frame, bg=COLORS["well"], highlightthickness=0)
        scrollbar = ttk.Scrollbar(list_frame, orient="vertical", command=canvas.yview)
        inner = tk.Frame(canvas, bg=COLORS["well"])
        inner.bind("<Configure>", lambda e: canvas.configure(scrollregion=canvas.bbox("all")))
        canvas_win = canvas.create_window((0, 0), window=inner, anchor="nw")
        canvas.bind("<Configure>", lambda e: canvas.itemconfigure(canvas_win, width=e.width))
        canvas.configure(yscrollcommand=scrollbar.set)
        scrollbar.pack(side=tk.RIGHT, fill=tk.Y)
        canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        self._asset_canvas = canvas
        self._bind_wheel_scroll(canvas)

        for spec in DEFAULT_ASSET_SPECS:
            row = tk.Frame(inner, bg=COLORS["well"], pady=4, padx=6)
            row.pack(fill=tk.X, pady=1)
            hdr = tk.Frame(row, bg=COLORS["well"])
            hdr.pack(fill=tk.X)
            tk.Label(
                hdr,
                text=spec.label,
                bg=COLORS["well"],
                fg=COLORS["fg"],
                font=("Microsoft YaHei UI", 9, "bold"),
            ).pack(side=tk.LEFT)

            btn_box = tk.Frame(hdr, bg=COLORS["well"])
            btn_box.pack(side=tk.RIGHT)
            tk.Button(
                btn_box,
                text="指定",
                command=lambda k=spec.key: self._pick_asset_override(k),
                bg=COLORS["slate_btn"],
                fg="#fff",
                bd=0,
                padx=6,
                pady=1,
                font=("Microsoft YaHei UI", 8),
                cursor="hand2",
            ).pack(side=tk.LEFT, padx=(0, 3))
            tk.Button(
                btn_box,
                text="默认",
                command=lambda k=spec.key: self._clear_asset_override(k),
                bg="#1f2937",
                fg=COLORS["muted"],
                bd=0,
                padx=6,
                pady=1,
                font=("Microsoft YaHei UI", 8),
                cursor="hand2",
            ).pack(side=tk.LEFT)

            status_lbl = tk.Label(row, text="", bg=COLORS["well"], fg=COLORS["muted"], font=("Microsoft YaHei UI", 8))
            status_lbl.pack(anchor="w")
            path_lbl = tk.Label(row, text="", bg=COLORS["well"], fg="#64748b", font=("Consolas", 8))
            path_lbl.pack(anchor="w")
            self._asset_labels[spec.key] = (status_lbl, path_lbl)

        # Device / partition state: what the phone looks like right now, as opposed to
        # which files exist on disk. Filled by refresh_device_state().
        state_card = tk.Frame(right_col, bg=COLORS["well"], highlightthickness=0)
        # Above the asset list: that list expands, so a card packed after it would be
        # pushed off the bottom of a short window.
        state_card.pack(fill=tk.X, padx=10, pady=(0, 8), before=list_frame)
        head = tk.Frame(state_card, bg=COLORS["well"])
        head.pack(fill=tk.X, padx=6, pady=(6, 2))
        tk.Label(head, text="手机与分区状态", bg=COLORS["well"], fg=COLORS["fg"],
                 font=("Microsoft YaHei UI", 9, "bold")).pack(side=tk.LEFT)
        self._make_btn(head, "刷新", self.refresh_device_state, bg=COLORS["slate_btn"], font_size=8
                       ).pack(side=tk.RIGHT)

        self.device_state_text = tk.Text(
            state_card, height=9, bg=COLORS["well"], fg=COLORS["muted"], bd=0,
            font=("Microsoft YaHei UI", 8), wrap="word", highlightthickness=0,
        )
        self.device_state_text.pack(fill=tk.X, padx=6, pady=(0, 6))
        self.device_state_text.configure(state=tk.DISABLED)

    def refresh_device_state(self) -> None:
        """Fill the state box: where the phone is, and what its partition table looks like."""
        if getattr(self, "_state_busy", False):
            return
        self._state_busy = True

        def _worker() -> None:
            lines: List[str] = []
            try:
                snap = probe_devices(self.paths, deep_android=True)
                mode_text = {
                    "android": "安卓系统（ADB 已连接）",
                    "android_auth": "安卓（ADB 未授权，请在手机上点允许）",
                    "fastboot": "小米 Fastboot",
                    "xnuloader": "XNU Loader（iOS 加载器）",
                    "usb_console": "iOS 运行中（USB 串口 Console）",
                    "usb_mtp": "iOS 运行中（USB 串口 + MTP）",
                    "disconnected": "未连接",
                }.get(snap.mode, snap.mode)
                lines.append(f"设备：{mode_text}")
                if snap.serial:
                    lines.append(f"序列号：{snap.serial}")
                if snap.product:
                    lines.append(f"机型：{snap.product}" + ("" if snap.product in ("lmi", "lmipro") else "（不支持）"))
                if snap.mode in ("usb_console", "usb_mtp"):
                    port = snap.usb_mtp_port if snap.mode == "usb_mtp" else snap.usb_console_port
                    if port:
                        lines.append(f"串口：{port}（115200 8N1）")
                    if snap.mode == "usb_console":
                        lines.append("这是 iOS 的 USB 串口 Console（不是刷机模式）；串口输入 return 可回加载器，刷机请重启到 Android 或 Fastboot。")
                    else:
                        lines.append("这是 iOS 的 USB 串口 + MTP 模式（不是刷机模式）；要刷机请重启到 Android 或 Fastboot。")

                if snap.mode == "android":
                    lines.append(f"root：{'已授权' if snap.has_root else '未授权（分区读写不可用）'}")
                    if snap.has_root:
                        lines.append(f"darwin 分区：{'存在' if snap.has_darwin else '不存在'}")
                        adb = self.paths.resolve("adb").path
                        misc = "无法读取"
                        if adb is not None:
                            try:
                                q = subprocess.run(
                                    [str(adb), "-s", snap.serial, "shell", "su", "-c",
                                     "grep -q boot-recovery /dev/block/by-name/misc && echo FOUND || echo CLEAN"],
                                    capture_output=True, text=True, timeout=20,
                                )
                                misc = "残留 boot-recovery（重启可能被带回 iOS）" if "FOUND" in q.stdout else "干净"
                            except (OSError, subprocess.SubprocessError):
                                pass
                            lines.append(f"misc 标志：{misc}")
                    lines.append("BL 锁：只能进 Fastboot 读取（系统内会被隐藏）")
                elif snap.mode == "fastboot":
                    fb = self.paths.resolve("fastboot").path
                    if fb is not None:
                        try:
                            q = subprocess.run([str(fb), "-s", snap.serial, "getvar", "unlocked"],
                                               capture_output=True, text=True, timeout=15)
                            out = (q.stdout or "") + (q.stderr or "")
                            locked = "unlocked: no" in out.lower()
                            lines.append(f"BL 锁：{'未解锁' if locked else '已解锁'}")
                        except (OSError, subprocess.SubprocessError):
                            lines.append("BL 锁：读取失败")
                else:
                    lines.append("BL 锁：进入 Fastboot 后才能读取")

                gpt_dir = BACKUPS_DIR / "gpt"
                snaps = sorted(gpt_dir.glob("gpt-*-*-primary.bin")) if gpt_dir.exists() else []
                if snaps:
                    labels = sorted({p.name.split("-")[2] for p in snaps})
                    lines.append(f"分区表快照：{', '.join(labels)}（{len(snaps)} 份）")
                else:
                    lines.append("分区表快照：无（刷机时会自动记录）")
                lines.append("离线启动槽：需在加载器里检查")
            except Exception as exc:
                lines.append(f"读取状态失败：{exc}")

            text = "\n".join(lines)
            self.root.after(0, lambda: self._set_device_state(text))
            self._state_busy = False

        threading.Thread(target=_worker, daemon=True).start()

    def _set_device_state(self, text: str) -> None:
        self.device_state_text.configure(state=tk.NORMAL)
        self.device_state_text.delete("1.0", tk.END)
        self.device_state_text.insert(tk.END, text)
        self.device_state_text.configure(state=tk.DISABLED)

    def _bind_wheel_scroll(self, canvas: tk.Canvas) -> None:
        """Route wheel / trackpad scrolling to ``canvas`` whenever the pointer is over it.

        The asset panel holds 11 spec rows, so on a laptop-sized window (the default is
        1160x840 but the user may see ~940x710) the last rows sit below the pane edge and
        are unreachable with the thin scrollbar alone. Binding on the "all" bindtag keeps a
        single handler valid for every row, label and button created inside the canvas.
        """

        def _scroll(event) -> Optional[str]:
            node = getattr(event, "widget", None)
            while node is not None and node is not canvas:
                node = getattr(node, "master", None)
            if node is None:
                return None
            num = getattr(event, "num", None)
            if num == 4:  # X11 wheel up
                canvas.yview_scroll(-3, "units")
            elif num == 5:  # X11 wheel down
                canvas.yview_scroll(3, "units")
            else:
                delta = int(getattr(event, "delta", 0) or 0)
                if delta == 0:
                    return None
                # Windows reports +-120 per notch, precision trackpads send smaller steps.
                magnitude = max(1, abs(delta) // 120)
                canvas.yview_scroll((-1 if delta > 0 else 1) * magnitude * 2, "units")
            return "break"

        for sequence in ("<MouseWheel>", "<Button-4>", "<Button-5>"):
            canvas.bind_all(sequence, _scroll, add="+")

    def _build_tools_tab(self, parent: tk.Frame) -> None:
        """Everything the one-click flow already does on its own, exposed for repair work."""
        wrap = tk.Frame(parent, bg=COLORS["bg"])
        wrap.pack(fill=tk.BOTH, expand=True, pady=(8, 0))

        tk.Label(
            wrap,
            text="这里的按钮都在「一键刷机」里自动执行过。只有出问题、或要做单项操作时才需要手动点。",
            bg=COLORS["bg"], fg=COLORS["muted"], font=("Microsoft YaHei UI", 9),
        ).pack(anchor="w", padx=4, pady=(0, 6))

        def card(title: str, color: str) -> tk.Frame:
            f = tk.Frame(wrap, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
            f.pack(fill=tk.X, pady=(0, 8))
            tk.Label(f, text=title, bg=COLORS["card"], fg=color,
                     font=("Microsoft YaHei UI", 10, "bold")).pack(anchor="w", padx=12, pady=(8, 4))
            return f

        c1 = card("维护动作", "#fbbf24")
        r1 = tk.Frame(c1, bg=COLORS["card"]); r1.pack(fill=tk.X, padx=12, pady=(0, 8))
        for text, cmd, bg in (
            ("从 darwin 启动（需插电脑 · 保留数据）", self._on_ram_fast, COLORS["teal"]),
            ("仅备份原厂分区", self._on_backup_only, COLORS["slate_btn"]),
            ("安装 KSU 切换模块", self._on_install_ksu, COLORS["slate_btn"]),
        ):
            self._make_btn(r1, text, cmd, bg=bg, lock_during_flash=True, font_size=9
                           ).pack(side=tk.LEFT, expand=True, fill=tk.X, padx=(0, 5))
        r1b = tk.Frame(c1, bg=COLORS["card"]); r1b.pack(fill=tk.X, padx=12, pady=(0, 8))
        for text, cmd, bg in (
            ("还原原厂 Recovery", self._on_restore_stock, COLORS["amber"]),
            ("重启进 Fastboot", self._on_reboot_bootloader, COLORS["slate_btn"]),
            ("清除 misc 启动标志", self._on_erase_misc, COLORS["slate_btn"]),
        ):
            self._make_btn(r1b, text, cmd, bg=bg, lock_during_flash=True, font_size=9
                           ).pack(side=tk.LEFT, expand=True, fill=tk.X, padx=(0, 5))

        c2 = card("自检与诊断", "#60a5fa")
        r2 = tk.Frame(c2, bg=COLORS["card"]); r2.pack(fill=tk.X, padx=12, pady=(0, 8))
        for text, cmd in (
            ("重新自检", self._on_preflight),
            ("记录镜像指纹", self._on_build_manifest),
            ("校验镜像指纹", self._on_verify_images),
            ("打包诊断包", self._on_diagnostic),
            ("登录 Apple ID", self._on_apple_id_login),
            ("导入 ctx.json", self._on_import_store_ctx),
        ):
            self._make_btn(r2, text, cmd, bg=COLORS["slate_btn"], lock_during_flash=True, font_size=9
                           ).pack(side=tk.LEFT, expand=True, fill=tk.X, padx=(0, 5))

        c3 = card("分区表（GPT）", "#a78bfa")
        r3 = tk.Frame(c3, bg=COLORS["card"]); r3.pack(fill=tk.X, padx=12, pady=(0, 8))
        for text, cmd in (
            ("记录 GPT 快照", self._on_gpt_snapshot),
            ("校验分区表差异", self._on_gpt_verify),
        ):
            self._make_btn(r3, text, cmd, bg=COLORS["slate_btn"], lock_during_flash=True, font_size=9
                           ).pack(side=tk.LEFT, expand=True, fill=tk.X, padx=(0, 5))
        tk.Label(
            c3,
            text="刷机流程里会自动记录「划分前」和「划分后」两份快照，不需要手动点；"
                 "这里只是补记录或复查。写回分区表（还原）仍走「一键还原」，并会二次确认。",
            bg=COLORS["card"], fg=COLORS["muted"], justify=tk.LEFT,
            font=("Microsoft YaHei UI", 8), wraplength=760,
        ).pack(anchor="w", padx=12, pady=(0, 8))

    def _build_lan_tab(self, parent: tk.Frame) -> None:
        wrap = tk.Frame(parent, bg=COLORS["bg"])
        wrap.pack(fill=tk.BOTH, expand=True, pady=(8, 0))

        ctrl = tk.Frame(wrap, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        ctrl.pack(fill=tk.X, pady=(0, 8))

        tk.Label(
            ctrl,
            text="一键局域网文件传输（支持 IPA / DEB 断点续传下载与手机反向上传）",
            bg=COLORS["card"],
            fg="#38bdf8",
            font=("Microsoft YaHei UI", 10, "bold"),
        ).pack(anchor="w", padx=12, pady=(10, 6))

        # Row 1: Shared directory
        r1 = tk.Frame(ctrl, bg=COLORS["card"])
        r1.pack(fill=tk.X, padx=12, pady=3)
        tk.Label(r1, text="共享目录：", bg=COLORS["card"], fg=COLORS["fg"], font=("Microsoft YaHei UI", 9)).pack(side=tk.LEFT)
        self.lan_dir_var = tk.StringVar(value=self.paths.lan_dir)
        tk.Entry(
            r1,
            textvariable=self.lan_dir_var,
            bg=COLORS["well"],
            fg=COLORS["fg"],
            insertbackground="#fff",
            relief=tk.FLAT,
            font=("Consolas", 9),
        ).pack(side=tk.LEFT, fill=tk.X, expand=True, padx=6, ipady=4)
        self._make_btn(r1, "浏览目录", self._on_choose_lan_dir, bg=COLORS["slate_btn"], font_size=9).pack(side=tk.LEFT, padx=3)
        self._make_btn(r1, "添加文件 (.ipa/.deb)", self._on_add_files_to_lan, bg=COLORS["slate_btn"], font_size=9).pack(side=tk.LEFT, padx=3)
        self._make_btn(r1, "登录 Apple ID 生成凭证", self._on_apple_id_login, bg=COLORS["blue"], font_size=9).pack(side=tk.LEFT, padx=3)
        self._make_btn(r1, "打开目录", lambda: self._open_folder(Path(self.lan_dir_var.get())), bg=COLORS["slate_btn"], font_size=9).pack(side=tk.LEFT)

        # Row 2: NIC IP, Port, Upload toggle, Start/Stop
        r2 = tk.Frame(ctrl, bg=COLORS["card"])
        r2.pack(fill=tk.X, padx=12, pady=6)
        tk.Label(r2, text="网卡 IP：", bg=COLORS["card"], fg=COLORS["fg"], font=("Microsoft YaHei UI", 9)).pack(side=tk.LEFT)
        self.lan_ip_var = tk.StringVar()
        self.lan_ip_combo = ttk.Combobox(r2, textvariable=self.lan_ip_var, state="readonly", width=28)
        self.lan_ip_combo.pack(side=tk.LEFT, padx=6)
        self.lan_ip_combo.bind("<<ComboboxSelected>>", lambda _e: self._update_lan_url_display())
        self._make_btn(r2, "刷新网卡", self.refresh_network_interfaces, bg=COLORS["slate_btn"], font_size=8).pack(side=tk.LEFT, padx=(0, 10))

        tk.Label(r2, text="端口：", bg=COLORS["card"], fg=COLORS["fg"], font=("Microsoft YaHei UI", 9)).pack(side=tk.LEFT)
        self.lan_port_var = tk.StringVar(value=str(self.paths.lan_port))
        tk.Entry(
            r2,
            textvariable=self.lan_port_var,
            width=7,
            bg=COLORS["well"],
            fg=COLORS["fg"],
            insertbackground="#fff",
            relief=tk.FLAT,
            font=("Consolas", 10),
        ).pack(side=tk.LEFT, padx=6, ipady=3)

        self.lan_upload_var = tk.BooleanVar(value=self.paths.lan_allow_upload)
        tk.Checkbutton(
            r2,
            text="允许手机上传到 _uploads/",
            variable=self.lan_upload_var,
            bg=COLORS["card"],
            fg=COLORS["fg"],
            selectcolor=COLORS["well"],
            activebackground=COLORS["card"],
            font=("Microsoft YaHei UI", 9),
        ).pack(side=tk.LEFT, padx=8)

        self.lan_toggle_btn = self._make_btn(r2, "启动局域网服务", self._on_toggle_lan_server, bg=COLORS["emerald"], font_size=10)
        self.lan_toggle_btn.pack(side=tk.RIGHT)

        # Row 3: URL & stats banner
        r3 = tk.Frame(ctrl, bg=COLORS["well"], highlightthickness=1, highlightbackground=COLORS["border"])
        r3.pack(fill=tk.X, padx=12, pady=(2, 10))
        self.lan_url_var = tk.StringVar(value="服务未启动")
        self.lan_stats_var = tk.StringVar(value="请求: 0 | 下行: 0 B | 上传: 0 个")
        tk.Label(
            r3,
            text="手机 Safari / Filza 访问：",
            bg=COLORS["well"],
            fg=COLORS["muted"],
            font=("Microsoft YaHei UI", 9),
        ).pack(side=tk.LEFT, padx=(10, 4), pady=8)
        tk.Label(
            r3,
            textvariable=self.lan_url_var,
            bg=COLORS["well"],
            fg="#38bdf8",
            font=("Consolas", 11, "bold"),
        ).pack(side=tk.LEFT, padx=4)
        self._make_btn(r3, "复制地址", self._on_copy_lan_url, bg=COLORS["blue"], font_size=8).pack(side=tk.LEFT, padx=6)
        self._make_btn(r3, "本机预览", self._on_open_lan_browser, bg=COLORS["slate_btn"], font_size=8).pack(side=tk.LEFT)
        tk.Label(
            r3,
            textvariable=self.lan_stats_var,
            bg=COLORS["well"],
            fg="#a7f3d0",
            font=("Microsoft YaHei UI", 9),
        ).pack(side=tk.RIGHT, padx=10)

        # File listing treeview
        list_card = tk.Frame(wrap, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        list_card.pack(fill=tk.BOTH, expand=True)
        bar = tk.Frame(list_card, bg=COLORS["card"])
        bar.pack(fill=tk.X, padx=12, pady=(8, 4))
        tk.Label(
            bar,
            text="共享目录当前文件（放进这里的 .ipa/.deb 会实时出现在手机网页）",
            bg=COLORS["card"],
            fg=COLORS["fg"],
            font=("Microsoft YaHei UI", 9, "bold"),
        ).pack(side=tk.LEFT)
        self._make_btn(bar, "刷新文件列表", self.refresh_lan_file_list, bg=COLORS["slate_btn"], font_size=8).pack(side=tk.RIGHT)

        tree_wrap = tk.Frame(list_card, bg=COLORS["well"])
        tree_wrap.pack(fill=tk.BOTH, expand=True, padx=10, pady=(0, 10))
        self.lan_tree = ttk.Treeview(
            tree_wrap,
            columns=("kind", "size", "mtime"),
            show="tree headings",
            style="Dark.Treeview",
        )
        self.lan_tree.heading("#0", text="文件名")
        self.lan_tree.heading("kind", text="类型")
        self.lan_tree.heading("size", text="大小")
        self.lan_tree.heading("mtime", text="修改时间")
        self.lan_tree.column("#0", width=480)
        self.lan_tree.column("kind", width=110, anchor="center")
        self.lan_tree.column("size", width=120, anchor="e")
        self.lan_tree.column("mtime", width=160, anchor="center")
        yscroll = ttk.Scrollbar(tree_wrap, orient="vertical", command=self.lan_tree.yview)
        self.lan_tree.configure(yscrollcommand=yscroll.set)
        self.lan_tree.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        yscroll.pack(side=tk.RIGHT, fill=tk.Y)

    def _build_debug_tab(self, parent: tk.Frame) -> None:
        wrap = tk.Frame(parent, bg=COLORS["bg"])
        wrap.pack(fill=tk.BOTH, expand=True, pady=(8, 0))

        bar = tk.Frame(wrap, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        bar.pack(fill=tk.X, pady=(0, 8))
        tk.Label(
            bar,
            text="iOS 实时调试（自动识别 XNU Loader / USB 串口）",
            bg=COLORS["card"],
            fg=COLORS["fg"],
            font=("Microsoft YaHei UI", 10, "bold"),
        ).pack(side=tk.LEFT, padx=12, pady=10)

        self._make_btn(
            bar, "抓取日志（自动）", self._on_xnu_log, bg=COLORS["blue"], lock_during_flash=True, font_size=9
        ).pack(side=tk.LEFT, padx=4, pady=6)
        self._make_btn(
            bar, "截取 iOS 屏幕（自动）", self._on_xnu_screenshot, bg=COLORS["emerald"], lock_during_flash=True, font_size=9
        ).pack(side=tk.LEFT, padx=4, pady=6)
        self._make_btn(
            bar, "安全停止并保存（自动）", self._on_xnu_stop, bg=COLORS["amber"], lock_during_flash=True, font_size=9
        ).pack(side=tk.LEFT, padx=4, pady=6)
        self._make_btn(
            bar, "停止并重启回 Android（自动）", self._on_xnu_stop_reboot, bg=COLORS["red"], lock_during_flash=True, font_size=9
        ).pack(side=tk.LEFT, padx=4, pady=6)

        viewer = tk.Frame(wrap, bg=COLORS["card"], highlightthickness=1, highlightbackground=COLORS["border"])
        viewer.pack(fill=tk.BOTH, expand=True)
        self.shot_info_var = tk.StringVar(value="点击 [截取 iOS 屏幕] 后将在此实时显示手机画面（并自动保存 PNG 至 screenshots/）。")
        tk.Label(
            viewer,
            textvariable=self.shot_info_var,
            bg=COLORS["card"],
            fg=COLORS["muted"],
            font=("Microsoft YaHei UI", 9),
        ).pack(anchor="w", padx=12, pady=(8, 4))

        self.shot_label = tk.Label(
            viewer,
            text="暂无截图",
            bg=COLORS["well"],
            fg="#64748b",
            font=("Microsoft YaHei UI", 11),
        )
        self.shot_label.pack(fill=tk.BOTH, expand=True, padx=10, pady=(0, 10))

    def _build_log_panel(self, parent: tk.Frame) -> None:
        top = tk.Frame(parent, bg=COLORS["card"])
        top.pack(fill=tk.X, padx=10, pady=(6, 4))
        tk.Label(
            top,
            text="实时刷机与服务日志",
            bg=COLORS["card"],
            fg=COLORS["fg"],
            font=("Microsoft YaHei UI", 10, "bold"),
        ).pack(side=tk.LEFT)

        self.auto_scroll_var = tk.BooleanVar(value=True)
        tk.Checkbutton(
            top,
            text="自动滚屏",
            variable=self.auto_scroll_var,
            bg=COLORS["card"],
            fg=COLORS["muted"],
            selectcolor=COLORS["well"],
            activebackground=COLORS["card"],
            font=("Microsoft YaHei UI", 9),
        ).pack(side=tk.RIGHT, padx=6)
        self._make_btn(top, "清空", self._on_clear_log, bg=COLORS["slate_btn"], font_size=8).pack(side=tk.RIGHT, padx=3)
        self._make_btn(top, "导出日志...", self._on_export_log, bg=COLORS["slate_btn"], font_size=8).pack(side=tk.RIGHT, padx=3)

        body = tk.Frame(parent, bg=COLORS["well"])
        body.pack(fill=tk.BOTH, expand=True, padx=8, pady=(0, 8))
        self.log_text = tk.Text(
            body,
            height=9,
            bg=COLORS["well"],
            fg=COLORS["fg"],
            insertbackground="#fff",
            relief=tk.FLAT,
            wrap=tk.WORD,
            font=("Consolas", 9),
            state=tk.DISABLED,
        )
        scroll = ttk.Scrollbar(body, orient="vertical", command=self.log_text.yview)
        self.log_text.configure(yscrollcommand=scroll.set)
        self.log_text.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)
        scroll.pack(side=tk.RIGHT, fill=tk.Y)

        for tag_name, color in LOG_TAGS.items():
            self.log_text.tag_configure(tag_name, foreground=color)

    # --- UI Queue, Polling & Timer ---

    def _drain_ui_queue(self) -> None:
        processed = 0
        while processed < 80:
            try:
                kind, payload = self._ui_queue.get_nowait()
            except queue.Empty:
                break
            processed += 1
            if kind == "log":
                lvl, msg = payload  # type: ignore[misc]
                self._append_log_line(str(lvl), str(msg))
            elif kind == "progress":
                pct, txt = payload  # type: ignore[misc]
                self.progress_var.set(int(pct))
                self.progress_text_var.set(str(txt))
            elif kind == "shot":
                self._display_screenshot(Path(str(payload)))
            elif kind == "done":
                ok, final_msg = payload  # type: ignore[misc]
                self._set_busy(False)
                self.root.after(300, self.refresh_device_state)
                self.root.after(300, self.refresh_assets_ui)
                if ok:
                    self.progress_var.set(100)
                    self.progress_text_var.set(str(final_msg))
                else:
                    self.progress_text_var.set(f"失败：{final_msg}")
            elif kind == "device":
                self._apply_device_snapshot(payload)  # type: ignore[arg-type]
            elif kind == "lan_stopped":
                self.lan_toggle_btn.configure(text="启动局域网服务", bg=COLORS["emerald"], state=tk.NORMAL)
                self._update_lan_url_display()
            elif kind == "ask_2fa":
                prompt_text, box, evt = payload  # type: ignore[misc]
                try:
                    code = simpledialog.askstring(
                        "Apple ID 双重认证",
                        str(prompt_text),
                        parent=self.root,
                    )
                    box["code"] = code
                finally:
                    evt.set()
            elif kind == "apple_login_done":
                ok_login, detail = payload  # type: ignore[misc]
                self._on_apple_id_login_finished(bool(ok_login), detail)
        self.root.after(80, self._drain_ui_queue)

    def _append_log_line(self, level: str, msg: str) -> None:
        ts = time.strftime("%H:%M:%S")
        tag = level if level in LOG_TAGS else "INFO"
        self.log_text.configure(state=tk.NORMAL)
        self.log_text.insert(tk.END, f"[{ts}] [{level:<4}] {msg}\n", tag)
        # Keep memory bounded while showing a rich scrollback.
        line_count = int(self.log_text.index("end-1c").split(".")[0])
        if line_count > 3500:
            self.log_text.delete("1.0", "500.0")
        if self.auto_scroll_var.get():
            self.log_text.see(tk.END)
        self.log_text.configure(state=tk.DISABLED)

    def _tick_timer_and_stats(self) -> None:
        if self._busy and self._task_started_at is not None:
            elapsed = int(time.monotonic() - self._task_started_at)
            mins, secs = divmod(elapsed, 60)
            self.timer_var.set(f"{mins:02d}:{secs:02d}")
        if self.lan_server.is_running:
            st = self.lan_server.get_stats()
            self.lan_stats_var.set(
                f"请求: {st.total_requests} | 下行: {format_size(st.bytes_sent)} | "
                f"上传: {st.uploads_count} 个 ({format_size(st.bytes_received)})"
            )
        self.root.after(500, self._tick_timer_and_stats)

    def _poll_device_loop(self) -> None:
        if not self._busy:
            def _bg_probe() -> None:
                snap = probe_devices(self.paths, deep_android=False)
                self._ui_queue.put(("device", snap))

            threading.Thread(target=_bg_probe, daemon=True).start()
        self.root.after(2600, self._poll_device_loop)

    def _apply_device_snapshot(self, snap: object) -> None:
        mode = getattr(snap, "mode", "disconnected")
        text = getattr(snap, "summary_text", "未检测到设备")
        style_map = {
            "xnuloader": ("#065f46", "#6ee7b7"),
            "fastboot": ("#1e3a8a", "#93c5fd"),
            "android": ("#0f766e", "#99f6e4"),
            "android_auth": ("#78350f", "#fde68a"),
            "usb_console": ("#4c1d95", "#ddd6fe"),
            "usb_mtp": ("#4c1d95", "#ddd6fe"),
            "disconnected": ("#334155", "#cbd5e1"),
        }
        bg, fg = style_map.get(mode, ("#334155", "#cbd5e1"))
        self.dev_badge.configure(text=f"● {text}", bg=bg, fg=fg)

    # --- Task Runner ---

    def _set_busy(self, busy: bool) -> None:
        self._busy = busy
        state = tk.DISABLED if busy else tk.NORMAL
        for btn in self._action_buttons:
            btn.configure(state=state)
        self.cancel_btn.configure(state=tk.NORMAL if busy else tk.DISABLED)
        if busy:
            self._task_started_at = time.monotonic()
            self.timer_var.set("00:00")

    def _run_bg_task(
        self,
        title: str,
        fn: Callable[[], None],
        popup_success: bool = False,
        preflight_mode: Optional[str] = None,
    ) -> None:
        if self._busy:
            messagebox.showwarning("任务进行中", "当前已有任务正在执行，请等待完成或点击中止。")
            return
        self._cancel_event.clear()
        self._set_busy(True)
        self.progress_var.set(0)
        self.progress_text_var.set(f"正在执行：{title}")

        def _worker() -> None:
            try:
                if preflight_mode is not None:
                    items = self.workflows.preflight(
                        preflight_mode, cancel_event=self._cancel_event, progress_cb=self._progress
                    )
                    bad = [i for i in items if i.state == "fail"]
                    if bad:
                        plain = "\n".join(f"· {i.name}：{i.detail}" for i in bad)
                        raise CommandError(
                            "手机还没准备好，先处理下面这几项：\n\n" + plain
                        )
                fn()
                self.logger.record_run(title, "ok")
                self._ui_queue.put(("done", (True, f"{title} 完成")))
                if popup_success:
                    self.root.after(50, lambda: messagebox.showinfo("完成", f"{title} 已成功完成！"))
            except FlashCancelled:
                self.logger.record_run(title, "cancelled")
                self._ui_queue.put(("done", (False, "用户已中止")))
            except Exception as exc:
                self.logger.log("ERR", f"{title} 异常：{exc}")
                self.logger.record_run(title, "failed", str(exc))
                self._ui_queue.put(("done", (False, str(exc))))
                package = self._auto_diagnostic()
                self.root.after(50, lambda e=str(exc), p=package: self._show_failure(title, e, p))

        threading.Thread(target=_worker, name=f"worker-{title}", daemon=True).start()

    def _auto_diagnostic(self) -> Optional[Path]:
        """Build a diagnostic package on failure without asking; silence its own errors."""
        try:
            self.progress_text_var.set("失败，正在自动收集诊断包...")
            return self.workflows.build_diagnostic_package(self._cancel_event, self._progress)
        except Exception:
            return None

    def _show_failure(self, title: str, message: str, package: Optional[Path]) -> None:
        body = message
        if package is not None:
            body += f"\n\n已自动生成诊断包：\n{package}\n把这个文件发给帮你刷机的人即可。"
        messagebox.showerror(f"{title} 失败", body)

    def _on_cancel_task(self) -> None:
        if self._busy:
            self._cancel_event.set()
            self.logger.log("WARN", "已请求中止当前任务，正在安全结束进程...")

    # --- Flashing Actions ---

    def _progress(self, pct: int, txt: str) -> None:
        self._ui_queue.put(("progress", (pct, txt)))

    def _confirm_critical(
        self,
        title: str,
        body: str,
        final_question: str,
        typed_word: Optional[str] = None,
    ) -> bool:
        """Two-step confirmation for anything that writes flash.

        Step 1 spells out the consequence and refuses to continue until the operator ticks
        the box (and, for the irreversible ones, types the confirmation word). Step 2 is a
        last yes/no. A single "确定" is too easy to hit by reflex for operations that cannot
        be undone.
        """
        dlg = tk.Toplevel(self.root)
        dlg.title(title)
        dlg.configure(bg=COLORS["card"])
        dlg.transient(self.root)
        dlg.grab_set()
        dlg.resizable(False, False)

        tk.Label(dlg, text=title, bg=COLORS["card"], fg="#fbbf24",
                 font=("Microsoft YaHei UI", 11, "bold")).pack(anchor="w", padx=16, pady=(14, 6))
        tk.Label(dlg, text=body, bg=COLORS["card"], fg=COLORS["fg"], justify=tk.LEFT,
                 wraplength=470, font=("Microsoft YaHei UI", 9)).pack(anchor="w", padx=16, pady=(0, 10))

        agreed = tk.BooleanVar(value=False)
        tk.Checkbutton(
            dlg, text="我已了解上面的后果，愿意继续", variable=agreed,
            bg=COLORS["card"], fg=COLORS["fg"], selectcolor=COLORS["well"],
            activebackground=COLORS["card"], font=("Microsoft YaHei UI", 9),
        ).pack(anchor="w", padx=16)

        typed = tk.StringVar(value="")
        if typed_word:
            tk.Label(dlg, text=f"请手动输入「{typed_word}」以确认（不能复制粘贴）：",
                     bg=COLORS["card"], fg=COLORS["muted"],
                     font=("Microsoft YaHei UI", 9)).pack(anchor="w", padx=16, pady=(8, 2))
            tk.Entry(dlg, textvariable=typed, width=24).pack(anchor="w", padx=16)

        result = {"ok": False}

        def _refresh(*_: object) -> None:
            ok = agreed.get() and (typed_word is None or typed.get().strip() == typed_word)
            ok_btn.configure(state=tk.NORMAL if ok else tk.DISABLED)

        agreed.trace_add("write", _refresh)
        typed.trace_add("write", _refresh)

        row = tk.Frame(dlg, bg=COLORS["card"])
        row.pack(fill=tk.X, padx=16, pady=(12, 14))

        def _cancel() -> None:
            result["ok"] = False
            dlg.destroy()

        def _accept() -> None:
            result["ok"] = True
            dlg.destroy()

        tk.Button(row, text="取消", command=_cancel, bg=COLORS["slate_btn"], fg=COLORS["fg"],
                  relief=tk.FLAT, font=("Microsoft YaHei UI", 10), width=10).pack(side=tk.RIGHT, padx=(8, 0))
        ok_btn = tk.Button(row, text="继续", command=_accept, bg=COLORS["red"], fg="white",
                           relief=tk.FLAT, font=("Microsoft YaHei UI", 10, "bold"), width=12,
                           state=tk.DISABLED, disabledforeground="#94a3b8")
        ok_btn.pack(side=tk.RIGHT)

        dlg.update_idletasks()
        x = self.root.winfo_rootx() + max(0, (self.root.winfo_width() - dlg.winfo_width()) // 2)
        y = self.root.winfo_rooty() + max(0, (self.root.winfo_height() - dlg.winfo_height()) // 3)
        dlg.geometry(f"+{x}+{y}")
        dlg.wait_window()

        if not result["ok"]:
            return False
        return messagebox.askyesno(title + " · 最后确认", final_question + "\n\n这是最后一次确认。")

    def _grow_data_note(self) -> str:
        """Whether /data can be grown back after the table is restored."""
        try:
            ok, why = self.workflows.check_grow_data()
        except Exception as exc:                      # never block the dialog
            return f"\n扩容检查失败：{exc}\n"
        if ok:
            return "\n还原后会临时启动第三方 recovery，把 /data 扩容回原大小。\n"
        return "\n注意：分区表会还原，但 /data 文件系统无法自动扩容。\n" + why + "\n"

    def _on_restore_factory(self) -> None:
        if not self._confirm_critical(
            "一键还原 · 会删除 iOS 全部分区与资料",
            "这一步会：\n"
            "① 卸载安卓里的双系统切换模块\n"
            "② 删除 iOS 分区，把空间还给安卓（需要划分前留下的分区表快照）\n"
            "③ 把 recovery 还原成原厂\n"
            "④ 清除启动标志，重启不再被带回 iOS\n\n"
            + self._grow_data_note()
            + "\niOS 里的所有资料（App、照片、下载的文件）都会丢失，无法找回。",
            "现在开始还原吗？",
            typed_word="还原",
        ):
            return
        self._run_bg_task(
            "一键还原",
            lambda: self.workflows.restore_factory(
                "RESTORE", cancel_event=self._cancel_event, progress_cb=self._progress
            ),
            popup_success=True,
        )

    def _on_inspect_device(self) -> None:
        self._run_bg_task("检测设备详情", lambda: self.workflows.inspect_device())

    def _on_ram_pure(self) -> None:
        ok, errs, _ = self.paths.validate_mode("ram_pure")
        if not ok:
            messagebox.showerror("缺少刷机文件", "\n".join(errs))
            return
        self._run_bg_task(
            "临时试用 (oem run 61)",
            lambda: self.workflows.run_ram_pure(cancel_event=self._cancel_event, progress_cb=self._progress),
            popup_success=True,
            preflight_mode="ram_pure",
        )

    def _on_ram_fast(self) -> None:
        ok, errs, _ = self.paths.validate_mode("ram_fast")
        if not ok:
            messagebox.showerror("缺少刷机文件", "\n".join(errs))
            return
        self._run_bg_task(
            "快速调试临时引导 (oem run 64)",
            lambda: self.workflows.run_ram_fast(cancel_event=self._cancel_event, progress_cb=self._progress),
        )

    def _on_persist_full(self) -> None:
        ok, errs, _ = self.paths.validate_mode("persist_full")
        if not ok:
            messagebox.showerror("缺少刷机文件", "\n".join(errs))
            return
        confirmed = self._confirm_critical(
            "一键刷机 · 会写入手机闪存",
            "接下来会自动完成：\n"
            "① 检查手机状态（电量、解锁、root、镜像完整性）\n"
            "② 备份原厂分区\n"
            "③ 记录分区表快照\n"
            "④ 把 iOS 写入手机独立分区，并把离线启动装进 recovery\n"
            "⑤ 安装双系统切换模块\n\n"
            "会写入 recovery 分区和 iOS 专用分区；安卓的 boot / dtbo 与用户数据不会被改动。\n"
            "过程中请不要拔线、不要断电。",
            "现在开始刷机吗？",
        )
        if not confirmed:
            return
        self.paths.auto_backup = bool(self.var_auto_backup.get())
        self.paths.save()
        carve_gib = int(self.var_carve_size.get())
        self._run_bg_task(
            "一键刷机",
            lambda: self._persist_with_carve(carve_gib),
            popup_success=True,
            preflight_mode="persist_full",
        )

    def _persist_with_carve(self, carve_gib: int) -> None:
        """Carve the port's partition first when the phone has none, then install.

        The phone may be in fastboot when the button is pressed. Probing there
        says "not android", the carve is skipped, and the install then reboots to
        Android on its own and fails at write-darwin because no darwin exists.
        So bring it to Android first -- the same way the install does -- and only
        then decide whether a carve is needed.
        """
        from core.device_ops import probe_devices

        adb = self.paths.resolve("adb").path
        fb = self.paths.resolve("fastboot").path
        if adb is None or fb is None:
            raise RuntimeError("缺少 adb.exe 或 fastboot.exe")
        self.workflows._ensure_android(adb, fb, self._cancel_event, self._progress)

        snap = probe_devices(self.paths, deep_android=True)
        if snap.mode == "android" and not snap.has_darwin:
            carve_gib = self._fit_carve_size(carve_gib)
            self.logger.log("INFO", f"手机还没有 iOS 独立空间，先划出 {carve_gib} GB ...")
            self.workflows.carve_darwin(
                carve_gib, cancel_event=self._cancel_event, progress_cb=self._progress
            )
        self.workflows.run_persist_install(
            do_backup=self.var_auto_backup.get(),
            install_ksu=self.var_install_ksu.get(),
            flash_recovery=self.var_flash_recovery.get(),
            auto_boot_ios=self.var_boot_ios_after.get(),
            cancel_event=self._cancel_event,
            progress_cb=self._progress,
        )

    def _fit_carve_size(self, wanted: int) -> int:
        """Shrink the requested size when the phone cannot spare it.

        The offered sizes are CARVE_SIZES_GIB (24..256 GiB). A phone's /data may
        be too full for the chosen size (f2fs online shrink can only go as low as
        the data already stored, plus about 2 GiB of headroom). Rather than fail
        on the device with a partition-table error, look at how much room there
        really is and step down to the largest offered size that fits.
        """
        from core import carve as carve_mod

        adb = self.paths.resolve("adb").path
        try:
            snap = __import__("core.device_ops", fromlist=["probe_devices"]).probe_devices(
                self.paths, deep_android=True
            )
            if snap.mode != "android":
                return wanted
            rc, out = carve_mod._run(str(adb), snap.serial, "df -k /data 2>/dev/null | tail -1")
            parts = (out or "").split()
            free_kb = int(parts[3]) if len(parts) > 3 and parts[3].isdigit() else 0
            total_kb = int(parts[1]) if len(parts) > 1 and parts[1].isdigit() else 0
        except Exception:
            return wanted
        if total_kb <= 0:
            return wanted

        total_gib = total_kb / 1024 ** 2
        free_gib = free_kb / 1024 ** 2
        used_gib = max(0.0, total_gib - free_gib)

        # A shrink can only go as low as what is already stored: f2fs relocates
        # the tail, but it cannot make 100 GiB of files fit in 46 GiB. The test
        # is against the used size, not the free one -- comparing with free is
        # backwards and would downgrade a phone that has plenty of room.
        def fits(gib: int) -> bool:
            return (total_gib - gib) >= used_gib + 2

        if fits(wanted):
            left = total_gib - wanted - used_gib
            if left < 8:
                smaller = [g for g in CARVE_SIZES_GIB if g < wanted]
                hint = f"（如 {smaller[-1]} GB）" if smaller else ""
                self.logger.log(
                    "WARN",
                    f"划 {wanted} GB 后安卓只剩 {left:.0f} GiB 余量，偏紧张；"
                    f"想稳妥请在界面上改选更小的容量{hint}。",
                )
            return wanted

        # Step down to the largest offered size that still fits.
        options = [g for g in CARVE_SIZES_GIB if g < wanted and fits(g)]
        if options:
            fallback = max(options)
            self.logger.log(
                "WARN",
                f"这台手机 /data 有 {total_gib:.0f} GiB、已用 {used_gib:.0f} GiB，"
                f"划 {wanted} GB 后放不下现有数据；改为划 {fallback} GB。",
            )
            return fallback

        smallest = min(CARVE_SIZES_GIB)
        raise RuntimeError(
            f"空间不够：/data 共 {total_gib:.0f} GiB，已用 {used_gib:.0f} GiB。\n"
            f"即使只划 {smallest} GB，剩下的 {total_gib - smallest:.0f} GiB 也装不下现有数据。\n"
            "请先清理手机存储（删掉不用的照片/视频/应用）再试。"
        )

    def _on_persist_boot_only(self) -> None:
        ok, errs, _ = self.paths.validate_mode("persist_boot_only")
        if not ok:
            messagebox.showerror("缺少刷机文件", "\n".join(errs))
            return
        if not self._confirm_critical(
            "更新系统文件 · 会改写 iOS 启动槽",
            "只重写 iOS 的启动槽（内核 + 引导卷），不会碰安卓，也不会清空 iOS 里的资料。\n"
            "改完内核或补丁后用这个，更新完成后会自动进入 iOS。",
            "现在更新吗？",
        ):
            return
        self._run_bg_task(
            "只更新系统文件 (oem write-boot)",
            lambda: self.workflows.run_persist_update_boot_only(
                cancel_event=self._cancel_event,
                progress_cb=self._progress,
            ),
            popup_success=True,
            preflight_mode="persist_boot_only",
        )

    def _on_backup_only(self) -> None:
        self._run_bg_task(
            "备份原厂关键分区",
            lambda: self.workflows.backup_stock_partitions(
                cancel_event=self._cancel_event,
                progress_cb=self._progress,
            ),
            popup_success=True,
        )

    def _on_install_ksu(self) -> None:
        ok, errs, _ = self.paths.validate_mode("install_ksu")
        if not ok:
            messagebox.showerror("缺少文件", "\n".join(errs))
            return
        self._run_bg_task(
            "安装 KernelSU 切换模块",
            lambda: self.workflows.install_ksu_module(cancel_event=self._cancel_event),
            popup_success=True,
        )

    def _on_restore_stock(self) -> None:
        ok, errs, _ = self.paths.validate_mode("restore_stock")
        if not ok:
            messagebox.showerror("缺少原厂 Recovery 备份", "\n".join(errs))
            return
        if not self._confirm_critical(
            "还原原厂 Recovery",
            "会把原厂 recovery.img 刷回 recovery 分区，并清除启动标志。\n"
            "这样开机按住音量上不会再进 iOS，改为进原厂 Recovery。\niOS 分区与资料不会被删除。",
            "现在还原 Recovery 吗？",
        ):
            return
        self._run_bg_task(
            "还原原厂 Recovery",
            lambda: self.workflows.run_restore_stock_recovery(
                cancel_event=self._cancel_event,
                progress_cb=self._progress,
            ),
            popup_success=True,
        )

    # --- 自检 / 指纹 / 诊断 / 分区表 -----------------------------------------

    def _show_checks(self, title: str, items: list) -> None:
        icon = {"ok": "✓", "warn": "!", "fail": "✗", "skip": "-"}
        body = "\n".join(f"{icon.get(i.state, '?')} {i.name}：{i.detail}" for i in items)
        bad = [i for i in items if i.state == "fail"]
        for i in items:
            self.logger.log("OK" if i.state == "ok" else "WARN" if i.state == "warn" else "ERR"
                            if i.state == "fail" else "INFO", f"自检 {i.name}：{i.detail}")
        if bad:
            messagebox.showerror(title, "以下项目未通过，请先处理：\n\n" + body)
        else:
            messagebox.showinfo(title, body)

    def _on_preflight(self) -> None:
        mode = "persist_full"
        items = self.workflows.preflight(mode, cancel_event=self._cancel_event, progress_cb=self._progress)
        self._show_checks("开始前自检", items)

    def _on_build_manifest(self) -> None:
        from core.image_manifest import MANIFEST_PATH, build_manifest

        path = build_manifest(self.paths)
        self.logger.log("OK", f"镜像清单已写入 {path}（{MANIFEST_PATH.name}）")
        messagebox.showinfo("镜像清单", f"已记录到：\n{path}")
        self.refresh_assets_ui()

    def _on_verify_images(self) -> None:
        from core.image_manifest import failures, verify_images

        results = verify_images(self.paths)
        for r in results:
            level = {"ok": "OK", "mismatch": "ERR", "missing": "ERR", "untracked": "WARN"}[r.state]
            self.logger.log(level, f"指纹 {r.label}：{r.detail}")
        bad = failures(results)
        if bad:
            messagebox.showerror("镜像指纹", f"{len(bad)} 个镜像与清单不符：\n\n"
                                 + "\n".join(f"· {r.label}" for r in bad))
        else:
            messagebox.showinfo("镜像指纹", f"{len(results)} 个镜像全部与清单一致。")

    def _on_diagnostic(self) -> None:
        def run() -> None:
            path = self.workflows.build_diagnostic_package(self._cancel_event, self._progress)
            self.root.after(0, lambda p=path: messagebox.showinfo("诊断包", f"已生成：\n{p}"))

        self._run_bg_task("打包诊断包", run)

    def _on_gpt_snapshot(self) -> None:
        label = simpledialog.askstring(
            "GPT 快照", "给这份快照起个名字（建议 pre = 划分前，post = 划分后，rollback = 回滚点）：",
            initialvalue="post", parent=self.root,
        )
        if not label:
            return
        self._run_bg_task(
            f"GPT 快照 {label}",
            lambda: self.workflows.gpt_snapshot(label, self._cancel_event, self._progress),
            popup_success=True,
        )

    def _on_gpt_verify(self) -> None:
        label = simpledialog.askstring(
            "校验分区表", "与哪份快照比对？", initialvalue="post", parent=self.root
        )
        if not label:
            return

        def run() -> None:
            changes = self.workflows.gpt_verify(label, self._cancel_event, self._progress)
            text = "没有差异。" if not changes else "\n".join(changes)
            self.root.after(0, lambda t=text: messagebox.showinfo("分区表比对", t))

        self._run_bg_task(f"校验分区表 {label}", run)

    def _on_erase_misc(self) -> None:
        if not self._confirm_critical(
            "清除 misc 启动标志",
            "会擦除 misc 分区的启动控制块。它只记录下一次启动进哪个分区，不含任何用户数据。\n\n"
            "用途：安卓里执行过 reboot recovery 后，标志会留在 misc，导致每次重启都被送进 "
            "recovery / 离线 iOS。",
            "现在清除吗？",
        ):
            return
        self._run_bg_task(
            "清除 misc 启动标志",
            lambda: self.workflows.erase_misc_flag(
                cancel_event=self._cancel_event,
                progress_cb=self._progress,
            ),
            popup_success=True,
        )

    def _on_reboot_bootloader(self) -> None:
        adb = self.paths.resolve("adb")
        if not adb.exists or not adb.path:
            messagebox.showerror("缺少工具", "未找到 adb.exe")
            return
        self._run_bg_task(
            "重启手机到 Fastboot",
            lambda: subprocess.run(
                [str(adb.path), "reboot", "bootloader"],
                check=False,
                creationflags=CREATE_NO_WINDOW,
            ),
        )

    # --- Assets Panel ---

    def refresh_assets_ui(self) -> None:
        resolved = self.paths.resolve_all()
        for key, item in resolved.items():
            status_lbl, path_lbl = self._asset_labels[key]
            if item.exists and item.valid:
                src_note = "手动指定" if item.source == "override" else "自动就绪"
                status_lbl.configure(text=f"✓ {src_note} · {format_size(item.size_bytes)}", fg="#34d399")
            elif item.exists:
                status_lbl.configure(text=f"! 文件过小 · {format_size(item.size_bytes)}", fg="#fbbf24")
            else:
                status_lbl.configure(text="✗ 未找到（不影响无需该文件的模式）", fg="#f87171")
            path_lbl.configure(text=str(item.path) if item.path else "未配置")

    def _pick_asset_override(self, key: str) -> None:
        chosen = filedialog.askopenfilename(title=f"选择 {key} 文件")
        if chosen:
            self.paths.set_override(key, chosen)
            self.refresh_assets_ui()
            self.logger.log("INFO", f"已更新路径配置 {key} -> {chosen}")

    def _clear_asset_override(self, key: str) -> None:
        self.paths.set_override(key, None)
        self.refresh_assets_ui()
        self.logger.log("INFO", f"已恢复 {key} 默认搜索路径")

    # --- LAN File Server Controls ---

    def refresh_network_interfaces(self) -> None:
        ips = get_local_ipv4_addresses()
        choices = [f"{ip} ({label})" for ip, label in ips] or ["127.0.0.1 (仅本机)"]
        self.lan_ip_combo["values"] = choices
        self.lan_ip_combo.current(0)
        self._update_lan_url_display()

    def _selected_lan_ip(self) -> str:
        val = self.lan_ip_var.get().strip()
        return val.split(" ", 1)[0] if val else "127.0.0.1"

    def _current_lan_url(self) -> str:
        ip = self._selected_lan_ip()
        port = self.lan_server.bound_port if self.lan_server.is_running else self.lan_port_var.get().strip() or "8899"
        return f"http://{ip}:{port}/"

    def _update_lan_url_display(self) -> None:
        if self.lan_server.is_running:
            self.lan_url_var.set(self._current_lan_url())
        else:
            self.lan_url_var.set(f"未启动（启动后访问 {self._current_lan_url()}）")

    def _on_choose_lan_dir(self) -> None:
        chosen = filedialog.askdirectory(title="选择局域网共享目录", initialdir=self.lan_dir_var.get())
        if chosen:
            self.lan_dir_var.set(chosen)
            self.paths.lan_dir = chosen
            self.paths.save()
            if self.lan_server.is_running:
                self.lan_server.root_dir = Path(chosen)
                self.logger.log("INFO", f"已热切换共享目录：{chosen}")
            self.refresh_lan_file_list()

    def _on_add_files_to_lan(self) -> None:
        files = filedialog.askopenfilenames(
            title="添加 .ipa / .deb / .zip 到局域网共享目录",
            filetypes=[("iOS 安装包与固件", "*.ipa *.deb *.tipa *.zip *.apfs *.img"), ("所有文件", "*.*")],
        )
        if not files:
            return
        dest_dir = Path(self.lan_dir_var.get())
        dest_dir.mkdir(parents=True, exist_ok=True)
        for src in files:
            src_path = Path(src)
            shutil.copy2(src_path, dest_dir / src_path.name)
            self.logger.log("OK", f"已添加到共享目录：{src_path.name}")
        self.refresh_lan_file_list()

    def _on_toggle_lan_server(self) -> None:
        if self.lan_server.is_running:
            self.lan_toggle_btn.configure(text="正在停止...", state=tk.DISABLED)

            def _stop_async() -> None:
                self.lan_server.stop()
                self._ui_queue.put(("lan_stopped", None))

            threading.Thread(target=_stop_async, daemon=True).start()
            return

        try:
            port = int(self.lan_port_var.get().strip())
            if not (1 <= port <= 65535):
                raise ValueError
        except ValueError:
            messagebox.showerror("端口无效", "请输入 1 到 65535 之间的有效端口号。")
            return

        root_dir = Path(self.lan_dir_var.get().strip() or str(self.paths.lan_dir))
        allow_up = bool(self.lan_upload_var.get())
        try:
            bound = self.lan_server.start(root_dir=root_dir, port=port, allow_upload=allow_up)
        except OSError as exc:
            messagebox.showerror("启动失败", f"无法监听端口 {port}：{exc}")
            return

        self.paths.lan_dir = str(root_dir)
        self.paths.lan_port = bound
        self.paths.lan_allow_upload = allow_up
        self.paths.save()

        self.lan_port_var.set(str(bound))
        self.lan_toggle_btn.configure(text="停止局域网服务", bg=COLORS["red"], state=tk.NORMAL)
        self._update_lan_url_display()
        self.refresh_lan_file_list()
        self.logger.log("INFO", f"本机浏览：http://127.0.0.1:{bound}/ | 手机同 Wi-Fi 访问：{self._current_lan_url()}")

    def _on_copy_lan_url(self) -> None:
        url = self._current_lan_url()
        self.root.clipboard_clear()
        self.root.clipboard_append(url)
        self.logger.log("INFO", f"已复制网址到剪贴板：{url}")

    def _on_open_lan_browser(self) -> None:
        if not self.lan_server.is_running:
            self._on_toggle_lan_server()
        if self.lan_server.is_running:
            url = f"http://127.0.0.1:{self.lan_server.bound_port}/"
            self.logger.log("INFO", f"正在浏览器打开：{url}")
            threading.Thread(target=webbrowser.open, args=(url,), daemon=True).start()

    def refresh_lan_file_list(self) -> None:
        for row_id in self.lan_tree.get_children():
            self.lan_tree.delete(row_id)
        root_dir = Path(self.lan_dir_var.get())
        if not root_dir.is_dir():
            return
        try:
            items = sorted(root_dir.iterdir(), key=lambda p: (not p.is_dir(), p.name.lower()))[:500]
        except OSError:
            return
        for entry in items:
            if entry.name.startswith("."):
                continue
            try:
                st = entry.stat()
                mtime = time.strftime("%Y-%m-%d %H:%M", time.localtime(st.st_mtime))
                if entry.is_dir():
                    kind, size_str = "文件夹", "--"
                else:
                    kind = entry.suffix.lstrip(".").upper() or "FILE"
                    size_str = format_size(st.st_size)
                self.lan_tree.insert("", tk.END, text=entry.name, values=(kind, size_str, mtime))
            except OSError:
                continue

    # --- XNU Live Debug Actions ---

    def _on_xnu_log(self) -> None:
        self._run_bg_task("抓取 iOS 日志（自动）", lambda: self.workflows.ios_fetch_log(self._cancel_event))

    def _on_xnu_screenshot(self) -> None:
        def _do() -> None:
            out = self.workflows.ios_capture_screenshot(self._cancel_event)
            self._ui_queue.put(("shot", str(out)))

        self._run_bg_task("截取 iOS 屏幕（自动）", _do)

    def _display_screenshot(self, png_path: Path) -> None:
        self._last_shot_path = png_path
        if Image is None or ImageTk is None:
            self.shot_info_var.set(f"截图已保存（未安装 Pillow 无法内嵌预览）：{png_path}")
            return
        img = Image.open(png_path)
        w, h = img.size
        max_w = max(320, self.shot_label.winfo_width() - 20)
        max_h = max(240, self.shot_label.winfo_height() - 20)
        scale = min(max_w / w, max_h / h, 1.0)
        resized = img.resize((max(1, int(w * scale)), max(1, int(h * scale))), Image.Resampling.LANCZOS)
        photo = ImageTk.PhotoImage(resized)
        self._shot_photo = photo
        self.shot_label.configure(image=photo, text="")
        self.shot_info_var.set(f"最新截图 ({w}x{h}) · {png_path}")

    def _on_xnu_stop(self) -> None:
        self._run_bg_task("安全停止并保存（自动）", lambda: self.workflows.ios_stop_or_reboot(False, self._cancel_event))

    def _on_xnu_stop_reboot(self) -> None:
        self._run_bg_task("停止并重启回 Android（自动）", lambda: self.workflows.ios_stop_or_reboot(True, self._cancel_event))

    # --- Helpers ---

    def _on_apple_id_login(self) -> None:
        exe = resolve_apple_auth_store_exe()
        if exe is None:
            messagebox.showerror(
                "缺少 apple-auth-store.exe",
                "未找到内置的 apple-auth-store.exe。\n"
                "请确认完整安装包内包含 bin\\apple-auth-store.exe，或先通过「导入 ctx.json」生成凭证。",
            )
            return

        dlg = tk.Toplevel(self.root)
        dlg.title("登录 Apple ID 生成 App Store 凭证")
        dlg.configure(bg=COLORS["bg"])
        dlg.resizable(False, False)
        dlg.transient(self.root)
        dlg.grab_set()

        frame = tk.Frame(dlg, bg=COLORS["card"], padx=18, pady=14, highlightthickness=1, highlightbackground=COLORS["border"])
        frame.pack(fill=tk.BOTH, expand=True, padx=12, pady=12)

        tk.Label(
            frame,
            text="直连 Apple 服务器生成 cfg_store_ctx.plist",
            bg=COLORS["card"],
            fg="#38bdf8",
            font=("Microsoft YaHei UI", 11, "bold"),
        ).grid(row=0, column=0, columnspan=2, sticky="w", pady=(0, 6))

        tk.Label(
            frame,
            text="• 凭据仅在内存与短时临时目录中使用，完成后立即覆写清理，不会写入刷机镜像。\n"
                 "• 生成后将直接放进「局域网传文件」目录，供手机 Safari 一键下载保存。",
            bg=COLORS["card"],
            fg=COLORS["muted"],
            justify=tk.LEFT,
            font=("Microsoft YaHei UI", 8),
        ).grid(row=1, column=0, columnspan=2, sticky="w", pady=(0, 10))

        v_email = tk.StringVar()
        v_pass = tk.StringVar()
        v_country = tk.StringVar(value="cn")
        v_proxy = tk.StringVar(value=os.environ.get("HTTPS_PROXY") or os.environ.get("HTTP_PROXY") or "")
        v_save_creds = tk.BooleanVar(value=False)

        def add_row(r: int, label: str, var: tk.StringVar, show: str = "") -> tk.Entry:
            tk.Label(frame, text=label, bg=COLORS["card"], fg=COLORS["fg"], font=("Microsoft YaHei UI", 9)).grid(
                row=r, column=0, sticky="w", pady=4, padx=(0, 10)
            )
            ent = tk.Entry(
                frame,
                textvariable=var,
                show=show,
                width=36,
                bg=COLORS["well"],
                fg=COLORS["fg"],
                insertbackground="#fff",
                relief=tk.FLAT,
                font=("Consolas", 10),
            )
            ent.grid(row=r, column=1, sticky="ew", pady=4, ipady=4)
            return ent

        email_ent = add_row(2, "Apple ID 邮箱：", v_email)
        add_row(3, "Apple ID 密码：", v_pass, show="*")

        tk.Label(frame, text="Store 地区：", bg=COLORS["card"], fg=COLORS["fg"], font=("Microsoft YaHei UI", 9)).grid(
            row=4, column=0, sticky="w", pady=4, padx=(0, 10)
        )
        country_cb = ttk.Combobox(frame, textvariable=v_country, values=("cn", "us", "hk", "tw", "jp", "sg"), width=33)
        country_cb.grid(row=4, column=1, sticky="ew", pady=4)

        add_row(5, "HTTP 代理 (可选)：", v_proxy)
        tk.Label(
            frame,
            text="代理留空则直连；如网络不通可填 http://127.0.0.1:7890",
            bg=COLORS["card"],
            fg=COLORS["muted"],
            font=("Microsoft YaHei UI", 8),
        ).grid(row=6, column=1, sticky="w", pady=(0, 4))

        tk.Checkbutton(
            frame,
            text="同时导出 store_creds.plist 到共享目录（手机端过期自动续期用，含明文密码请妥善保管）",
            variable=v_save_creds,
            bg=COLORS["card"],
            fg=COLORS["fg"],
            selectcolor=COLORS["well"],
            activebackground=COLORS["card"],
            activeforeground=COLORS["fg"],
            font=("Microsoft YaHei UI", 8),
            wraplength=330,
            justify=tk.LEFT,
        ).grid(row=7, column=0, columnspan=2, sticky="w", pady=(2, 6))

        btn_row = tk.Frame(frame, bg=COLORS["card"])
        btn_row.grid(row=8, column=0, columnspan=2, sticky="e", pady=(6, 0))

        def start_login() -> None:
            email = v_email.get().strip()
            password = v_pass.get()
            country = v_country.get().strip() or "cn"
            proxy = v_proxy.get().strip()
            save_creds = v_save_creds.get()
            if not email or "@" not in email:
                messagebox.showwarning("提示", "请输入正确的 Apple ID 邮箱。", parent=dlg)
                return
            if not password:
                messagebox.showwarning("提示", "请输入 Apple ID 密码。", parent=dlg)
                return
            dlg.destroy()

            lan_dir = Path(self.lan_dir_var.get().strip() or str(self.paths.lan_dir))
            dst = lan_dir / "cfg_store_ctx.plist"
            creds_dst = lan_dir / "store_creds.plist"
            state_root = BACKUPS_DIR / "apple_auth_state"

            self.logger.log("INFO", f"开始生成 {country.upper()} 区 Store 凭证 (输出：{dst})")
            self.progress_var.set(20)
            self.progress_text_var.set("正在连接 Apple 服务器登录（若触发双重认证将弹窗提示）…")

            def code_provider(prompt_text: str) -> Optional[str]:
                box: Dict[str, Optional[str]] = {"code": None}
                evt = threading.Event()
                self._ui_queue.put(("ask_2fa", (prompt_text, box, evt)))
                evt.wait()
                return box.get("code")

            def worker() -> None:
                try:
                    summary = login_and_generate_store_ctx(
                        exe_path=exe,
                        email=email,
                        password=password,
                        country=country,
                        dst_plist=dst,
                        code_provider=code_provider,
                        state_root=state_root,
                        proxy=proxy,
                        log_cb=lambda msg: self.logger.log("INFO", msg),
                    )
                    if save_creds:
                        cinfo = write_store_creds_plist(email, password, country, creds_dst)
                        summary["creds_output"] = cinfo["output"]
                    self._ui_queue.put(("apple_login_done", (True, summary)))
                except Exception as exc:
                    self._ui_queue.put(("apple_login_done", (False, str(exc))))

            threading.Thread(target=worker, daemon=True).start()

        self._make_btn(btn_row, "取消", dlg.destroy, bg=COLORS["slate_btn"], font_size=9).pack(side=tk.LEFT, padx=(0, 8))
        self._make_btn(btn_row, "登录并生成凭证", start_login, bg=COLORS["emerald"], font_size=9).pack(side=tk.LEFT)
        dlg.bind("<Return>", lambda _e: start_login())
        email_ent.focus_set()

    def _on_apple_id_login_finished(self, ok: bool, payload: object) -> None:
        if not ok:
            self.progress_var.set(0)
            self.progress_text_var.set("Apple ID 登录失败")
            self.logger.log("ERR", f"Apple ID 生成凭证失败：{payload}")
            messagebox.showerror("生成 Store 凭证失败", str(payload))
            return

        summary = payload  # type: ignore[assignment]
        self.progress_var.set(100)
        self.progress_text_var.set("已生成 cfg_store_ctx.plist")
        self.refresh_lan_file_list()
        self.logger.log(
            "OK",
            f"已生成 cfg_store_ctx.plist (dsid={summary['dsid']}, guid={summary['guid']}, "
            f"cookies={summary['cookie_count']}) -> {summary['output']}",
        )
        if not self.lan_server.is_running:
            if messagebox.askyesno(
                "凭证已生成",
                f"已生成：{summary['output']}\n"
                f"DSID：{summary['dsid']} | 地区：{summary['storefront']}\n\n"
                "是否立即启动「局域网传文件」服务，方便手机 Safari 下载？",
            ):
                self._on_toggle_lan_server()
                return
        messagebox.showinfo(
            "已生成 cfg_store_ctx.plist",
            f"输出文件：{summary['output']}\n"
            f"DSID：{summary['dsid']} | GUID：{summary['guid']} | Cookies：{summary['cookie_count']} 项\n\n"
            "请切到「局域网传文件」页用手机 Safari 下载保存（放到「文件」-> 下载 或 /private/var/mobile/Media/Downloads/cfg_store_ctx.plist），\n"
            "或通过 USB MTP 拖入手机存储即可在 App Store 直接免费获取与下载。",
        )

    def _on_import_store_ctx(self) -> None:
        src = filedialog.askopenfilename(
            title="选择 apple-auth-store ios-context 导出的 ctx.json",
            filetypes=[("Store 上下文 JSON", "*.json"), ("所有文件", "*.*")],
        )
        if not src:
            return
        lan_dir = Path(self.lan_dir_var.get().strip() or str(self.paths.lan_dir))
        dst = lan_dir / "cfg_store_ctx.plist"
        try:
            summary = convert_ctx_json_to_plist(Path(src), dst)
        except ValueError as exc:
            messagebox.showerror("导入失败", str(exc))
            self.logger.log("ERR", f"Store 凭证导入失败：{exc}")
            return

        self.refresh_lan_file_list()
        self.logger.log(
            "OK",
            f"已生成 cfg_store_ctx.plist (dsid={summary['dsid']}, guid={summary['guid']}, "
            f"cookies={summary['cookie_count']}) -> {dst}",
        )
        messagebox.showinfo(
            "已生成 cfg_store_ctx.plist",
            f"输出文件：{dst}\n"
            f"DSID：{summary['dsid']} | GUID：{summary['guid']} | Cookies：{summary['cookie_count']} 项\n\n"
            "使用方法（零泄密，无需重刷镜像）：\n"
            "1. 启动上方「局域网传文件」服务；\n"
            "2. 在手机 iOS 上用 Safari 下载 cfg_store_ctx.plist（会保存到「文件」/ Downloads），\n"
            "   或通过 USB MTP / Filza 放到以下任一位置：\n"
            "   • /private/var/mobile/Media/Downloads/cfg_store_ctx.plist\n"
            "   • /private/var/mobile/Media/cfg_store_ctx.plist\n"
            "   • /private/var/hakios_sapd/cfg_store_ctx.plist\n"
            "3. 之后在 App Store 中即可直接免费获取（STDQ）和重下已购应用（STDRDL）。",
        )

    def _on_clear_log(self) -> None:
        self.log_text.configure(state=tk.NORMAL)
        self.log_text.delete("1.0", tk.END)
        self.log_text.configure(state=tk.DISABLED)

    def _on_export_log(self) -> None:
        dest = filedialog.asksaveasfilename(
            title="导出刷机日志",
            defaultextension=".log",
            filetypes=[("日志文件", "*.log"), ("文本文件", "*.txt")],
            initialdir=str(LOGS_DIR),
        )
        if dest:
            self.logger.export_to(Path(dest))
            messagebox.showinfo("导出成功", f"日志已保存到：\n{dest}")

    def _open_folder(self, folder: Path) -> None:
        folder.mkdir(parents=True, exist_ok=True)
        threading.Thread(target=lambda: os.startfile(str(folder)), daemon=True).start()  # type: ignore[attr-defined]

    def _on_close(self) -> None:
        if self._busy:
            if not messagebox.askyesno("任务运行中", "刷机或写入操作仍在运行，确定强制退出吗？"):
                return
            self._cancel_event.set()
        if self.lan_server.is_running:
            self.lan_server.stop()
        self.root.destroy()
