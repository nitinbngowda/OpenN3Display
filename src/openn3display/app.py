"""Sleek, minimalistic native dark desktop GUI for OpenN3Display (83 FPS Win32 resize).

Focuses exclusively on the verified zero-/vendor-write VIDEO0 zero-copy pipeline
(25-30 ms with native DXGI->D3D11 NVENC). Legacy OMX /vendor tooling remains
available via the headless CLI (`openn3display --help`) and documented in docs/.
"""

from __future__ import annotations

import ctypes
from dataclasses import replace
from datetime import datetime
import queue
import sys
import threading
import time
import tkinter as tk
from tkinter import messagebox, ttk

from . import __app_name__, __version__
from .config import StreamConfig, load_settings, save_settings
from .device import DeviceController, DeviceStatus
from .gpu_probe import detect_best_encoder
from .hud import GogglesTelemetry, TelemetryHud
from .streamer import StreamStats, StreamWorker

# Minimalistic OLED-obsidian dark palette
BG_ROOT = "#0d1117"
BG_CARD = "#161b22"
BG_WELL = "#0b0e14"
BORDER = "#262c36"
FG_PRIMARY = "#f0f6fc"
FG_SECONDARY = "#8b949e"
FG_MUTED = "#6e7681"
ACCENT_BLUE = "#2f81f7"
ACCENT_BLUE_H = "#1f6feb"
ACCENT_GREEN = "#238636"
ACCENT_GREEN_H = "#2ea043"
ACCENT_RED = "#da3633"
ACCENT_RED_H = "#b62324"
BTN_GHOST = "#21262d"
BTN_GHOST_H = "#30363d"

TRANSPORT_LABELS: dict[str, str] = {
    "RNDIS USB (Fastest, 25-30 ms)": "rndis-tcp",
    "USB Plug-and-Play (No IP Setup)": "usb-adb",
}
TRANSPORT_TO_LABEL: dict[str, str] = {v: k for k, v in TRANSPORT_LABELS.items()}


