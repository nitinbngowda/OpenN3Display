"""Native dark desktop GUI for OpenN3Display (zero-jitter Win32 resize)."""

from __future__ import annotations

import ctypes
from datetime import datetime
import queue
import sys
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

from . import __app_name__, __version__
from .config import PRESETS, OmxConfig, StreamConfig, load_settings, save_settings
from .device import DeviceController, DeviceStatus
from .gpu_probe import detect_best_encoder
from .mod_manager import ModManager
from .paths import find_adb, find_ffmpeg
from .streamer import StreamStats, StreamWorker


class OpenN3DisplayApp(tk.Tk):
    def __init__(self) -> None:
        super().__init__()
        self.title(f"{__app_name__} v{__version__} — Low-Latency DJI Goggles N3 Streamer")
        self.geometry("1020x740")
        self.minsize(920, 660)
        self.configure(bg="#12151a")
        self._apply_dark_theme()

        self.cfg = load_settings()
        self._log_queue: queue.Queue[str] = queue.Queue()
        self._stats_queue: queue.Queue[StreamStats] = queue.Queue()
        self._stream_worker: StreamWorker | None = None
        self._stream_thread: threading.Thread | None = None
        self._op_lock = threading.Lock()
        self._streaming = False
        self._started_device = False
        self._closing = False
        self._resizing_until = 0.0
        self._last_win_size = (0, 0)
        self._resize_hidden = False
        self._resize_restore_id: str | None = None
        self._hotkey_registered = False
        self._device_action_buttons: list[tk.Button] = []

        self._build_ui()
        self._apply_cfg_to_ui(self.cfg)
        self._register_global_hotkey()
        self.bind("<Configure>", self._on_root_configure)
        self.protocol("WM_DELETE_WINDOW", self._on_close)
        self.after(100, self._drain_queues)
        self.after(400, self._refresh_status_async)
        self.after(700, self._probe_gpu_async)

    def _apply_dark_theme(self) -> None:
        """Configure dark ttk combobox styling and Windows 10/11 DWM dark titlebar."""
        style = ttk.Style(self)
        try:
            style.theme_use("clam")
        except tk.TclError:
            pass
        style.configure(
            "Dark.TCombobox",
            fieldbackground="#15181e",
            background="#232834",
            foreground="#f0f4f8",
            arrowcolor="#dce4ee",
            bordercolor="#3a4354",
            lightcolor="#232834",
            darkcolor="#15181e",
            padding=(6, 4),
        )
        style.map(
            "Dark.TCombobox",
            fieldbackground=[("readonly", "#15181e")],
            foreground=[("readonly", "#f0f4f8")],
            selectbackground=[("readonly", "#1f6aa5")],
            selectforeground=[("readonly", "#ffffff")],
        )
        self.option_add("*TCombobox*Listbox.background", "#1a1e26")
        self.option_add("*TCombobox*Listbox.foreground", "#f0f4f8")
        self.option_add("*TCombobox*Listbox.selectBackground", "#1f6aa5")
        self.option_add("*TCombobox*Listbox.selectForeground", "#ffffff")

        if sys.platform == "win32":
            try:
                self.update_idletasks()
                hwnd = ctypes.windll.user32.GetParent(self.winfo_id())
                val = ctypes.c_int(1)
                # DWMWA_USE_IMMERSIVE_DARK_MODE (20 on Win11/Win10 2004+, 19 on older Win10)
                for attr in (20, 19):
                    ctypes.windll.dwmapi.DwmSetWindowAttribute(
                        hwnd, attr, ctypes.byref(val), ctypes.sizeof(val)
                    )
            except Exception:
                pass

    def _mk_button(
        self,
        parent: tk.Misc,
        *,
        text: str,
        command,
        bg: str = "#1f6aa5",
        hover: str = "#1a5a8c",
        fg: str = "#ffffff",
        bold: bool = False,
        padx: int = 12,
        pady: int = 6,
        state: str = "normal",
    ) -> tk.Button:
        btn = tk.Button(
            parent,
            text=text,
            command=command,
            bg=bg,
            fg=fg,
            activebackground=hover,
            activeforeground=fg,
            disabledforeground="#7d8590",
            relief="flat",
            bd=0,
            highlightthickness=0,
            cursor="hand2",
            padx=padx,
            pady=pady,
            state=state,
            font=("Segoe UI", 9, "bold" if bold else "normal"),
        )
        btn._normal_bg = bg  # type: ignore[attr-defined]
        btn._hover_bg = hover  # type: ignore[attr-defined]
        btn.bind("<Enter>", lambda _e, b=btn: b.configure(bg=b._hover_bg) if str(b["state"]) == "normal" else None)
        btn.bind("<Leave>", lambda _e, b=btn: b.configure(bg=b._normal_bg))
        return btn

    def _mk_check(self, parent: tk.Misc, *, text: str, variable: tk.BooleanVar, bg: str) -> tk.Checkbutton:
        return tk.Checkbutton(
            parent,
            text=text,
            variable=variable,
            bg=bg,
            fg="#dce4ee",
            activebackground=bg,
            activeforeground="#ffffff",
            selectcolor="#15181e",
            highlightthickness=0,
            bd=0,
            font=("Segoe UI", 9),
        )

    # ------------------------------------------------------------------ UI --

    def _build_ui(self) -> None:
        bg_root = "#12151a"
        bg_header = "#15181e"
        bg_tab = "#1b1f27"

        # Top header bar (native tk.Frame + tk.Label for zero-lag native resize)
        header = tk.Frame(self, bg=bg_header, highlightthickness=0, bd=0)
        header.pack(fill="x", padx=0, pady=0)

        tk.Label(
            header,
            text=f"{__app_name__}",
            bg=bg_header,
            fg="#f0f4f8",
            font=("Segoe UI", 18, "bold"),
        ).pack(side="left", padx=18, pady=12)

        tk.Label(
            header,
            text="Windows Desktop -> DJI Goggles N3 (<30 ms Verified, Ctrl+Alt+S Toggle)",
            bg=bg_header,
            fg="#9aa4b2",
            font=("Segoe UI", 10),
        ).pack(side="left", padx=(0, 12), pady=12)

        self.badge_status = tk.Label(
            header,
            text="IDLE",
            bg="#2a3140",
            fg="#f0f4f8",
            font=("Segoe UI", 10, "bold"),
            padx=12,
            pady=4,
        )
        self.badge_status.pack(side="right", padx=18, pady=12)

        # Native tab bar + page stack
        tab_shell = tk.Frame(self, bg=bg_root, highlightthickness=0, bd=0)
        tab_shell.pack(fill="both", expand=True, padx=14, pady=(10, 14))

        tab_bar = tk.Frame(tab_shell, bg=bg_root, highlightthickness=0, bd=0)
        tab_bar.pack(fill="x", pady=(0, 6))

        self._tab_container = tk.Frame(tab_shell, bg=bg_tab, highlightthickness=1, highlightbackground="#2a303c", bd=0)
        self._tab_container.pack(fill="both", expand=True)

        self._resize_placeholder = tk.Frame(tab_shell, bg=bg_tab, highlightthickness=1, highlightbackground="#2a303c", bd=0)

        self._tab_frames: dict[str, tk.Frame] = {}
        self._tab_buttons: dict[str, tk.Button] = {}
        self._active_tab = ""

        for name in ("Stream Control", "Device & Diagnostics", "Mod Manager (/vendor)", "Live Logs"):
            btn = self._mk_button(
                tab_bar,
                text=name,
                bg="#232834",
                hover="#2f3747",
                padx=14,
                pady=6,
                command=lambda n=name: self._select_tab(n),
            )
            btn.pack(side="left", padx=(0, 6))
            self._tab_buttons[name] = btn
            self._tab_frames[name] = tk.Frame(self._tab_container, bg=bg_tab, highlightthickness=0, bd=0)

        self.tab_stream = self._tab_frames["Stream Control"]
        self.tab_device = self._tab_frames["Device & Diagnostics"]
        self.tab_mod = self._tab_frames["Mod Manager (/vendor)"]
        self.tab_logs = self._tab_frames["Live Logs"]

        self._build_stream_tab()
        self._build_device_tab()
        self._build_mod_tab()
        self._build_logs_tab()
        self._select_tab("Stream Control")

    def _select_tab(self, name: str) -> None:
        if self._active_tab == name:
            return
        for tname, frame in self._tab_frames.items():
            btn = self._tab_buttons[tname]
            if tname == name:
                frame.pack(fill="both", expand=True)
                btn._normal_bg = "#1f6aa5"  # type: ignore[attr-defined]
                btn._hover_bg = "#1a5a8c"  # type: ignore[attr-defined]
                btn.configure(bg="#1f6aa5", activebackground="#1a5a8c")
            else:
                frame.pack_forget()
                btn._normal_bg = "#232834"  # type: ignore[attr-defined]
                btn._hover_bg = "#2f3747"  # type: ignore[attr-defined]
                btn.configure(bg="#232834", activebackground="#2f3747")
        self._active_tab = name

    def _build_stream_tab(self) -> None:
        tab_bg = "#1b1f27"
        panel_bg = "#232833"

        # Telemetry cards row
        cards = tk.Frame(self.tab_stream, bg=tab_bg, highlightthickness=0, bd=0)
        cards.pack(fill="x", padx=8, pady=(8, 10))
        cards.grid_columnconfigure((0, 1, 2, 3), weight=1)

        self.val_fps = self._stat_card(cards, 0, "FPS", "0.0")
        self.val_mbps = self._stat_card(cards, 1, "Bitrate", "0.0 Mbps")
        self.val_send = self._stat_card(cards, 2, "TCP Send", "0.00 ms")
        self.val_frames = self._stat_card(cards, 3, "Frames / IDRs", "0 / 0")

        # Action bar
        actions = tk.Frame(self.tab_stream, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        actions.pack(fill="x", padx=8, pady=(0, 10))

        tk.Label(
            actions, text="Preset:", bg=panel_bg, fg="#e6edf5", font=("Segoe UI", 10, "bold")
        ).pack(side="left", padx=(12, 6), pady=10)
        self.cmb_preset = ttk.Combobox(
            actions,
            values=list(PRESETS.keys()),
            width=42,
            state="readonly",
            style="Dark.TCombobox",
            font=("Segoe UI", 9),
        )
        self.cmb_preset.set(list(PRESETS.keys())[0])
        self.cmb_preset.bind("<<ComboboxSelected>>", lambda _e: self._on_preset_selected(self.cmb_preset.get()))
        self.cmb_preset.pack(side="left", padx=4, pady=10)

        self.btn_stop = self._mk_button(
            actions,
            text="Stop & Restore UI",
            bg="#b33939",
            hover="#8f2929",
            padx=16,
            pady=7,
            state="disabled",
            command=self._on_stop_stream,
        )
        self.btn_stop.pack(side="right", padx=(6, 12), pady=8)

        self.btn_start = self._mk_button(
            actions,
            text="Start Streaming",
            bg="#1f7a4c",
            hover="#17613b",
            bold=True,
            padx=18,
            pady=7,
            command=self._on_start_stream,
        )
        self.btn_start.pack(side="right", padx=6, pady=8)

        # Two-column settings
        body = tk.Frame(self.tab_stream, bg=tab_bg, highlightthickness=0, bd=0)
        body.pack(fill="both", expand=True, padx=8, pady=(0, 8))
        body.grid_columnconfigure((0, 1), weight=1)
        body.grid_rowconfigure(0, weight=1)

        left = tk.Frame(body, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, 6), pady=4)
        right = tk.Frame(body, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        right.grid(row=0, column=1, sticky="nsew", padx=(6, 0), pady=4)

        tk.Label(
            left, text="Host Capture & Encoder", bg=panel_bg, fg="#f0f4f8", font=("Segoe UI", 11, "bold")
        ).grid(row=0, column=0, columnspan=2, sticky="w", padx=14, pady=(12, 8))
        left.grid_columnconfigure(1, weight=1)

        self.var_transport = tk.StringVar()
        self.var_host = tk.StringVar()
        self.var_port = tk.StringVar()
        self.var_mode = tk.StringVar()
        self.var_output_idx = tk.StringVar()
        self.var_fps = tk.StringVar()
        self.var_bitrate = tk.StringVar()
        self.var_bufsize = tk.StringVar()
        self.var_gop = tk.StringVar()
        self.var_duration = tk.StringVar()
        self.var_dup = tk.BooleanVar()
        self.var_auto_dev = tk.BooleanVar()
        self.var_auto_adb = tk.BooleanVar()

        self._row_combo(left, 1, "Transport Mode", self.var_transport, ["rndis-tcp", "usb-adb"], bg=panel_bg)
        self._row_entry(left, 2, "Goggles RNDIS IP", self.var_host, bg=panel_bg)
        self._row_entry(left, 3, "TCP Port", self.var_port, bg=panel_bg)
        self._row_combo(
            left,
            4,
            "Encoder Pipeline",
            self.var_mode,
            ["auto", "dxgi-nvenc", "d3d11-nvenc", "qsv-zc", "amf-d3d11", "nvenc-cpu", "testsrc2"],
            bg=panel_bg,
        )
        self._row_combo(left, 5, "Monitor Index", self.var_output_idx, ["0", "1", "2", "3"], bg=panel_bg)
        self._row_combo(left, 6, "Capture FPS", self.var_fps, ["60", "90", "120"], bg=panel_bg)
        self._row_combo(left, 7, "Bitrate (CBR/VBR)", self.var_bitrate, ["6M", "8M", "10M", "12M", "16M", "20M"], bg=panel_bg)
        self._row_combo(left, 8, "VBV Bufsize", self.var_bufsize, ["300K", "400K", "600K", "800K"], bg=panel_bg)
        self._row_entry(left, 9, "Keyframe GOP (frames)", self.var_gop, bg=panel_bg)
        self._row_entry(left, 10, "Duration sec (0=infinite)", self.var_duration, bg=panel_bg)

        self._mk_check(left, text="Duplicate static frames (steady 60fps)", variable=self.var_dup, bg=panel_bg).grid(
            row=11, column=0, columnspan=2, sticky="w", padx=14, pady=(6, 3)
        )
        self._mk_check(left, text="Auto-launch receiver & restore stock UI", variable=self.var_auto_dev, bg=panel_bg).grid(
            row=12, column=0, columnspan=2, sticky="w", padx=14, pady=(3, 3)
        )
        self._mk_check(left, text="Auto-enable ADB session after reboot (N3 0900)", variable=self.var_auto_adb, bg=panel_bg).grid(
            row=13, column=0, columnspan=2, sticky="w", padx=14, pady=(3, 10)
        )

        # Right: Goggles Receiver settings
        tk.Label(
            right, text="Goggles Receiver Backend & Tuning", bg=panel_bg, fg="#f0f4f8", font=("Segoe UI", 11, "bold")
        ).grid(row=0, column=0, columnspan=2, sticky="w", padx=14, pady=(12, 8))
        right.grid_columnconfigure(1, weight=1)

        self.var_backend = tk.StringVar()
        self.var_v0_maxq = tk.StringVar()
        self.var_use_exp = tk.BooleanVar()
        self.var_reorder = tk.BooleanVar()
        self.var_nodelay = tk.BooleanVar()
        self.var_skip_sub = tk.BooleanVar()
        self.var_in_buf = tk.StringVar()
        self.var_main_buf = tk.StringVar()
        self.var_ts_mode = tk.StringVar()

        self._row_combo(right, 1, "Receiver Backend", self.var_backend, ["video0", "omx"], bg=panel_bg)
        self._row_combo(right, 2, "VIDEO0 Max FIFO Queue", self.var_v0_maxq, ["0", "2", "3", "4"], bg=panel_bg)

        self._mk_check(right, text="Use experimental mod (/vendor/mod_pc_display_exp.so)", variable=self.var_use_exp, bg=panel_bg).grid(
            row=3, column=0, columnspan=2, sticky="w", padx=14, pady=4
        )
        self._mk_check(right, text="Disable VC8000D frame reorder (0x7f000036)", variable=self.var_reorder, bg=panel_bg).grid(
            row=4, column=0, columnspan=2, sticky="w", padx=14, pady=4
        )
        self._mk_check(right, text="Device socket TCP_NODELAY", variable=self.var_nodelay, bg=panel_bg).grid(
            row=5, column=0, columnspan=2, sticky="w", padx=14, pady=4
        )
        self._mk_check(right, text="Skip per-frame sub-layer memset (ODJI_PC_SKIP_SUB)", variable=self.var_skip_sub, bg=panel_bg).grid(
            row=6, column=0, columnspan=2, sticky="w", padx=14, pady=4
        )
        self._row_combo(right, 7, "Decoder In Buffers (min 3)", self.var_in_buf, ["3", "4", "6", "8", "16"], bg=panel_bg)
        self._row_combo(right, 8, "Tunnel Main Buffers (min 3)", self.var_main_buf, ["3", "4", "5", "7"], bg=panel_bg)
        self._row_combo(right, 9, "Timestamp Mode", self.var_ts_mode, ["real", "zero", "synthetic"], bg=panel_bg)

        btn_save = self._mk_button(right, text="Save Settings", padx=16, pady=6, command=self._on_save_settings)
        btn_save.grid(row=11, column=0, sticky="w", padx=14, pady=(18, 12))

        self.btn_restore_quick = self._mk_button(
            right,
            text="Force Restore Stock UI",
            bg="#495264",
            hover="#394150",
            padx=14,
            pady=6,
            command=self._on_force_restore,
        )
        self.btn_restore_quick.grid(row=11, column=1, sticky="e", padx=14, pady=(18, 12))
        self._device_action_buttons.extend([self.btn_start, self.btn_restore_quick])

    def _build_device_tab(self) -> None:
        panel_bg = "#232833"
        top = tk.Frame(self.tab_device, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        top.pack(fill="x", padx=8, pady=8)

        self._mk_button(top, text="Refresh Status", command=self._refresh_status_async).pack(
            side="left", padx=(10, 6), pady=10
        )
        self.btn_enable_adb = self._mk_button(
            top,
            text="Enable ADB Session",
            bg="#1f7a4c",
            hover="#17613b",
            command=self._on_enable_adb,
        )
        self.btn_enable_adb.pack(side="left", padx=6, pady=10)
        self._device_action_buttons.append(self.btn_enable_adb)
        self._mk_button(
            top,
            text="Assign RNDIS IP (192.168.60.1)",
            bg="#3a506b",
            hover="#2e4057",
            command=self._on_assign_rndis,
        ).pack(side="left", padx=6, pady=10)
        self._mk_button(
            top,
            text="Pull Device Logs",
            bg="#3a506b",
            hover="#2e4057",
            command=self._on_pull_device_logs,
        ).pack(side="left", padx=6, pady=10)
        self._mk_button(
            top,
            text="Auto-Detect GPU",
            bg="#3a506b",
            hover="#2e4057",
            command=self._probe_gpu_async,
        ).pack(side="left", padx=6, pady=10)
        self.btn_restore_dev = self._mk_button(
            top,
            text="Force Restore Stock UI",
            bg="#b33939",
            hover="#8f2929",
            command=self._on_force_restore,
        )
        self.btn_restore_dev.pack(side="right", padx=10, pady=10)
        self._device_action_buttons.append(self.btn_restore_dev)

        self.txt_status = self._make_textbox(self.tab_device, height_lines=10, font_size=10, expand=False)

        paths_frame = tk.Frame(self.tab_device, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        paths_frame.pack(fill="x", padx=8, pady=(0, 8))
        paths_frame.grid_columnconfigure(1, weight=1)

        self.var_ffmpeg = tk.StringVar()
        self.var_adb = tk.StringVar()
        self.var_opendji = tk.StringVar()
        self.var_backup = tk.StringVar()

        self._row_path(paths_frame, 0, "FFmpeg Binary", self.var_ffmpeg, is_dir=False, bg=panel_bg)
        self._row_path(paths_frame, 1, "ADB Binary", self.var_adb, is_dir=False, bg=panel_bg)
        self._row_path(paths_frame, 2, "OpenDJI Repo Dir", self.var_opendji, is_dir=True, bg=panel_bg)
        self._row_path(paths_frame, 3, "Backup Dir (vendor.img)", self.var_backup, is_dir=True, bg=panel_bg)

        self.txt_dev_logs = self._make_textbox(self.tab_device, height_lines=12, font_size=9, expand=True)

    def _build_mod_tab(self) -> None:
        panel_bg = "#232833"
        warn_bg = "#3b2618"
        warn = tk.Frame(self.tab_mod, bg=warn_bg, highlightthickness=1, highlightbackground="#9e5a23", bd=0)
        warn.pack(fill="x", padx=8, pady=8)
        tk.Label(
            warn,
            text=(
                "SAFETY NOTICE: Installing or removing /vendor/mod_pc_display_exp.so remounts /vendor rw briefly "
                "using OpenDJI's atomic temp->sync->rename->chmod->md5->ro protocol. Never touch stock files or "
                "disconnect USB during a write. Always keep verified vendor.img backups."
            ),
            bg=warn_bg,
            fg="#ffdcb8",
            font=("Segoe UI", 9),
            wraplength=880,
            justify="left",
        ).pack(padx=12, pady=10, anchor="w")

        btns = tk.Frame(self.tab_mod, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        btns.pack(fill="x", padx=8, pady=(0, 8))

        self._mk_button(btns, text="Run Pre-Flight Check", command=self._on_preflight).pack(
            side="left", padx=(10, 6), pady=10
        )
        self.btn_backup_vendor = self._mk_button(
            btns,
            text="Backup /vendor",
            bg="#2d5f73",
            hover="#234c5c",
            command=self._on_backup_vendor,
        )
        self.btn_backup_vendor.pack(side="left", padx=6, pady=10)
        self._device_action_buttons.append(self.btn_backup_vendor)
        self.btn_install_mod = self._mk_button(
            btns,
            text="Install / Verify Mod",
            bg="#1f7a4c",
            hover="#17613b",
            command=self._on_install_mod,
        )
        self.btn_install_mod.pack(side="left", padx=6, pady=10)
        self.btn_sync_launcher = self._mk_button(
            btns,
            text="Sync Launcher",
            bg="#3a506b",
            hover="#2e4057",
            command=self._on_sync_launcher,
        )
        self.btn_sync_launcher.pack(side="left", padx=6, pady=10)
        self.btn_remove_mod = self._mk_button(
            btns,
            text="Remove Experimental Mod",
            bg="#b33939",
            hover="#8f2929",
            command=self._on_remove_mod,
        )
        self.btn_remove_mod.pack(side="right", padx=10, pady=10)
        self._device_action_buttons.extend([self.btn_install_mod, self.btn_sync_launcher, self.btn_remove_mod])

        self.txt_mod = self._make_textbox(self.tab_mod, height_lines=16, font_size=10, expand=True)

    def _build_logs_tab(self) -> None:
        panel_bg = "#232833"
        bar = tk.Frame(self.tab_logs, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        bar.pack(fill="x", padx=8, pady=8)
        self._mk_button(
            bar, text="Clear Logs", command=lambda: self.txt_logs.delete("1.0", "end")
        ).pack(side="right", padx=10, pady=8)
        self.txt_logs = self._make_textbox(self.tab_logs, height_lines=20, font_size=9, expand=True)

    # ------------------------------------------------------------ Helpers --

    def _make_textbox(self, parent: tk.Misc, *, height_lines: int, font_size: int, expand: bool) -> tk.Text:
        wrap = tk.Frame(parent, bg="#14171d", highlightthickness=1, highlightbackground="#2e3544", bd=0)
        wrap.pack(fill="both" if expand else "x", expand=expand, padx=8, pady=(0, 8))
        txt = tk.Text(
            wrap,
            height=height_lines,
            bg="#14171d",
            fg="#dce4ee",
            insertbackground="#dce4ee",
            selectbackground="#1f6aa5",
            font=("Consolas", font_size),
            relief="flat",
            borderwidth=0,
            padx=8,
            pady=6,
            wrap="word",
        )
        sb = tk.Scrollbar(wrap, orient="vertical", command=txt.yview)
        txt.configure(yscrollcommand=sb.set)
        sb.pack(side="right", fill="y")
        txt.pack(side="left", fill="both", expand=True)
        return txt

    def _stat_card(self, parent: tk.Misc, col: int, label: str, initial: str) -> tk.Label:
        card_bg = "#232833"
        card = tk.Frame(parent, bg=card_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        card.grid(row=0, column=col, sticky="ew", padx=5)
        tk.Label(card, text=label, bg=card_bg, fg="#9aa4b2", font=("Segoe UI", 9)).pack(
            anchor="w", padx=12, pady=(8, 0)
        )
        val = tk.Label(card, text=initial, bg=card_bg, fg="#f0f4f8", font=("Segoe UI", 16, "bold"))
        val.pack(anchor="w", padx=12, pady=(2, 10))
        return val

    def _row_entry(self, parent: tk.Misc, row: int, label: str, var: tk.StringVar, *, bg: str) -> None:
        tk.Label(parent, text=label, bg=bg, fg="#dce4ee", font=("Segoe UI", 10)).grid(
            row=row, column=0, sticky="w", padx=14, pady=4
        )
        tk.Entry(
            parent,
            textvariable=var,
            width=26,
            bg="#15181e",
            fg="#f0f4f8",
            insertbackground="#f0f4f8",
            relief="flat",
            highlightthickness=1,
            highlightbackground="#3a4354",
            highlightcolor="#1f6aa5",
            font=("Segoe UI", 10),
        ).grid(row=row, column=1, sticky="ew", padx=14, pady=4, ipady=3)

    def _row_combo(self, parent: tk.Misc, row: int, label: str, var: tk.StringVar, values: list[str], *, bg: str) -> None:
        tk.Label(parent, text=label, bg=bg, fg="#dce4ee", font=("Segoe UI", 10)).grid(
            row=row, column=0, sticky="w", padx=14, pady=4
        )
        ttk.Combobox(
            parent,
            textvariable=var,
            values=values,
            width=22,
            style="Dark.TCombobox",
            font=("Segoe UI", 9),
        ).grid(row=row, column=1, sticky="ew", padx=14, pady=4)

    def _row_path(self, parent: tk.Misc, row: int, label: str, var: tk.StringVar, *, is_dir: bool, bg: str) -> None:
        tk.Label(parent, text=label, bg=bg, fg="#dce4ee", font=("Segoe UI", 10)).grid(
            row=row, column=0, sticky="w", padx=10, pady=4
        )
        tk.Entry(
            parent,
            textvariable=var,
            bg="#15181e",
            fg="#f0f4f8",
            insertbackground="#f0f4f8",
            relief="flat",
            highlightthickness=1,
            highlightbackground="#3a4354",
            highlightcolor="#1f6aa5",
            font=("Segoe UI", 9),
        ).grid(row=row, column=1, sticky="ew", padx=6, pady=4, ipady=3)

        def browse() -> None:
            p = filedialog.askdirectory() if is_dir else filedialog.askopenfilename()
            if p:
                var.set(p)

        self._mk_button(parent, text="Browse", padx=12, pady=4, command=browse).grid(row=row, column=2, padx=10, pady=4)

    def _log(self, msg: str) -> None:
        ts = datetime.now().strftime("%H:%M:%S")
        self._log_queue.put(f"[{ts}] {msg}")

    def _safe_after(self, ms: int, fn) -> None:
        if self._closing:
            return
        try:
            def _wrapped() -> None:
                if not self._closing:
                    fn()
            self.after(ms, _wrapped)
        except tk.TclError:
            pass

    def _set_device_ops_enabled(self, enabled: bool) -> None:
        state = "normal" if enabled else "disabled"
        for btn in self._device_action_buttons:
            try:
                btn.configure(state=state)
            except tk.TclError:
                pass

    def _on_root_configure(self, event: tk.Event) -> None:
        if event.widget is self:
            sz = (event.width, event.height)
            if self._last_win_size == (0, 0):
                self._last_win_size = sz
                return
            if sz != self._last_win_size:
                self._last_win_size = sz
                self._resizing_until = time.monotonic() + 0.18
                if not self._resize_hidden:
                    self._resize_hidden = True
                    self._tab_container.pack_forget()
                    self._resize_placeholder.pack(fill="both", expand=True)
                if self._resize_restore_id is not None:
                    try:
                        self.after_cancel(self._resize_restore_id)
                    except tk.TclError:
                        pass
                self._resize_restore_id = self.after(120, self._finish_resize)

    def _finish_resize(self) -> None:
        self._resize_restore_id = None
        if self._closing or not self._resize_hidden:
            return
        self._resize_hidden = False
        self._resize_placeholder.pack_forget()
        self._tab_container.pack(fill="both", expand=True)

    def _register_global_hotkey(self) -> None:
        """Register Windows global hotkey Ctrl+Alt+S to toggle Start/Stop from fullscreen sims."""
        if sys.platform != "win32":
            return
        try:
            # MOD_ALT=0x1, MOD_CONTROL=0x2, MOD_NOREPEAT=0x4000, VK_S=0x53
            if ctypes.windll.user32.RegisterHotKey(None, 0x4E33, 0x4003, 0x53):
                self._hotkey_registered = True
        except Exception:
            pass

    def _poll_global_hotkey(self) -> None:
        if not self._hotkey_registered or sys.platform != "win32":
            return
        try:
            from ctypes import wintypes

            msg = wintypes.MSG()
            # WM_HOTKEY = 0x0312, PM_REMOVE = 0x0001
            while ctypes.windll.user32.PeekMessageW(ctypes.byref(msg), None, 0x0312, 0x0312, 0x0001):
                if msg.wParam == 0x4E33:
                    if self._streaming:
                        self._log("Global hotkey Ctrl+Alt+S -> stopping stream...")
                        self._on_stop_stream()
                    else:
                        self._log("Global hotkey Ctrl+Alt+S -> starting stream...")
                        self._on_start_stream()
        except Exception:
            pass

    def _drain_queues(self) -> None:
        if self._closing:
            return
        self._poll_global_hotkey()
        if time.monotonic() < self._resizing_until:
            self._safe_after(150, self._drain_queues)
            return
        while not self._log_queue.empty():
            line = self._log_queue.get_nowait()
            self.txt_logs.insert("end", line + "\n")
            self.txt_logs.see("end")
        latest: StreamStats | None = None
        while not self._stats_queue.empty():
            latest = self._stats_queue.get_nowait()
        if latest is not None:
            self.val_fps.configure(text=f"{latest.fps:.1f}")
            self.val_mbps.configure(text=f"{latest.bitrate_mbps:.1f} Mbps")
            self.val_send.configure(text=f"{latest.last_send_ms:.2f} ms")
            self.val_frames.configure(text=f"{latest.frames} / {latest.idr_frames}")
        self._safe_after(100, self._drain_queues)

    def _apply_cfg_to_ui(self, cfg: StreamConfig) -> None:
        self.var_transport.set(cfg.transport_mode)
        self.var_host.set(cfg.host)
        self.var_port.set(str(cfg.port))
        self.var_mode.set(cfg.encoder_mode)
        self.var_output_idx.set(str(cfg.output_idx))
        self.var_fps.set(str(cfg.fps))
        self.var_bitrate.set(cfg.bitrate)
        self.var_bufsize.set(cfg.bufsize)
        self.var_gop.set(str(cfg.gop))
        self.var_duration.set(str(int(cfg.duration_sec) if cfg.duration_sec.is_integer() else cfg.duration_sec))
        self.var_dup.set(cfg.dup_frames)
        self.var_auto_dev.set(cfg.auto_start_device)
        self.var_auto_adb.set(cfg.auto_enable_adb)

        self.var_backend.set(cfg.receiver_backend)
        self.var_v0_maxq.set(str(cfg.video0_max_queued))
        self.var_use_exp.set(cfg.use_experimental_mod)
        self.var_reorder.set(cfg.omx.disable_reorder)
        self.var_nodelay.set(cfg.omx.tcp_nodelay)
        self.var_skip_sub.set(cfg.omx.skip_sub)
        self.var_in_buf.set(str(cfg.omx.in_buf))
        self.var_main_buf.set(str(cfg.omx.main_buf))
        self.var_ts_mode.set(cfg.omx.ts_mode)

        self.var_ffmpeg.set(cfg.ffmpeg_path or find_ffmpeg())
        self.var_adb.set(cfg.adb_path or find_adb())
        self.var_opendji.set(cfg.opendji_root)
        self.var_backup.set(cfg.backup_dir)

    def _collect_cfg_from_ui(self) -> StreamConfig:
        cfg = StreamConfig(
            transport_mode=self.var_transport.get().strip() or "usb-adb",  # type: ignore[arg-type]
            host=self.var_host.get().strip(),
            port=int(self.var_port.get().strip()),
            encoder_mode=self.var_mode.get().strip(),  # type: ignore[arg-type]
            output_idx=int(self.var_output_idx.get().strip() or "0"),
            fps=int(self.var_fps.get().strip()),
            bitrate=self.var_bitrate.get().strip(),
            bufsize=self.var_bufsize.get().strip(),
            gop=int(self.var_gop.get().strip()),
            dup_frames=self.var_dup.get(),
            duration_sec=float(self.var_duration.get().strip() or "0"),
            use_experimental_mod=self.var_use_exp.get(),
            receiver_backend=self.var_backend.get().strip(),  # type: ignore[arg-type]
            video0_max_queued=int(self.var_v0_maxq.get().strip()),
            auto_start_device=self.var_auto_dev.get(),
            auto_enable_adb=self.var_auto_adb.get(),
            ffmpeg_path=self.var_ffmpeg.get().strip(),
            adb_path=self.var_adb.get().strip(),
            opendji_root=self.var_opendji.get().strip(),
            backup_dir=self.var_backup.get().strip(),
            omx=OmxConfig(
                disable_reorder=self.var_reorder.get(),
                tcp_nodelay=self.var_nodelay.get(),
                in_buf=int(self.var_in_buf.get().strip()),
                main_buf=int(self.var_main_buf.get().strip()),
                skip_sub=self.var_skip_sub.get(),
                ts_mode=self.var_ts_mode.get().strip(),  # type: ignore[arg-type]
            ),
        )
        cfg.validate()
        return cfg

    # ------------------------------------------------------------ Actions --

    def _on_preset_selected(self, name: str) -> None:
        preset = PRESETS.get(name)
        if not preset:
            return
        try:
            cur = self._collect_cfg_from_ui()
        except Exception:
            cur = self.cfg
        merged = cur.to_dict()
        merged.update({k: v for k, v in preset.items() if k != "omx"})
        merged["omx"].update(preset.get("omx", {}))
        self._apply_cfg_to_ui(StreamConfig.from_dict(merged))
        self._log(f"Applied preset: {name}")

    def _on_save_settings(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
            p = save_settings(cfg)
            self.cfg = cfg
            self._log(f"Saved settings to {p}")
        except Exception as exc:
            messagebox.showerror("Invalid Settings", str(exc))

    def _set_streaming_state(self, active: bool, label: str) -> None:
        if self._closing:
            return
        self._streaming = active
        self._set_device_ops_enabled(not active)
        self.btn_stop.configure(state="normal" if active else "disabled")
        color = "#1f7a4c" if label == "STREAMING" else ("#b07d2b" if active else "#2a3140")
        self.badge_status.configure(text=label, bg=color)

    def _on_start_stream(self) -> None:
        if not self._op_lock.acquire(blocking=False):
            messagebox.showinfo("Operation in Progress", "Wait for the active device operation to finish first.")
            return
        try:
            cfg = self._collect_cfg_from_ui()
            save_settings(cfg)
            self.cfg = cfg
        except Exception as exc:
            self._op_lock.release()
            messagebox.showerror("Invalid Settings", str(exc))
            return

        self._set_streaming_state(True, "STARTING...")

        def run_flow() -> None:
            dev = DeviceController(cfg, on_log=self._log)
            self._started_device = False
            try:
                if cfg.auto_start_device:
                    ok, msg = dev.start_receiver()
                    if not ok:
                        self._log(f"ERROR: {msg}")
                        self._safe_after(0, lambda m=msg: messagebox.showerror("Receiver Launch Failed", m))
                        return
                    self._started_device = True

                self._safe_after(0, lambda: self._set_streaming_state(True, "STREAMING"))
                worker = StreamWorker(
                    cfg,
                    on_stats=lambda s: self._stats_queue.put(s),
                    on_log=self._log,
                )
                self._stream_worker = worker
                worker.run()
            except Exception as exc:
                self._log(f"Stream error: {exc}")
                self._safe_after(0, lambda e=str(exc): messagebox.showerror("Stream Error", e))
            finally:
                self._stream_worker = None
                if self._started_device:
                    self._safe_after(0, lambda: self._set_streaming_state(True, "RESTORING UI..."))
                    dev.restore_stock_ui(stability_sec=4.0)
                    self._started_device = False
                self._op_lock.release()
                self._safe_after(0, lambda: self._set_streaming_state(False, "IDLE"))
                self._safe_after(200, self._refresh_status_async)

        self._stream_thread = threading.Thread(target=run_flow, daemon=True)
        self._stream_thread.start()

    def _on_stop_stream(self) -> None:
        self._log("Stop requested by user...")
        if self._stream_worker:
            self._stream_worker.stop()

    def _run_serialized_device_op(self, badge: str, fn) -> None:
        if not self._op_lock.acquire(blocking=False):
            messagebox.showinfo("Operation in Progress", "Wait for the active device operation to finish first.")
            return
        self._set_device_ops_enabled(False)
        self.badge_status.configure(text=badge, bg="#b07d2b")

        def wrapper() -> None:
            try:
                fn()
            except Exception as exc:
                self._log(f"ERROR ({badge}): {exc}")
                self._safe_after(0, lambda e=str(exc), b=badge: messagebox.showerror(b, e))
            finally:
                self._op_lock.release()
                self._safe_after(0, lambda: (
                    self._set_device_ops_enabled(True),
                    self.badge_status.configure(text="IDLE", bg="#2a3140"),
                ))
                self._safe_after(100, self._refresh_status_async)

        threading.Thread(target=wrapper, daemon=True).start()

    def _on_enable_adb(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception:
            cfg = self.cfg

        def work() -> None:
            ok, msg = DeviceController(cfg, on_log=self._log).enable_adb_session()
            self._log(("ADB: " if ok else "ADB ERROR: ") + msg)
            if not ok:
                self._safe_after(0, lambda m=msg: messagebox.showwarning("Enable ADB Session", m))

        self._run_serialized_device_op("ENABLING ADB...", work)

    def _on_force_restore(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception:
            cfg = self.cfg
        self._run_serialized_device_op(
            "RESTORING UI...",
            lambda: DeviceController(cfg, on_log=self._log).restore_stock_ui(stability_sec=2.0),
        )

    def _probe_gpu_async(self) -> None:
        ff = self.var_ffmpeg.get().strip()

        def work() -> None:
            res = detect_best_encoder(ff)
            self._log(f"GPU Encoder Probe: {res.summary()}")
            for k, v in res.details.items():
                self._log(f"  encoder {k}: {v}")

        threading.Thread(target=work, daemon=True).start()

    def _refresh_status_async(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception:
            cfg = self.cfg

        def work() -> None:
            st = DeviceController(cfg).query_status()
            lines = [
                f"ADB Connected       : {'YES' if st.adb_ok else 'NO'}",
                f"RNDIS ({cfg.host}) : {'PING OK' if st.rndis_ok else 'UNREACHABLE'}",
                f"Stock UI            : {'UP' if st.stock_ui_up else 'DOWN'} "
                f"(dji.glasses_service={st.glasses_service_prop or '?'}, init.svc={st.init_svc_state or '?'}, 0x1c00={st.mailbox_0x1c00})",
                f"Port {cfg.port} LISTEN    : {'YES' if st.port_5572_listening else 'NO'}",
                f"Battery             : {f'{st.battery_percent}%' if st.battery_percent is not None else 'Not in log yet (check goggles OSD)'}",
                f"/vendor Mount       : {st.vendor_mount or 'unknown'} (ro={st.vendor_is_ro})",
                f"mod_pc_display_exp  : {st.exp_mod_md5 or 'NOT INSTALLED'}",
                f"mod_pc_display      : {st.stock_mod_md5 or 'unknown'}",
                f"mod_display_hook    : {st.hook_mod_md5 or 'unknown'}",
            ]
            if st.error:
                lines.append(f"Error               : {st.error}")
            text = "\n".join(lines)
            self._safe_after(0, lambda t=text: self._set_textbox(self.txt_status, t))

        threading.Thread(target=work, daemon=True).start()

    def _on_assign_rndis(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception:
            cfg = self.cfg

        def work() -> None:
            ok, msg = DeviceController(cfg, on_log=self._log).assign_windows_rndis_ip()
            self._log(msg)
            if not ok:
                self._safe_after(0, lambda m=msg: messagebox.showwarning("RNDIS IP Assignment", m))

        self._run_serialized_device_op("ASSIGNING RNDIS IP...", work)

    def _on_pull_device_logs(self) -> None:
        cfg = self._collect_cfg_from_ui()

        def work() -> None:
            pc_log, ui_out = DeviceController(cfg).read_device_logs()
            combined = f"=== /data/local/tmp/odji/pc-display.log ===\n{pc_log}\n\n=== /data/local/tmp/odji/ui.out ===\n{ui_out}\n"
            self._safe_after(0, lambda c=combined: self._set_textbox(self.txt_dev_logs, c))

        threading.Thread(target=work, daemon=True).start()

    def _on_preflight(self) -> None:
        cfg = self._collect_cfg_from_ui()

        def work() -> None:
            pf = ModManager(cfg, on_log=self._log).preflight()
            lines = [
                f"PRE-FLIGHT: {'READY' if pf.ok else 'BLOCKED'}",
                f"Local bundled mod : {pf.local_mod_bytes} bytes, md5={pf.local_mod_md5}",
                f"Device exp mod    : {pf.status.exp_mod_md5 or 'not installed'}",
                f"Backups           : {'OK' if pf.backups_ok else 'FAILED'} ({pf.backup_details})",
                f"/vendor ro        : {pf.status.vendor_is_ro} ({pf.status.vendor_mount})",
                f"Battery           : {pf.status.battery_percent if pf.status.battery_percent is not None else 'unknown'}%",
            ]
            if pf.warnings:
                lines.append("\nWARNINGS:\n  - " + "\n  - ".join(pf.warnings))
            if pf.blockers:
                lines.append("\nBLOCKERS:\n  - " + "\n  - ".join(pf.blockers))
            out = "\n".join(lines)
            self._safe_after(0, lambda o=out: self._set_textbox(self.txt_mod, o))

        threading.Thread(target=work, daemon=True).start()

    def _on_backup_vendor(self) -> None:
        cfg = self._collect_cfg_from_ui()

        def work() -> None:
            ok, msg = ModManager(cfg, on_log=self._log).backup_vendor_partitions()
            out = ("OK: " if ok else "FAILED: ") + msg
            self._safe_after(0, lambda o=out: self._set_textbox(self.txt_mod, o))
            self._safe_after(0, self._refresh_status_async)

        self._run_serialized_device_op("BACKING UP /vendor...", work)

    def _on_sync_launcher(self) -> None:
        cfg = self._collect_cfg_from_ui()

        def work() -> None:
            ok, msg = DeviceController(cfg, on_log=self._log).sync_launcher_script()
            out = ("OK: " if ok else "FAILED: ") + msg
            self._safe_after(0, lambda o=out: self._set_textbox(self.txt_mod, o))

        self._run_serialized_device_op("SYNCING...", work)

    def _on_install_mod(self) -> None:
        if not messagebox.askyesno(
            "Confirm /vendor Write",
            "This will atomically install /vendor/mod_pc_display_exp.so using OpenDJI's vendor_push.py "
            "(leaving stock /vendor/mod_pc_display.so and /vendor/mod_display_hook.so untouched).\n\n"
            "Have you verified goggles battery is >= 40% on the goggles display and USB cable is secure?",
        ):
            return
        cfg = self._collect_cfg_from_ui()

        def work() -> None:
            ok, msg = ModManager(cfg, on_log=self._log).install_experimental_mod(allow_unknown_battery=True)
            out = ("SUCCESS: " if ok else "FAILED: ") + msg
            self._safe_after(0, lambda o=out: self._set_textbox(self.txt_mod, o))

        self._run_serialized_device_op("INSTALLING MOD...", work)

    def _on_remove_mod(self) -> None:
        if not messagebox.askyesno(
            "Confirm Removal",
            "Remove ONLY /vendor/mod_pc_display_exp.so and remount /vendor read-only?",
        ):
            return
        cfg = self._collect_cfg_from_ui()

        def work() -> None:
            ok, msg = ModManager(cfg, on_log=self._log).remove_experimental_mod()
            out = ("SUCCESS: " if ok else "FAILED: ") + msg
            self._safe_after(0, lambda o=out: self._set_textbox(self.txt_mod, o))

        self._run_serialized_device_op("REMOVING MOD...", work)

    @staticmethod
    def _set_textbox(widget: tk.Text, text: str) -> None:
        widget.delete("1.0", "end")
        widget.insert("1.0", text)

    def _on_close(self) -> None:
        self._closing = True
        if self._hotkey_registered and sys.platform == "win32":
            try:
                ctypes.windll.user32.UnregisterHotKey(None, 0x4E33)
            except Exception:
                pass
            self._hotkey_registered = False
        if self._stream_worker:
            self._stream_worker.stop()
        if self._stream_thread and self._stream_thread.is_alive():
            self._stream_thread.join(timeout=12.0)
        self.destroy()


def launch_gui() -> int:
    app = OpenN3DisplayApp()
    app.mainloop()
    return 0
