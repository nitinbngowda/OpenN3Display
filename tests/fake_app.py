# SPDX-License-Identifier: GPL-3.0-or-later
"""The window's logic without a window: workers run, Tk calls run at once."""

from __future__ import annotations

from openn3display import app as app_mod
from openn3display.platforms.windows import WINDOWS
from openn3display.config import StreamConfig
from openn3display.flow import Model
from openn3display.state import AppState, DeviceTaskRunner, StateMachine


def headless_app(state: AppState = AppState.IDLE):
    fake = object.__new__(app_mod.OpenN3DisplayApp)
    fake._platform = WINDOWS
    fake._stream_supported = True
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
    fake._recent_log = []
    fake._log = fake.logged.append
    fake._render = lambda: None
    fake._safe_after = lambda _ms, fn: fn()
    return fake