class OpenN3DisplayApp(tk.Tk):
    def __init__(self) -> None:
        super().__init__()
        self.title(f"{__app_name__} v{__version__}")
        self.geometry("840x590")
        self.minsize(740, 520)
        self.configure(bg=BG_ROOT)
        self._apply_dark_theme()

        self.cfg = load_settings()
        self.cfg.receiver_backend = "video0"

        self._log_queue: queue.Queue[str] = queue.Queue()
        self._stats_queue: queue.Queue[StreamStats] = queue.Queue()
        self._stream_worker: StreamWorker | None = None
        self._stream_thread: threading.Thread | None = None
        self._cancel_start = threading.Event()
        self._hud_stop = threading.Event()
        self._hud = TelemetryHud(self, output_idx=self.cfg.output_idx)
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
        """Configure minimalistic dark ttk combobox styling and Win10/11 DWM dark titlebar."""
        style = ttk.Style(self)
        try:
            style.theme_use("clam")
        except tk.TclError:
            pass
        style.configure(
            "Dark.TCombobox",
            fieldbackground=BG_WELL,
            background=BTN_GHOST,
            foreground=FG_PRIMARY,
            arrowcolor=FG_SECONDARY,
            bordercolor=BORDER,
            lightcolor=BTN_GHOST,
            darkcolor=BG_WELL,
            padding=(8, 5),
        )
        style.map(
            "Dark.TCombobox",
            fieldbackground=[("readonly", BG_WELL)],
            foreground=[("readonly", FG_PRIMARY)],
            selectbackground=[("readonly", ACCENT_BLUE)],
            selectforeground=[("readonly", "#ffffff")],
        )
        self.option_add("*TCombobox*Listbox.background", BG_CARD)
        self.option_add("*TCombobox*Listbox.foreground", FG_PRIMARY)
        self.option_add("*TCombobox*Listbox.selectBackground", ACCENT_BLUE)
        self.option_add("*TCombobox*Listbox.selectForeground", "#ffffff")

        if sys.platform == "win32":
            try:
                self.update_idletasks()
                hwnd = ctypes.windll.user32.GetParent(self.winfo_id())
                val = ctypes.c_int(1)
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
        bg: str = BTN_GHOST,
        hover: str = BTN_GHOST_H,
        fg: str = FG_PRIMARY,
        bold: bool = False,
        padx: int = 14,
        pady: int = 7,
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
            disabledforeground=FG_MUTED,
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
            fg=FG_SECONDARY,
            activebackground=bg,
            activeforeground=FG_PRIMARY,
            selectcolor=BG_WELL,
            highlightthickness=0,
            bd=0,
            font=("Segoe UI", 9),
        )

    # ------------------------------------------------------------------ UI --

    def _build_ui(self) -> None:
        # Unified minimalistic top navigation bar
        topbar = tk.Frame(self, bg=BG_CARD, highlightthickness=0, bd=0)
        topbar.pack(fill="x")

        tk.Label(
            topbar,
            text=__app_name__,
            bg=BG_CARD,
            fg=FG_PRIMARY,
            font=("Segoe UI", 14, "bold"),
        ).pack(side="left", padx=(20, 22), pady=13)

        nav = tk.Frame(topbar, bg=BG_CARD, highlightthickness=0, bd=0)
        nav.pack(side="left", pady=10)

        self.badge_status = tk.Label(
            topbar,
            text="●  IDLE",
            bg=BTN_GHOST,
            fg=FG_SECONDARY,
            font=("Segoe UI", 9, "bold"),
            padx=12,
            pady=4,
        )
        self.badge_status.pack(side="right", padx=20, pady=12)

        # Hairline divider under header
        tk.Frame(self, bg=BORDER, height=1, highlightthickness=0, bd=0).pack(fill="x")

        # Main content area
        shell = tk.Frame(self, bg=BG_ROOT, highlightthickness=0, bd=0)
        shell.pack(fill="both", expand=True, padx=20, pady=16)

        self._tab_container = tk.Frame(shell, bg=BG_ROOT, highlightthickness=0, bd=0)
        self._tab_container.pack(fill="both", expand=True)

        self._resize_placeholder = tk.Frame(shell, bg=BG_ROOT, highlightthickness=0, bd=0)

        self._tab_frames: dict[str, tk.Frame] = {}
        self._tab_buttons: dict[str, tk.Button] = {}
        self._active_tab = ""

        for name in ("Stream", "Device", "Logs"):
            btn = self._mk_button(
                nav,
                text=name,
                bg=BG_CARD,
                hover=BTN_GHOST,
                fg=FG_SECONDARY,
                padx=14,
                pady=5,
                command=lambda n=name: self._select_tab(n),
            )
            btn.pack(side="left", padx=(0, 4))
            self._tab_buttons[name] = btn
            self._tab_frames[name] = tk.Frame(self._tab_container, bg=BG_ROOT, highlightthickness=0, bd=0)

        self.tab_stream = self._tab_frames["Stream"]
        self.tab_device = self._tab_frames["Device"]
        self.tab_logs = self._tab_frames["Logs"]

        self._build_stream_tab()
        self._build_device_tab()
        self._build_logs_tab()
        self._select_tab("Stream")

    def _select_tab(self, name: str) -> None:
        if self._active_tab == name:
            return
        for tname, frame in self._tab_frames.items():
            btn = self._tab_buttons[tname]
            if tname == name:
                frame.pack(fill="both", expand=True)
                btn._normal_bg = BTN_GHOST  # type: ignore[attr-defined]
                btn._hover_bg = BTN_GHOST_H  # type: ignore[attr-defined]
                btn.configure(bg=BTN_GHOST, fg=FG_PRIMARY, font=("Segoe UI", 9, "bold"))
            else:
                frame.pack_forget()
                btn._normal_bg = BG_CARD  # type: ignore[attr-defined]
                btn._hover_bg = BTN_GHOST  # type: ignore[attr-defined]
                btn.configure(bg=BG_CARD, fg=FG_SECONDARY, font=("Segoe UI", 9, "normal"))
        self._active_tab = name

    def _build_stream_tab(self) -> None:
        # 4 minimalistic KPI metric cards
        cards = tk.Frame(self.tab_stream, bg=BG_ROOT, highlightthickness=0, bd=0)
        cards.pack(fill="x", pady=(0, 14))
        cards.grid_columnconfigure((0, 1, 2, 3), weight=1, uniform="kpi")

        self.val_fps = self._stat_card(cards, 0, "FPS", "0.0")
        self.val_mbps = self._stat_card(cards, 1, "BITRATE", "0.0 Mbps")
        self.val_send = self._stat_card(cards, 2, "TCP SEND", "0.00 ms")
        self.val_frames = self._stat_card(cards, 3, "FRAMES / IDR", "0 / 0")

        # Hero Start / Stop action card
        hero = tk.Frame(self.tab_stream, bg=BG_CARD, highlightthickness=1, highlightbackground=BORDER, bd=0)
        hero.pack(fill="x", pady=(0, 14))

        self.btn_start = self._mk_button(
            hero,
            text="▶  Start Streaming",
            bg=ACCENT_GREEN,
            hover=ACCENT_GREEN_H,
            bold=True,
            padx=22,
            pady=10,
            command=self._on_start_stream,
        )
        self.btn_start.pack(side="left", padx=(16, 8), pady=14)

        self.btn_stop = self._mk_button(
            hero,
            text="■  Stop & Restore",
            bg=ACCENT_RED,
            hover=ACCENT_RED_H,
            padx=18,
            pady=10,
            state="disabled",
            command=self._on_stop_stream,
        )
        self.btn_stop.pack(side="left", padx=4, pady=14)

        meta = tk.Frame(hero, bg=BG_CARD, highlightthickness=0, bd=0)
        meta.pack(side="right", padx=16, pady=10)
        self.lbl_gpu_hint = tk.Label(
            meta, text="GPU: detecting...", bg=BG_CARD, fg=FG_PRIMARY, font=("Segoe UI", 9, "bold"), anchor="e"
        )
        self.lbl_gpu_hint.pack(anchor="e")
        tk.Label(
            meta, text="VIDEO0 Zero-Copy · Ctrl+Alt+S Toggle", bg=BG_CARD, fg=FG_MUTED, font=("Segoe UI", 8), anchor="e"
        ).pack(anchor="e")

        # Minimalistic settings card
        settings = tk.Frame(self.tab_stream, bg=BG_CARD, highlightthickness=1, highlightbackground=BORDER, bd=0)
        settings.pack(fill="both", expand=True)
        settings.grid_columnconfigure(1, weight=1)

        tk.Label(
            settings,
            text="CONFIGURATION",
            bg=BG_CARD,
            fg=FG_MUTED,
            font=("Segoe UI", 8, "bold"),
        ).grid(row=0, column=0, columnspan=2, sticky="w", padx=18, pady=(14, 8))

        self.var_transport_label = tk.StringVar()
        self.var_bitrate = tk.StringVar()
        self.var_output_idx = tk.StringVar()
        self.var_mode = tk.StringVar()
        self.var_auto_adb = tk.BooleanVar()
        self.var_show_hud = tk.BooleanVar()

        self._row_combo(
            settings, 1, "Connection", self.var_transport_label, list(TRANSPORT_LABELS.keys()), readonly=True
        )
        self._row_combo(settings, 2, "Bitrate", self.var_bitrate, ["8M", "12M", "16M", "20M"], readonly=False)
        self._row_combo(settings, 3, "Monitor", self.var_output_idx, ["0", "1", "2", "3"], readonly=True)
        self._row_combo(
            settings,
            4,
            "Encoder",
            self.var_mode,
            ["auto", "dxgi-nvenc", "d3d11-nvenc", "qsv-zc", "amf-d3d11"],
            readonly=True,
        )

        self._mk_check(
            settings,
            text="Auto-enable ADB session after goggles reboot (N3 fw 01.00.0900)",
            variable=self.var_auto_adb,
            bg=BG_CARD,
        ).grid(row=5, column=0, columnspan=2, sticky="w", padx=18, pady=(10, 2))

        self._mk_check(
            settings,
            text="Show live Goggles Battery % & SoC Temp HUD pill while streaming",
            variable=self.var_show_hud,
            bg=BG_CARD,
        ).grid(row=6, column=0, columnspan=2, sticky="w", padx=18, pady=(2, 6))

        footer = tk.Frame(settings, bg=BG_CARD, highlightthickness=0, bd=0)
        footer.grid(row=7, column=0, columnspan=2, sticky="ew", padx=18, pady=(10, 14))

        self._mk_button(
            footer, text="Save Settings", bg=ACCENT_BLUE, hover=ACCENT_BLUE_H, padx=16, pady=6, command=self._on_save_settings
        ).pack(side="left")
        self.btn_restore_quick = self._mk_button(
            footer, text="Restore Stock UI", bg=BTN_GHOST, hover=BTN_GHOST_H, padx=14, pady=6, command=self._on_force_restore
        )
        self.btn_restore_quick.pack(side="right")
        self._device_action_buttons.extend([self.btn_start, self.btn_restore_quick])

    def _build_device_tab(self) -> None:
        top = tk.Frame(self.tab_device, bg=BG_CARD, highlightthickness=1, highlightbackground=BORDER, bd=0)
        top.pack(fill="x", pady=(0, 10))

        self._mk_button(top, text="Refresh", bg=ACCENT_BLUE, hover=ACCENT_BLUE_H, command=self._refresh_status_async).pack(
            side="left", padx=(12, 6), pady=10
        )
        self.btn_enable_adb = self._mk_button(
            top, text="Enable ADB", bg=ACCENT_GREEN, hover=ACCENT_GREEN_H, command=self._on_enable_adb
        )
        self.btn_enable_adb.pack(side="left", padx=5, pady=10)
        self._device_action_buttons.append(self.btn_enable_adb)

        self._mk_button(top, text="Auto-Setup RNDIS", command=self._on_assign_rndis).pack(side="left", padx=5, pady=10)
        self._mk_button(top, text="Detect GPU", command=self._probe_gpu_async).pack(side="left", padx=5, pady=10)
        self._mk_button(top, text="Device Logs", command=self._on_pull_device_logs).pack(side="left", padx=5, pady=10)

        self.btn_restore_dev = self._mk_button(
            top, text="Restore Stock UI", bg=ACCENT_RED, hover=ACCENT_RED_H, command=self._on_force_restore
        )
        self.btn_restore_dev.pack(side="right", padx=12, pady=10)
        self._device_action_buttons.append(self.btn_restore_dev)

        persist_bar = tk.Frame(self.tab_device, bg=BG_CARD, highlightthickness=1, highlightbackground=BORDER, bd=0)
        persist_bar.pack(fill="x", pady=(0, 12))
        tk.Label(
            persist_bar,
            text="PERSISTENT ROOT (/cache/upgrade_test · zero /vendor writes)",
            bg=BG_CARD,
            fg=FG_SECONDARY,
            font=("Segoe UI", 8, "bold"),
        ).pack(side="left", padx=(14, 10), pady=10)
        self.btn_install_persist = self._mk_button(
            persist_bar, text="Install", bg=ACCENT_GREEN, hover=ACCENT_GREEN_H, padx=14, pady=5, command=self._on_install_persist
        )
        self.btn_install_persist.pack(side="left", padx=5, pady=8)
        self.btn_uninstall_persist = self._mk_button(
            persist_bar, text="Uninstall", bg="#5c2323", hover="#732b2b", padx=14, pady=5, command=self._on_uninstall_persist
        )
        self.btn_uninstall_persist.pack(side="left", padx=5, pady=8)
        self._device_action_buttons.extend([self.btn_install_persist, self.btn_uninstall_persist])

        self.txt_status = self._make_textbox(self.tab_device, height_lines=8, font_size=10, expand=False)
        self.txt_dev_logs = self._make_textbox(self.tab_device, height_lines=10, font_size=9, expand=True)

    def _build_logs_tab(self) -> None:
        bar = tk.Frame(self.tab_logs, bg=BG_ROOT, highlightthickness=0, bd=0)
        bar.pack(fill="x", pady=(0, 8))
        tk.Label(bar, text="LIVE SESSION LOGS", bg=BG_ROOT, fg=FG_MUTED, font=("Segoe UI", 8, "bold")).pack(
            side="left", pady=4
        )
        self._mk_button(bar, text="Clear", padx=12, pady=4, command=lambda: self.txt_logs.delete("1.0", "end")).pack(
            side="right"
        )
        self.txt_logs = self._make_textbox(self.tab_logs, height_lines=20, font_size=9, expand=True)

    # ------------------------------------------------------------ Helpers --

    def _make_textbox(self, parent: tk.Misc, *, height_lines: int, font_size: int, expand: bool) -> tk.Text:
        wrap = tk.Frame(parent, bg=BG_WELL, highlightthickness=1, highlightbackground=BORDER, bd=0)
        wrap.pack(fill="both" if expand else "x", expand=expand, pady=(0, 10))
        txt = tk.Text(
            wrap,
            height=height_lines,
            bg=BG_WELL,
            fg="#c9d1d9",
            insertbackground=FG_PRIMARY,
            selectbackground=ACCENT_BLUE,
            font=("Consolas", font_size),
            relief="flat",
            borderwidth=0,
            padx=10,
            pady=8,
            wrap="word",
        )
        sb = tk.Scrollbar(wrap, orient="vertical", command=txt.yview)
        txt.configure(yscrollcommand=sb.set)
        sb.pack(side="right", fill="y")
        txt.pack(side="left", fill="both", expand=True)
        return txt

    def _stat_card(self, parent: tk.Misc, col: int, label: str, initial: str) -> tk.Label:
        card = tk.Frame(parent, bg=BG_CARD, highlightthickness=1, highlightbackground=BORDER, bd=0)
        pad_l = 0 if col == 0 else 6
        pad_r = 0 if col == 3 else 6
        card.grid(row=0, column=col, sticky="ew", padx=(pad_l, pad_r))
        tk.Label(card, text=label, bg=BG_CARD, fg=FG_MUTED, font=("Segoe UI", 8, "bold")).pack(
            anchor="w", padx=14, pady=(10, 2)
        )
        val = tk.Label(card, text=initial, bg=BG_CARD, fg=FG_PRIMARY, font=("Segoe UI", 17, "bold"))
        val.pack(anchor="w", padx=14, pady=(0, 12))
        return val

    def _row_combo(
        self,
        parent: tk.Misc,
        row: int,
        label: str,
        var: tk.StringVar,
        values: list[str],
        *,
        readonly: bool = True,
    ) -> None:
        tk.Label(parent, text=label, bg=BG_CARD, fg=FG_SECONDARY, font=("Segoe UI", 10)).grid(
            row=row, column=0, sticky="w", padx=18, pady=7
        )
        ttk.Combobox(
            parent,
            textvariable=var,
            values=values,
            width=34,
            state="readonly" if readonly else "normal",
            style="Dark.TCombobox",
            font=("Segoe UI", 9),
        ).grid(row=row, column=1, sticky="ew", padx=18, pady=7)

    def _set_badge(self, text: str, bg: str, fg: str = "#ffffff") -> None:
        self.badge_status.configure(text=f"●  {text}", bg=bg, fg=fg)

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
        self.var_transport_label.set(
            TRANSPORT_TO_LABEL.get(cfg.transport_mode, "RNDIS USB (Fastest, 25-30 ms)")
        )
        self.var_bitrate.set(cfg.bitrate)
        self.var_output_idx.set(str(cfg.output_idx))
        self.var_mode.set(cfg.encoder_mode)
        self.var_auto_adb.set(cfg.auto_enable_adb)
        self.var_show_hud.set(cfg.show_hud)

    def _collect_cfg_from_ui(self) -> StreamConfig:
        transport = TRANSPORT_LABELS.get(self.var_transport_label.get().strip(), "rndis-tcp")
        cfg = replace(
            self.cfg,
            transport_mode=transport,  # type: ignore[arg-type]
            receiver_backend="video0",
            encoder_mode=self.var_mode.get().strip() or "auto",  # type: ignore[arg-type]
            output_idx=int(self.var_output_idx.get().strip() or "0"),
            bitrate=self.var_bitrate.get().strip() or "12M",
            auto_start_device=True,
            auto_enable_adb=self.var_auto_adb.get(),
            show_hud=self.var_show_hud.get(),
        )
        cfg.validate()
        return cfg

    # ------------------------------------------------------------ Actions --

    def _on_save_settings(self) -> None:
        try:
            self.cfg = self._collect_cfg_from_ui()
            p = save_settings(self.cfg)
            self._log(f"Saved settings to {p}")
        except Exception as exc:
            messagebox.showerror("Invalid Settings", str(exc))

    def _on_start_stream(self) -> None:
        if self._streaming:
            return
        if not self._op_lock.acquire(blocking=False):
            messagebox.showwarning("Device Busy", "Another goggles operation is currently in progress.")
            return
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception as exc:
            self._op_lock.release()
            messagebox.showerror("Invalid Settings", str(exc))
            return

        self.cfg = cfg
        save_settings(cfg)
        self._cancel_start.clear()
        self._streaming = True
        self._started_device = False
        self._set_device_ops_enabled(False)
        self.btn_stop.configure(state="normal")
        self._set_badge("STARTING...", "#9e6a03")

        def run_thread() -> None:
            dev = DeviceController(cfg, on_log=self._log)
            err_msg = ""
            try:
                ok, msg = dev.start_receiver(cancel_event=self._cancel_start)
                if not ok:
                    if not self._cancel_start.is_set():
                        err_msg = msg
                    else:
                        self._log(f"Startup cancelled: {msg}")
                    return
                self._started_device = True
                if self._cancel_start.is_set():
                    self._log("Startup cancelled right after receiver launch; restoring stock UI...")
                    return
                self._safe_after(0, lambda: self._set_badge("LIVE", ACCENT_GREEN))
                if cfg.show_hud:
                    self._hud_stop.clear()
                    self._safe_after(0, lambda idx=cfg.output_idx: self._hud.show(idx))

                    def hud_poll() -> None:
                        while not self._hud_stop.is_set() and not self._closing:
                            tel = dev.read_telemetry()
                            self._safe_after(0, lambda t=tel: self._hud.update_telemetry(t))
                            self._hud_stop.wait(3.0)

                    threading.Thread(target=hud_poll, daemon=True).start()
                worker = StreamWorker(
                    cfg,
                    on_stats=lambda s: self._stats_queue.put(s),
                    on_log=self._log,
                )
                self._stream_worker = worker
                stats = worker.run()
                self._log(f"Stream ended after {stats.frames} frames ({stats.elapsed_sec:.1f}s).")
            except Exception as exc:
                if not self._cancel_start.is_set():
                    err_msg = str(exc)
                self._log(f"Stream error: {exc}")
            finally:
                self._hud_stop.set()
                self._safe_after(0, self._hud.hide)
                self._stream_worker = None
                if self._started_device:
                    dev.restore_stock_ui()
                    self._started_device = False
                self._streaming = False
                self._op_lock.release()
                self._safe_after(0, lambda: self._on_stream_finished(err_msg))

        self._stream_thread = threading.Thread(target=run_thread, daemon=True)
        self._stream_thread.start()

    def _on_stream_finished(self, err_msg: str) -> None:
        self._set_device_ops_enabled(True)
        self.btn_stop.configure(state="disabled")
        self._set_badge("IDLE", BTN_GHOST, FG_SECONDARY)
        if err_msg:
            messagebox.showerror("Stream Error", err_msg)

    def _on_stop_stream(self) -> None:
        self._log("Stop requested by user...")
        self._cancel_start.set()
        if self._stream_worker:
            self._stream_worker.stop()

    def _run_serialized_device_op(self, badge: str, fn) -> None:
        if not self._op_lock.acquire(blocking=False):
            messagebox.showwarning("Device Busy", "Wait for the current stream or device operation to finish.")
            return
        self._set_device_ops_enabled(False)
        self._set_badge(badge, "#9e6a03")

        def wrapper() -> None:
            try:
                fn()
            except Exception as exc:
                self._log(f"Device operation error: {exc}")
                self._safe_after(0, lambda e=str(exc): messagebox.showerror("Device Operation Error", e))
            finally:
                self._op_lock.release()
                self._safe_after(0, lambda: self._set_device_ops_enabled(True))
                self._safe_after(0, lambda: self._set_badge("IDLE", BTN_GHOST, FG_SECONDARY))

        threading.Thread(target=wrapper, daemon=True).start()

    def _on_force_restore(self) -> None:
        self._cancel_start.set()
        if self._stream_worker:
            self._stream_worker.stop()
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception as exc:
            messagebox.showerror("Invalid Settings", str(exc))
            return

        def work() -> None:
            ok, msg = DeviceController(cfg, on_log=self._log).restore_stock_ui()
            self._log(f"Restore result: {ok} ({msg})")
            self._safe_after(0, self._refresh_status_async)

        self._run_serialized_device_op("RESTORING...", work)

    def _on_install_persist(self) -> None:
        if not messagebox.askyesno(
            "Install Persistent Root",
            "Install self-rearming boot persistence into /cache/upgrade_test/persist.sh?\n\n"
            "- Enables root ADB automatically after every cold reboot (no PC trigger needed)\n"
            "- Runs optional /data/dji/on_boot.sh for standalone mods\n"
            "- Zero /vendor or /system writes, zero devmem, instant 1-click uninstall",
        ):
            return
        cfg = self.cfg

        def work() -> None:
            ok, msg = DeviceController(cfg, on_log=self._log).install_persistent_root()
            if ok:
                self._safe_after(0, lambda m=msg: messagebox.showinfo("Persistent Root Installed", m))
            else:
                self._safe_after(0, lambda m=msg: messagebox.showwarning("Persistent Root", m))
            self._safe_after(0, self._refresh_status_async)

        self._run_serialized_device_op("INSTALLING...", work)

    def _on_uninstall_persist(self) -> None:
        if not messagebox.askyesno(
            "Uninstall Persistent Root",
            "Remove /cache/upgrade_test/persist.sh and trigger files?\n"
            "Your goggles will boot 100% stock on the next reboot.",
        ):
            return
        cfg = self.cfg

        def work() -> None:
            ok, msg = DeviceController(cfg, on_log=self._log).uninstall_persistent_root()
            if ok:
                self._safe_after(0, lambda m=msg: messagebox.showinfo("Persistent Root Removed", m))
            else:
                self._safe_after(0, lambda m=msg: messagebox.showwarning("Persistent Root", m))
            self._safe_after(0, self._refresh_status_async)

        self._run_serialized_device_op("REMOVING...", work)

    def _on_enable_adb(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception as exc:
            messagebox.showerror("Invalid Settings", str(exc))
            return

        def work() -> None:
            ok, msg = DeviceController(cfg, on_log=self._log).enable_adb_session()
            self._log(f"Enable ADB Session: {ok} ({msg})")
            if ok:
                self._safe_after(0, lambda m=msg: messagebox.showinfo("Enable ADB Session", m))
            else:
                self._safe_after(0, lambda m=msg: messagebox.showwarning("Enable ADB Session", m))
            self._safe_after(0, self._refresh_status_async)

        self._run_serialized_device_op("ENABLING ADB...", work)

    def _probe_gpu_async(self) -> None:
        if self._streaming:
            return
        ff = self.cfg.ffmpeg_path

        def work() -> None:
            if self._streaming:
                return
            res = detect_best_encoder(ff)
            self._log(f"GPU Encoder Probe: {res.summary()}")
            for k, v in res.details.items():
                self._log(f"  encoder {k}: {v}")
            self._safe_after(0, lambda s=f"GPU: {res.selected_mode}": self.lbl_gpu_hint.configure(text=s))

        threading.Thread(target=work, daemon=True).start()

    def _refresh_status_async(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception:
            cfg = self.cfg

        def work() -> None:
            dev = DeviceController(cfg)
            st = dev.query_status()
            persist_str = "unknown"
            if st.adb_ok:
                _, persist_str = dev.check_persistent_root()
            text = self._format_status(st, cfg, persist_str)
            self._safe_after(0, lambda t=text: self._set_textbox(self.txt_status, t))

        threading.Thread(target=work, daemon=True).start()

    @staticmethod
    def _format_status(st: DeviceStatus, cfg: StreamConfig, persist_str: str = "unknown") -> str:
        bat = f"{st.battery_percent}%" if st.battery_percent is not None else "unknown (check goggle OSD)"
        lines = [
            f"ADB Connected       : {'YES' if st.adb_ok else 'NO'}",
            f"RNDIS ({cfg.host}) : {'PING OK' if st.rndis_ok else 'UNREACHABLE (use Auto-Setup RNDIS or USB Plug-and-Play)'}",
            f"Stock Goggle UI     : {'RUNNING' if st.stock_ui_up else 'STOPPED'} "
            f"(prop={st.glasses_service_prop or '?'}, svc={st.init_svc_state or '?'}, 0x1c00={st.mailbox_0x1c00})",
            f"Port {cfg.port} LISTEN    : {'YES' if st.port_5572_listening else 'NO'}",
            f"Goggles Battery     : {bat}",
            f"Persistent Root     : {persist_str}",
            f"Receiver Backend    : VIDEO0 Zero-Copy (zero /vendor writes)",
        ]
        if st.error:
            lines.append(f"Error               : {st.error}")
        return "\n".join(lines)

    def _on_assign_rndis(self) -> None:
        cfg = self.cfg

        def work() -> None:
            ok, msg = DeviceController(cfg, on_log=self._log).assign_windows_rndis_ip()
            if ok:
                self._safe_after(0, lambda m=msg: messagebox.showinfo("RNDIS IP", m))
                self._safe_after(0, self._refresh_status_async)
            else:
                self._safe_after(0, lambda m=msg: messagebox.showwarning("RNDIS IP", m))

        self._run_serialized_device_op("SETTING RNDIS...", work)

    def _on_pull_device_logs(self) -> None:
        cfg = self.cfg

        def work() -> None:
            v0_log, pc_log = DeviceController(cfg).read_device_logs()
            combined = f"=== v0.log (VIDEO0 receiver) ===\n{v0_log}\n\n=== pc-display.log ===\n{pc_log}"
            self._safe_after(0, lambda c=combined: self._set_textbox(self.txt_dev_logs, c))

        threading.Thread(target=work, daemon=True).start()

    @staticmethod
    def _set_textbox(widget: tk.Text, text: str) -> None:
        widget.delete("1.0", "end")
        widget.insert("1.0", text)

    def _on_close(self) -> None:
        self._closing = True
        self._cancel_start.set()
        self._hud_stop.set()
        self._hud.hide()
        if self._hotkey_registered and sys.platform == "win32":
            try:
                ctypes.windll.user32.UnregisterHotKey(None, 0x4E33)
            except Exception:
                pass
            self._hotkey_registered = False
        if self._stream_worker:
            self._stream_worker.stop()
        if self._stream_thread and self._stream_thread.is_alive():
            try:
                self.title(f"{__app_name__} — Restoring goggles UI...")
                self.update_idletasks()
            except tk.TclError:
                pass
            # Allow full restore_stock_ui() (30s timeout + 4s stability) to finish cleanly
            self._stream_thread.join(timeout=38.0)
        self.destroy()


def launch_gui() -> int:
    app = OpenN3DisplayApp()
    app.mainloop()
    return 0
