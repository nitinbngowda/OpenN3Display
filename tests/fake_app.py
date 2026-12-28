# SPDX-License-Identifier: GPL-3.0-or-later
"""The window's logic without a window: workers run, Tk calls run at once."""

from __future__ import annotations

from openn3display import app as app_mod
from openn3display.config import StreamConfig
from openn3display.flow import Model
from openn3display.state import AppState, DeviceTaskRunner, StateMachine


def headless_app(state: AppState = AppState.IDLE):
    fake = object.__new__(app_mod.OpenN3DisplayApp)
    fake._fsm = StateMachine()
    if state != AppState.IDLE:
        fake._fsm.force(state)
    fake._tasks = DeviceTaskRunner(fake._fsm)
    fake.cfg = StreamConfig()
    fake.m = Model()
    fake.logged = []
    fake._page = "Analog"
    fake._status_epoch = fake._lost = fake._ticks = 0
    fake._restart_boot_id, fake._restart_since = "", 0.0
    fake._stream_worker, fake._started_device = None, False
    fake._feed_relay = fake._feed_recorder = fake._feed_window = None
    fake._feed_retry, fake._feed_fails = 0.0, 0
    fake._feed_page = type("Page", (), {"clear_stats": lambda self: None, "show_stats": lambda self, s: None,
                                           "show_recording": lambda self, m: None})()
    fake._recent_log = []
    fake._log = fake.logged.append
    fake._render = lambda: None
    fake._safe_after = lambda _ms, fn: fn()
    return fake
