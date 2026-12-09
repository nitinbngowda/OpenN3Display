"""Streamlined native dark desktop GUI for OpenN3Display (zero-jitter Win32 resize).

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
from .streamer import StreamStats, StreamWorker

TRANSPORT_LABELS: dict[str, str] = {
    "RNDIS USB (Fastest, 25-30 ms)": "rndis-tcp",
    "USB Plug-and-Play (No IP Setup)": "usb-adb",
}
TRANSPORT_TO_LABEL: dict[str, str] = {v: k for k, v in TRANSPORT_LABELS.items()}


class OpenN3DisplayApp(tk.Tk):
    def __init__(self) -> None:
        super().__init__()
        self.title(f"{__app_name__} v{__version__} — DJI Goggles N3 Display Streamer")
        self.geometry("880x620")
        self.minsize(780, 540)
        self.configure(bg="#12151a")
        self._apply_dark_theme()

        self.cfg = load_settings()
        # GUI always uses the safe zero-/vendor-write VIDEO0 zero-copy receiver
        self.cfg.receiver_backend = "video0"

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
            text="DJI Goggles N3 · 25-30 ms Zero-Copy VIDEO0 · Ctrl+Alt+S Toggle",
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

        for name in ("Stream", "Device & Setup", "Logs"):
            btn = self._mk_button(
                tab_bar,
                text=name,
                bg="#232834",
                hover="#2f3747",
                padx=16,
                pady=6,
                command=lambda n=name: self._select_tab(n),
            )
            btn.pack(side="left", padx=(0, 6))
            self._tab_buttons[name] = btn
            self._tab_frames[name] = tk.Frame(self._tab_container, bg=bg_tab, highlightthickness=0, bd=0)

        self.tab_stream = self._tab_frames["Stream"]
        self.tab_device = self._tab_frames["Device & Setup"]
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
        cards.pack(fill="x", padx=12, pady=(12, 10))
        cards.grid_columnconfigure((0, 1, 2, 3), weight=1)

        self.val_fps = self._stat_card(cards, 0, "FPS", "0.0")
        self.val_mbps = self._stat_card(cards, 1, "Bitrate", "0.0 Mbps")
        self.val_send = self._stat_card(cards, 2, "TCP Send", "0.00 ms")
        self.val_frames = self._stat_card(cards, 3, "Frames / IDRs", "0 / 0")

        # Main Start / Stop action bar
        actions = tk.Frame(self.tab_stream, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        actions.pack(fill="x", padx=12, pady=(0, 12))

        self.btn_start = self._mk_button(
            actions,
            text="Start Streaming",
            bg="#1f7a4c",
            hover="#17613b",
            bold=True,
            padx=22,
            pady=9,
            command=self._on_start_stream,
        )
        self.btn_start.pack(side="left", padx=(14, 8), pady=12)

        self.btn_stop = self._mk_button(
            actions,
            text="Stop & Restore UI",
            bg="#b33939",
            hover="#8f2929",
            padx=18,
            pady=9,
            state="disabled",
            command=self._on_stop_stream,
        )
        self.btn_stop.pack(side="left", padx=4, pady=12)

        self.lbl_gpu_hint = tk.Label(
            actions,
            text="Detecting GPU...",
            bg=panel_bg,
            fg="#9aa4b2",
            font=("Segoe UI", 9),
        )
        self.lbl_gpu_hint.pack(side="right", padx=16, pady=12)

        # Focused settings card (no legacy OMX or /vendor clutter)
        settings = tk.Frame(self.tab_stream, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        settings.pack(fill="both", expand=True, padx=12, pady=(0, 12))
        settings.grid_columnconfigure(1, weight=1)

        tk.Label(
            settings,
            text="Stream Settings (Zero /vendor Writes)",
            bg=panel_bg,
            fg="#f0f4f8",
            font=("Segoe UI", 11, "bold"),
        ).grid(row=0, column=0, columnspan=2, sticky="w", padx=16, pady=(14, 10))

        self.var_transport_label = tk.StringVar()
        self.var_bitrate = tk.StringVar()
        self.var_output_idx = tk.StringVar()
        self.var_mode = tk.StringVar()
        self.var_auto_adb = tk.BooleanVar()

        self._row_combo(
            settings,
            1,
            "Connection Mode",
            self.var_transport_label,
            list(TRANSPORT_LABELS.keys()),
            bg=panel_bg,
            readonly=True,
        )
        self._row_combo(
            settings,
            2,
            "Quality (Bitrate)",
            self.var_bitrate,
            ["8M", "12M", "16M", "20M"],
            bg=panel_bg,
            readonly=False,
        )
        self._row_combo(
            settings,
            3,
            "Monitor Index",
            self.var_output_idx,
            ["0", "1", "2", "3"],
            bg=panel_bg,
            readonly=True,
        )
        self._row_combo(
            settings,
            4,
            "GPU Encoder",
            self.var_mode,
            ["auto", "dxgi-nvenc", "d3d11-nvenc", "qsv-zc", "amf-d3d11"],
            bg=panel_bg,
            readonly=True,
        )

        self._mk_check(
            settings,
            text="Auto-enable ADB session after goggles reboot (N3 fw 01.00.0900)",
            variable=self.var_auto_adb,
            bg=panel_bg,
        ).grid(row=5, column=0, columnspan=2, sticky="w", padx=16, pady=(12, 8))

        footer = tk.Frame(settings, bg=panel_bg, highlightthickness=0, bd=0)
        footer.grid(row=6, column=0, columnspan=2, sticky="ew", padx=16, pady=(14, 14))

        self._mk_button(footer, text="Save Settings", padx=16, pady=6, command=self._on_save_settings).pack(
            side="left"
        )
        self.btn_restore_quick = self._mk_button(
            footer,
            text="Force Restore Stock UI",
            bg="#495264",
            hover="#394150",
            padx=14,
            pady=6,
            command=self._on_force_restore,
        )
        self.btn_restore_quick.pack(side="right")
        self._device_action_buttons.extend([self.btn_start, self.btn_restore_quick])

    def _build_device_tab(self) -> None:
        panel_bg = "#232833"
        top = tk.Frame(self.tab_device, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        top.pack(fill="x", padx=10, pady=10)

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
            text="Auto-Setup RNDIS IP",
            bg="#3a506b",
            hover="#2e4057",
            command=self._on_assign_rndis,
        ).pack(side="left", padx=6, pady=10)

        self._mk_button(
            top,
            text="Detect GPU",
            bg="#3a506b",
            hover="#2e4057",
            command=self._probe_gpu_async,
        ).pack(side="left", padx=6, pady=10)

        self._mk_button(
            top,
            text="Pull Device Logs",
            bg="#3a506b",
            hover="#2e4057",
            command=self._on_pull_device_logs,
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

        persist_bar = tk.Frame(self.tab_device, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        persist_bar.pack(fill="x", padx=10, pady=(0, 10))
        tk.Label(
            persist_bar,
            text="Untethered Boot Persistence (/cache/upgrade_test, zero /vendor writes):",
            bg=panel_bg,
            fg="#dce4ee",
            font=("Segoe UI", 9, "bold"),
        ).pack(side="left", padx=(12, 8), pady=8)
        self.btn_install_persist = self._mk_button(
            persist_bar,
            text="Install Persistent Root",
            bg="#1f7a4c",
            hover="#17613b",
            command=self._on_install_persist,
        )
        self.btn_install_persist.pack(side="left", padx=6, pady=8)
        self.btn_uninstall_persist = self._mk_button(
            persist_bar,
            text="Uninstall Persistent Root",
            bg="#6b3a3a",
            hover="#572e2e",
            command=self._on_uninstall_persist,
        )
        self.btn_uninstall_persist.pack(side="left", padx=6, pady=8)
        self._device_action_buttons.extend([self.btn_install_persist, self.btn_uninstall_persist])

        self.txt_status = self._make_textbox(self.tab_device, height_lines=9, font_size=10, expand=False)
        self.txt_dev_logs = self._make_textbox(self.tab_device, height_lines=12, font_size=9, expand=True)

    def _build_logs_tab(self) -> None:
        panel_bg = "#232833"
        bar = tk.Frame(self.tab_logs, bg=panel_bg, highlightthickness=1, highlightbackground="#2e3544", bd=0)
        bar.pack(fill="x", padx=10, pady=10)
        self._mk_button(
            bar, text="Clear Logs", command=lambda: self.txt_logs.delete("1.0", "end")
        ).pack(side="right", padx=10, pady=8)
        self.txt_logs = self._make_textbox(self.tab_logs, height_lines=20, font_size=9, expand=True)

    # ------------------------------------------------------------ Helpers --

    def _make_textbox(self, parent: tk.Misc, *, height_lines: int, font_size: int, expand: bool) -> tk.Text:
        wrap = tk.Frame(parent, bg="#14171d", highlightthickness=1, highlightbackground="#2e3544", bd=0)
        wrap.pack(fill="both" if expand else "x", expand=expand, padx=10, pady=(0, 10))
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

    def _row_combo(
        self,
        parent: tk.Misc,
        row: int,
        label: str,
        var: tk.StringVar,
        values: list[str],
        *,
        bg: str,
        readonly: bool = True,
    ) -> None:
        tk.Label(parent, text=label, bg=bg, fg="#dce4ee", font=("Segoe UI", 10)).grid(
            row=row, column=0, sticky="w", padx=16, pady=7
        )
        ttk.Combobox(
            parent,
            textvariable=var,
            values=values,
            width=34,
            state="readonly" if readonly else "normal",
            style="Dark.TCombobox",
            font=("Segoe UI", 9),
        ).grid(row=row, column=1, sticky="ew", padx=16, pady=7)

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
        self._streaming = True
        self._started_device = False
        self._set_device_ops_enabled(False)
        self.btn_stop.configure(state="normal")
        self.badge_status.configure(text="STARTING...", bg="#b07d2b")

        def run_thread() -> None:
            dev = DeviceController(cfg, on_log=self._log)
            err_msg = ""
            try:
                ok, msg = dev.start_receiver()
                if not ok:
                    err_msg = msg
                    return
                self._started_device = True
                self._safe_after(0, lambda: self.badge_status.configure(text="STREAMING", bg="#1f7a4c"))
                worker = StreamWorker(
                    cfg,
                    on_stats=lambda s: self._stats_queue.put(s),
                    on_log=self._log,
                )
                self._stream_worker = worker
                stats = worker.run()
                self._log(f"Stream ended after {stats.frames} frames ({stats.elapsed_sec:.1f}s).")
            except Exception as exc:
                err_msg = str(exc)
                self._log(f"Stream error: {exc}")
            finally:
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
        self.badge_status.configure(text="IDLE", bg="#2a3140")
        if err_msg:
            messagebox.showerror("Stream Error", err_msg)

    def _on_stop_stream(self) -> None:
        self._log("Stop requested by user...")
        if self._stream_worker:
            self._stream_worker.stop()

    def _run_serialized_device_op(self, badge: str, fn) -> None:
        if not self._op_lock.acquire(blocking=False):
            messagebox.showwarning("Device Busy", "Wait for the current stream or device operation to finish.")
            return
        self._set_device_ops_enabled(False)
        self.badge_status.configure(text=badge, bg="#b07d2b")

        def wrapper() -> None:
            try:
                fn()
            except Exception as exc:
                self._log(f"Device operation error: {exc}")
                self._safe_after(0, lambda e=str(exc): messagebox.showerror("Device Operation Error", e))
            finally:
                self._op_lock.release()
                self._safe_after(0, lambda: self._set_device_ops_enabled(True))
                self._safe_after(
                    0,
                    lambda: self.badge_status.configure(text="IDLE", bg="#2a3140"),
                )

        threading.Thread(target=wrapper, daemon=True).start()

    def _on_force_restore(self) -> None:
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

        self._run_serialized_device_op("RESTORING UI...", work)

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

        self._run_serialized_device_op("INSTALLING PERSIST...", work)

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

        self._run_serialized_device_op("REMOVING PERSIST...", work)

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
        ff = self.cfg.ffmpeg_path

        def work() -> None:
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
            f"RNDIS ({cfg.host}) : {'PING OK' if st.rndis_ok else 'UNREACHABLE (use Auto-Setup RNDIS IP or USB Plug-and-Play)'}",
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
