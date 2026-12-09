"""CustomTkinter dark desktop GUI for OpenN3Display."""

from __future__ import annotations

from datetime import datetime
import queue
import threading
import tkinter as tk
from tkinter import filedialog, messagebox
import customtkinter as ctk

from . import __app_name__, __version__
from .config import PRESETS, OmxConfig, StreamConfig, load_settings, save_settings
from .device import DeviceController, DeviceStatus
from .mod_manager import ModManager
from .paths import find_adb, find_ffmpeg
from .streamer import StreamStats, StreamWorker


class OpenN3DisplayApp(ctk.CTk):
    def __init__(self) -> None:
        super().__init__()
        ctk.set_appearance_mode("dark")
        ctk.set_default_color_theme("blue")

        self.title(f"{__app_name__} v{__version__} — Low-Latency DJI Goggles N3 Streamer")
        self.geometry("1020x740")
        self.minsize(920, 660)

        self.cfg = load_settings()
        self._log_queue: queue.Queue[str] = queue.Queue()
        self._stats_queue: queue.Queue[StreamStats] = queue.Queue()
        self._stream_worker: StreamWorker | None = None
        self._stream_thread: threading.Thread | None = None
        self._op_lock = threading.Lock()
        self._streaming = False
        self._started_device = False
        self._closing = False
        self._device_action_buttons: list[ctk.CTkButton] = []

        self._build_ui()
        self._apply_cfg_to_ui(self.cfg)
        self.protocol("WM_DELETE_WINDOW", self._on_close)
        self._safe_after(100, self._drain_queues)
        self._safe_after(400, self._refresh_status_async)
        self._safe_after(450, self._refresh_setup_async)

    # ------------------------------------------------------------------ UI --

    def _build_ui(self) -> None:
        # Top header bar
        header = ctk.CTkFrame(self, corner_radius=0, fg_color=("#1a1d24", "#15181e"))
        header.pack(fill="x", padx=0, pady=0)

        title_lbl = ctk.CTkLabel(
            header,
            text=f"{__app_name__}",
            font=ctk.CTkFont(size=22, weight="bold"),
        )
        title_lbl.pack(side="left", padx=18, pady=12)

        sub_lbl = ctk.CTkLabel(
            header,
            text="Windows Desktop -> DJI Goggles N3 (38-52 ms Verified)",
            font=ctk.CTkFont(size=12),
            text_color="#9aa4b2",
        )
        sub_lbl.pack(side="left", padx=(0, 12), pady=12)

        self.badge_status = ctk.CTkLabel(
            header,
            text="IDLE",
            font=ctk.CTkFont(size=12, weight="bold"),
            fg_color="#2a3140",
            corner_radius=6,
            padx=12,
            pady=4,
        )
        self.badge_status.pack(side="right", padx=18, pady=12)

        # Tabs
        self.tabs = ctk.CTkTabview(self, anchor="nw")
        self.tabs.pack(fill="both", expand=True, padx=14, pady=(10, 14))

        self.tab_setup = self.tabs.add("Guided Setup")
        self.tab_stream = self.tabs.add("Stream Control")
        self.tab_device = self.tabs.add("Device & Diagnostics")
        self.tab_mod = self.tabs.add("Mod Manager (/vendor)")
        self.tab_logs = self.tabs.add("Live Logs")

        self._build_setup_tab()
        self._build_stream_tab()
        self._build_device_tab()
        self._build_mod_tab()
        self._build_logs_tab()

    def _build_setup_tab(self) -> None:
        hdr = ctk.CTkFrame(self.tab_setup)
        hdr.pack(fill="x", padx=8, pady=8)
        ctk.CTkLabel(
            hdr,
            text="End-to-End Readiness Checklist",
            font=ctk.CTkFont(size=15, weight="bold"),
        ).pack(side="left", padx=12, pady=10)
        ctk.CTkButton(hdr, text="Recheck All", width=120, command=self._refresh_setup_async).pack(
            side="right", padx=12, pady=10
        )

        self._setup_rows: dict[str, tuple[ctk.CTkLabel, ctk.CTkLabel]] = {}
        container = ctk.CTkFrame(self.tab_setup, fg_color="transparent")
        container.pack(fill="both", expand=True, padx=8, pady=4)

        self._add_setup_row(
            container,
            "usb",
            "1. Goggles USB Connection (2CA3:0020)",
            "Plug in powered-on DJI Goggles N3 via USB data cable.",
            btn_text=None,
            btn_cmd=None,
        )
        self._add_setup_row(
            container,
            "adb",
            "2. ADB Session Active",
            "Requires N3 session ADB enabled via OpenDJI prerequisite.",
            btn_text="Refresh",
            btn_cmd=self._refresh_setup_async,
        )
        self._add_setup_row(
            container,
            "rndis",
            "3. Direct USB RNDIS Link (192.168.60.1 -> 192.168.60.2)",
            "Auto-detects Windows Remote NDIS adapter and assigns static IP via UAC.",
            btn_text="Configure RNDIS IP (UAC)",
            btn_cmd=self._on_assign_rndis,
        )
        self._add_setup_row(
            container,
            "ffmpeg",
            "4. FFmpeg & NVIDIA NVENC Encoder",
            "Auto-detects FFmpeg (winget install Gyan.FFmpeg) and verifies h264_nvenc.",
            btn_text="Browse FFmpeg",
            btn_cmd=lambda: self.tabs.set("Device & Diagnostics"),
        )
        self._add_setup_row(
            container,
            "mod",
            "5. Low-Latency Receiver Mod (/vendor/mod_pc_display_exp.so)",
            "Verified 38-52 ms OMX tunnel & timestamp mod (leaves stock mods intact).",
            btn_text="Open Mod Manager",
            btn_cmd=lambda: self.tabs.set("Mod Manager (/vendor)"),
        )

        footer = ctk.CTkFrame(self.tab_setup)
        footer.pack(fill="x", padx=8, pady=(6, 8))
        ctk.CTkButton(
            footer,
            text="Ready -> Go to Stream Control",
            fg_color="#1f7a4c",
            hover_color="#17613b",
            height=38,
            font=ctk.CTkFont(weight="bold"),
            command=lambda: self.tabs.set("Stream Control"),
        ).pack(side="right", padx=12, pady=10)

    def _add_setup_row(self, parent, key: str, title: str, subtitle: str, btn_text: str | None, btn_cmd) -> None:
        row = ctk.CTkFrame(parent)
        row.pack(fill="x", pady=5)

        badge = ctk.CTkLabel(
            row,
            text="CHECKING",
            width=96,
            font=ctk.CTkFont(size=11, weight="bold"),
            fg_color="#2a3140",
            corner_radius=6,
            padx=8,
            pady=4,
        )
        badge.pack(side="left", padx=12, pady=12)

        info = ctk.CTkFrame(row, fg_color="transparent")
        info.pack(side="left", fill="x", expand=True, padx=4, pady=8)
        ctk.CTkLabel(info, text=title, font=ctk.CTkFont(size=13, weight="bold")).pack(anchor="w")
        detail = ctk.CTkLabel(info, text=subtitle, font=ctk.CTkFont(size=11), text_color="#9aa4b2")
        detail.pack(anchor="w")

        if btn_text and btn_cmd:
            ctk.CTkButton(row, text=btn_text, width=175, command=btn_cmd).pack(side="right", padx=12, pady=10)

        self._setup_rows[key] = (badge, detail)

    def _set_setup_badge(self, key: str, ok: bool, status_text: str, detail_text: str) -> None:
        pair = self._setup_rows.get(key)
        if not pair:
            return
        badge, detail = pair
        badge.configure(text=status_text, fg_color="#1f7a4c" if ok else "#8f2929")
        detail.configure(text=detail_text)

    def _refresh_setup_async(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception:
            cfg = self.cfg

        def work() -> None:
            dev = DeviceController(cfg)
            usb_ok = dev.detect_usb_goggles()
            st = dev.query_status()
            adapter = dev.find_rndis_adapter_name()
            ff_ok, nvenc_ok, ff_info = dev.check_ffmpeg_nvenc()
            from .mod_manager import file_md5
            from .paths import bundled_mod_so

            local_so = bundled_mod_so()
            local_md5 = file_md5(local_so) if local_so.is_file() else ""
            mod_ok = bool(st.exp_mod_md5)
            mod_match = bool(mod_ok and local_md5 and st.exp_mod_md5 == local_md5)

            def update_ui() -> None:
                self._set_setup_badge(
                    "usb",
                    usb_ok,
                    "CONNECTED" if usb_ok else "NOT FOUND",
                    "DJI Goggles N3 (2CA3:0020) detected on USB." if usb_ok else "Connect powered-on N3 goggles via USB cable.",
                )
                self._set_setup_badge(
                    "adb",
                    st.adb_ok,
                    "ONLINE" if st.adb_ok else "OFFLINE",
                    f"Stock UI={'UP' if st.stock_ui_up else 'DOWN'} | Battery={st.battery_percent}%"
                    if st.adb_ok and st.battery_percent is not None
                    else ("ADB connected." if st.adb_ok else "Enable session ADB on the N3 via OpenDJI, then click Refresh."),
                )
                self._set_setup_badge(
                    "rndis",
                    st.rndis_ok,
                    "PING OK" if st.rndis_ok else "NEEDS IP",
                    f"Adapter: {adapter or 'not found'} | {cfg.host} reachable."
                    if st.rndis_ok
                    else f"Detected adapter: {adapter or 'none'} — click Configure RNDIS IP (UAC).",
                )
                self._set_setup_badge(
                    "ffmpeg",
                    ff_ok and nvenc_ok,
                    "NVENC OK" if (ff_ok and nvenc_ok) else ("NO NVENC" if ff_ok else "MISSING"),
                    ff_info if ff_ok else f"FFmpeg not found ({ff_info}). Install via: winget install Gyan.FFmpeg",
                )
                self._set_setup_badge(
                    "mod",
                    mod_ok,
                    "MATCHES" if mod_match else ("INSTALLED" if mod_ok else "NOT INSTALLED"),
                    f"/vendor/mod_pc_display_exp.so md5={st.exp_mod_md5}"
                    if mod_ok
                    else "Optional but recommended for 38-52 ms — install via Mod Manager tab.",
                )

            self._safe_after(0, update_ui)

        threading.Thread(target=work, daemon=True).start()

    def _build_stream_tab(self) -> None:
        # Telemetry cards row
        cards = ctk.CTkFrame(self.tab_stream, fg_color="transparent")
        cards.pack(fill="x", padx=8, pady=(6, 10))
        cards.grid_columnconfigure((0, 1, 2, 3), weight=1)

        self.val_fps = self._stat_card(cards, 0, "FPS", "0.0")
        self.val_mbps = self._stat_card(cards, 1, "Bitrate", "0.0 Mbps")
        self.val_send = self._stat_card(cards, 2, "TCP Send", "0.00 ms")
        self.val_frames = self._stat_card(cards, 3, "Frames / IDRs", "0 / 0")

        # Action bar
        actions = ctk.CTkFrame(self.tab_stream)
        actions.pack(fill="x", padx=8, pady=(0, 10))

        ctk.CTkLabel(actions, text="Preset:", font=ctk.CTkFont(weight="bold")).pack(side="left", padx=(12, 6), pady=10)
        self.cmb_preset = ctk.CTkComboBox(
            actions,
            values=list(PRESETS.keys()),
            width=310,
            command=self._on_preset_selected,
        )
        self.cmb_preset.set(list(PRESETS.keys())[0])
        self.cmb_preset.pack(side="left", padx=4, pady=10)

        self.btn_stop = ctk.CTkButton(
            actions,
            text="Stop & Restore UI",
            fg_color="#b33939",
            hover_color="#8f2929",
            width=155,
            height=36,
            state="disabled",
            command=self._on_stop_stream,
        )
        self.btn_stop.pack(side="right", padx=(6, 12), pady=10)

        self.btn_start = ctk.CTkButton(
            actions,
            text="Start Streaming",
            fg_color="#1f7a4c",
            hover_color="#17613b",
            width=165,
            height=36,
            font=ctk.CTkFont(weight="bold"),
            command=self._on_start_stream,
        )
        self.btn_start.pack(side="right", padx=6, pady=10)

        # Two-column settings
        body = ctk.CTkFrame(self.tab_stream, fg_color="transparent")
        body.pack(fill="both", expand=True, padx=8, pady=0)
        body.grid_columnconfigure((0, 1), weight=1)
        body.grid_rowconfigure(0, weight=1)

        left = ctk.CTkFrame(body)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, 6), pady=4)
        right = ctk.CTkFrame(body)
        right.grid(row=0, column=1, sticky="nsew", padx=(6, 0), pady=4)

        ctk.CTkLabel(left, text="Host Capture & Encoder", font=ctk.CTkFont(size=14, weight="bold")).grid(
            row=0, column=0, columnspan=2, sticky="w", padx=14, pady=(12, 8)
        )
        left.grid_columnconfigure(1, weight=1)

        self.var_host = tk.StringVar()
        self.var_port = tk.StringVar()
        self.var_mode = tk.StringVar()
        self.var_fps = tk.StringVar()
        self.var_bitrate = tk.StringVar()
        self.var_bufsize = tk.StringVar()
        self.var_gop = tk.StringVar()
        self.var_duration = tk.StringVar()
        self.var_dup = tk.BooleanVar()
        self.var_auto_dev = tk.BooleanVar()

        self._row_entry(left, 1, "Goggles RNDIS IP", self.var_host)
        self._row_entry(left, 2, "TCP Port", self.var_port)
        self._row_combo(left, 3, "Encoder Pipeline", self.var_mode, ["d3d11-nvenc", "nvenc-cpu", "qsv-zc", "testsrc2"])
        self._row_combo(left, 4, "Capture FPS", self.var_fps, ["60", "90", "120"])
        self._row_combo(left, 5, "Bitrate (CBR)", self.var_bitrate, ["6M", "8M", "10M", "12M", "16M", "20M"])
        self._row_combo(left, 6, "VBV Bufsize", self.var_bufsize, ["300K", "400K", "600K", "800K"])
        self._row_entry(left, 7, "Keyframe GOP (frames)", self.var_gop)
        self._row_entry(left, 8, "Duration sec (0=infinite)", self.var_duration)

        ctk.CTkCheckBox(left, text="Duplicate static frames (steady 60fps)", variable=self.var_dup).grid(
            row=9, column=0, columnspan=2, sticky="w", padx=14, pady=(8, 4)
        )
        ctk.CTkCheckBox(left, text="Auto-launch receiver & restore stock UI", variable=self.var_auto_dev).grid(
            row=10, column=0, columnspan=2, sticky="w", padx=14, pady=(4, 12)
        )

        # Right: Goggles OMX settings
        ctk.CTkLabel(right, text="Goggles OMX Receiver Tuning", font=ctk.CTkFont(size=14, weight="bold")).grid(
            row=0, column=0, columnspan=2, sticky="w", padx=14, pady=(12, 8)
        )
        right.grid_columnconfigure(1, weight=1)

        self.var_use_exp = tk.BooleanVar()
        self.var_reorder = tk.BooleanVar()
        self.var_nodelay = tk.BooleanVar()
        self.var_skip_sub = tk.BooleanVar()
        self.var_in_buf = tk.StringVar()
        self.var_main_buf = tk.StringVar()
        self.var_ts_mode = tk.StringVar()

        ctk.CTkCheckBox(right, text="Use experimental mod (/vendor/mod_pc_display_exp.so)", variable=self.var_use_exp).grid(
            row=1, column=0, columnspan=2, sticky="w", padx=14, pady=4
        )
        ctk.CTkCheckBox(right, text="Disable VC8000D frame reorder (0x7f000036)", variable=self.var_reorder).grid(
            row=2, column=0, columnspan=2, sticky="w", padx=14, pady=4
        )
        ctk.CTkCheckBox(right, text="Device socket TCP_NODELAY", variable=self.var_nodelay).grid(
            row=3, column=0, columnspan=2, sticky="w", padx=14, pady=4
        )
        ctk.CTkCheckBox(right, text="Skip per-frame sub-layer memset (ODJI_PC_SKIP_SUB)", variable=self.var_skip_sub).grid(
            row=4, column=0, columnspan=2, sticky="w", padx=14, pady=4
        )
        self._row_combo(right, 5, "Decoder In Buffers (min 3)", self.var_in_buf, ["3", "4", "6", "8", "16"])
        self._row_combo(right, 6, "Tunnel Main Buffers (min 3)", self.var_main_buf, ["3", "4", "5", "7"])
        self._row_combo(right, 7, "Timestamp Mode", self.var_ts_mode, ["real", "zero", "synthetic"])

        btn_save = ctk.CTkButton(right, text="Save Settings", width=130, command=self._on_save_settings)
        btn_save.grid(row=9, column=0, sticky="w", padx=14, pady=(18, 12))

        self.btn_restore_quick = ctk.CTkButton(
            right,
            text="Force Restore Stock UI",
            fg_color="#495264",
            hover_color="#394150",
            command=self._on_force_restore,
        )
        self.btn_restore_quick.grid(row=9, column=1, sticky="e", padx=14, pady=(18, 12))
        self._device_action_buttons.extend([self.btn_start, self.btn_restore_quick])

    def _build_device_tab(self) -> None:
        top = ctk.CTkFrame(self.tab_device)
        top.pack(fill="x", padx=8, pady=8)

        ctk.CTkButton(top, text="Refresh Status", width=140, command=self._refresh_status_async).pack(
            side="left", padx=10, pady=10
        )
        ctk.CTkButton(
            top,
            text="Assign RNDIS IP (192.168.60.1)",
            fg_color="#3a506b",
            command=self._on_assign_rndis,
        ).pack(side="left", padx=6, pady=10)
        ctk.CTkButton(
            top,
            text="Pull Device Logs",
            fg_color="#3a506b",
            command=self._on_pull_device_logs,
        ).pack(side="left", padx=6, pady=10)
        self.btn_restore_dev = ctk.CTkButton(
            top,
            text="Force Restore Stock UI",
            fg_color="#b33939",
            hover_color="#8f2929",
            command=self._on_force_restore,
        )
        self.btn_restore_dev.pack(side="right", padx=10, pady=10)
        self._device_action_buttons.append(self.btn_restore_dev)

        self.txt_status = ctk.CTkTextbox(self.tab_device, height=190, font=ctk.CTkFont(family="Consolas", size=12))
        self.txt_status.pack(fill="x", padx=8, pady=(0, 8))

        paths_frame = ctk.CTkFrame(self.tab_device)
        paths_frame.pack(fill="x", padx=8, pady=(0, 8))
        paths_frame.grid_columnconfigure(1, weight=1)

        self.var_ffmpeg = tk.StringVar()
        self.var_adb = tk.StringVar()
        self.var_opendji = tk.StringVar()
        self.var_backup = tk.StringVar()

        self._row_path(paths_frame, 0, "FFmpeg Binary", self.var_ffmpeg, is_dir=False)
        self._row_path(paths_frame, 1, "ADB Binary", self.var_adb, is_dir=False)
        self._row_path(paths_frame, 2, "OpenDJI Repo Dir", self.var_opendji, is_dir=True)
        self._row_path(paths_frame, 3, "Backup Dir (vendor.img)", self.var_backup, is_dir=True)

        self.txt_dev_logs = ctk.CTkTextbox(self.tab_device, font=ctk.CTkFont(family="Consolas", size=11))
        self.txt_dev_logs.pack(fill="both", expand=True, padx=8, pady=(0, 8))

    def _build_mod_tab(self) -> None:
        warn = ctk.CTkFrame(self.tab_mod, fg_color="#3b2618", border_width=1, border_color="#9e5a23")
        warn.pack(fill="x", padx=8, pady=8)
        ctk.CTkLabel(
            warn,
            text=(
                "SAFETY NOTICE: Installing or removing /vendor/mod_pc_display_exp.so remounts /vendor rw briefly "
                "using OpenDJI's atomic temp->sync->rename->chmod->md5->ro protocol. Never touch stock files or "
                "disconnect USB during a write. Always keep verified vendor.img backups."
            ),
            wraplength=920,
            justify="left",
            text_color="#ffdcb8",
        ).pack(padx=12, pady=10)

        btns = ctk.CTkFrame(self.tab_mod)
        btns.pack(fill="x", padx=8, pady=(0, 8))

        ctk.CTkButton(btns, text="Run Pre-Flight Check", width=170, command=self._on_preflight).pack(
            side="left", padx=10, pady=10
        )
        self.btn_install_mod = ctk.CTkButton(
            btns,
            text="Install / Update Experimental Mod",
            fg_color="#1f7a4c",
            hover_color="#17613b",
            width=230,
            command=self._on_install_mod,
        )
        self.btn_install_mod.pack(side="left", padx=6, pady=10)
        self.btn_sync_launcher = ctk.CTkButton(
            btns,
            text="Sync run_pcd_exp.sh Only",
            fg_color="#3a506b",
            width=180,
            command=self._on_sync_launcher,
        )
        self.btn_sync_launcher.pack(side="left", padx=6, pady=10)
        self.btn_remove_mod = ctk.CTkButton(
            btns,
            text="Remove Experimental Mod",
            fg_color="#b33939",
            hover_color="#8f2929",
            width=190,
            command=self._on_remove_mod,
        )
        self.btn_remove_mod.pack(side="right", padx=10, pady=10)
        self._device_action_buttons.extend([self.btn_install_mod, self.btn_sync_launcher, self.btn_remove_mod])

        self.txt_mod = ctk.CTkTextbox(self.tab_mod, font=ctk.CTkFont(family="Consolas", size=12))
        self.txt_mod.pack(fill="both", expand=True, padx=8, pady=(0, 8))

    def _build_logs_tab(self) -> None:
        bar = ctk.CTkFrame(self.tab_logs)
        bar.pack(fill="x", padx=8, pady=8)
        ctk.CTkButton(bar, text="Clear Logs", width=110, command=lambda: self.txt_logs.delete("1.0", "end")).pack(
            side="right", padx=10, pady=8
        )
        self.txt_logs = ctk.CTkTextbox(self.tab_logs, font=ctk.CTkFont(family="Consolas", size=11))
        self.txt_logs.pack(fill="both", expand=True, padx=8, pady=(0, 8))

    # ------------------------------------------------------------ Helpers --

    def _stat_card(self, parent, col: int, label: str, initial: str) -> ctk.CTkLabel:
        card = ctk.CTkFrame(parent)
        card.grid(row=0, column=col, sticky="ew", padx=5)
        ctk.CTkLabel(card, text=label, font=ctk.CTkFont(size=11), text_color="#9aa4b2").pack(
            anchor="w", padx=12, pady=(8, 0)
        )
        val = ctk.CTkLabel(card, text=initial, font=ctk.CTkFont(size=20, weight="bold"))
        val.pack(anchor="w", padx=12, pady=(2, 10))
        return val

    def _row_entry(self, parent, row: int, label: str, var: tk.StringVar) -> None:
        ctk.CTkLabel(parent, text=label).grid(row=row, column=0, sticky="w", padx=14, pady=4)
        ctk.CTkEntry(parent, textvariable=var).grid(row=row, column=1, sticky="ew", padx=14, pady=4)

    def _row_combo(self, parent, row: int, label: str, var: tk.StringVar, values: list[str]) -> None:
        ctk.CTkLabel(parent, text=label).grid(row=row, column=0, sticky="w", padx=14, pady=4)
        ctk.CTkComboBox(parent, variable=var, values=values).grid(row=row, column=1, sticky="ew", padx=14, pady=4)

    def _row_path(self, parent, row: int, label: str, var: tk.StringVar, is_dir: bool) -> None:
        ctk.CTkLabel(parent, text=label).grid(row=row, column=0, sticky="w", padx=10, pady=4)
        ctk.CTkEntry(parent, textvariable=var).grid(row=row, column=1, sticky="ew", padx=6, pady=4)

        def browse() -> None:
            p = filedialog.askdirectory() if is_dir else filedialog.askopenfilename()
            if p:
                var.set(p)

        ctk.CTkButton(parent, text="Browse", width=75, command=browse).grid(row=row, column=2, padx=10, pady=4)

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

    def _drain_queues(self) -> None:
        if self._closing:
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
        self.var_host.set(cfg.host)
        self.var_port.set(str(cfg.port))
        self.var_mode.set(cfg.encoder_mode)
        self.var_fps.set(str(cfg.fps))
        self.var_bitrate.set(cfg.bitrate)
        self.var_bufsize.set(cfg.bufsize)
        self.var_gop.set(str(cfg.gop))
        self.var_duration.set(str(int(cfg.duration_sec) if cfg.duration_sec.is_integer() else cfg.duration_sec))
        self.var_dup.set(cfg.dup_frames)
        self.var_auto_dev.set(cfg.auto_start_device)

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
            host=self.var_host.get().strip(),
            port=int(self.var_port.get().strip()),
            encoder_mode=self.var_mode.get().strip(),  # type: ignore[arg-type]
            fps=int(self.var_fps.get().strip()),
            bitrate=self.var_bitrate.get().strip(),
            bufsize=self.var_bufsize.get().strip(),
            gop=int(self.var_gop.get().strip()),
            dup_frames=self.var_dup.get(),
            duration_sec=float(self.var_duration.get().strip() or "0"),
            use_experimental_mod=self.var_use_exp.get(),
            auto_start_device=self.var_auto_dev.get(),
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
        cur = self._collect_cfg_from_ui()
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
        self.badge_status.configure(text=label, fg_color=color)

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
        self.badge_status.configure(text=badge, fg_color="#b07d2b")

        def wrapper() -> None:
            try:
                fn()
            finally:
                self._op_lock.release()
                self._safe_after(0, lambda: (
                    self._set_device_ops_enabled(True),
                    self.badge_status.configure(text="IDLE", fg_color="#2a3140"),
                ))
                self._safe_after(100, self._refresh_status_async)

        threading.Thread(target=wrapper, daemon=True).start()

    def _on_force_restore(self) -> None:
        try:
            cfg = self._collect_cfg_from_ui()
        except Exception:
            cfg = self.cfg
        self._run_serialized_device_op(
            "RESTORING UI...",
            lambda: DeviceController(cfg, on_log=self._log).restore_stock_ui(stability_sec=2.0),
        )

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
        def work() -> None:
            ok, msg = DeviceController(self.cfg).assign_windows_rndis_ip(elevate=True)
            self._log(msg)
            if not ok:
                self._safe_after(0, lambda m=msg: messagebox.showwarning("RNDIS IP Assignment", m))
            self._safe_after(0, self._refresh_status_async)
            self._safe_after(100, self._refresh_setup_async)

        threading.Thread(target=work, daemon=True).start()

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
            "Have you visually confirmed goggles battery is >= 40% (or charging) and the USB cable is secure?",
        ):
            return
        cfg = self._collect_cfg_from_ui()

        def work() -> None:
            # User explicitly confirmed >= 40% battery on the goggles OSD above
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
    def _set_textbox(widget: ctk.CTkTextbox, text: str) -> None:
        widget.delete("1.0", "end")
        widget.insert("1.0", text)

    def _on_close(self) -> None:
        if self._op_lock.locked() and not self._streaming:
            messagebox.showwarning(
                "Operation in Progress",
                "A device/mod operation is currently running. Please wait for it to finish before closing.",
            )
            return
        if self._streaming and self._stream_worker:
            self._log("Closing requested — stopping stream and restoring stock UI...")
            self.badge_status.configure(text="CLOSING...", fg_color="#b07d2b")
            self._stream_worker.stop()
            self._poll_close_ready()
            return
        self._closing = True
        self.destroy()

    def _poll_close_ready(self) -> None:
        if self._op_lock.locked() or (self._stream_thread and self._stream_thread.is_alive()):
            self.after(150, self._poll_close_ready)
            return
        self._closing = True
        self.destroy()


def launch_gui() -> int:
    app = OpenN3DisplayApp()
    app.mainloop()
    return 0
