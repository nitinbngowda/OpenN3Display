"""Unit tests for the central AppState FSM and unified DeviceTaskRunner."""

from __future__ import annotations

import threading
import time

from openn3display.state import AppState, DeviceTaskRunner, StateMachine


def test_state_machine_valid_and_invalid_transitions() -> None:
    seen: list[tuple[AppState, str]] = []
    fsm = StateMachine(on_change=lambda st, lbl: seen.append((st, lbl)))

    assert fsm.is_idle
    # Direct jump from IDLE -> STREAMING is rejected (must go through PREPARING_RECEIVER)
    assert not fsm.transition(AppState.STREAMING)
    assert fsm.state == AppState.IDLE

    assert fsm.transition(AppState.PREPARING_RECEIVER, label="STARTING...")
    assert fsm.is_streaming_lifecycle
    assert fsm.transition(AppState.STREAMING, label="LIVE")
    assert fsm.transition(AppState.STOPPING, label="STOPPING...")
    assert fsm.transition(AppState.RESTORING_STOCK, label="RESTORING...")
    assert fsm.transition(AppState.IDLE)
    assert fsm.is_idle
    assert seen[-1] == (AppState.IDLE, "IDLE")

    # Terminal CLOSING cannot transition back to IDLE
    fsm.force(AppState.CLOSING)
    assert fsm.is_closing
    assert not fsm.transition(AppState.IDLE)


def test_device_task_runner_serializes_exclusive_ops() -> None:
    fsm = StateMachine()
    runner = DeviceTaskRunner(fsm)
    gate = threading.Event()
    entered = threading.Event()
    done = threading.Event()

    def work(_cancel: threading.Event) -> None:
        entered.set()
        gate.wait(timeout=2.0)

    assert runner.submit_exclusive(AppState.DEVICE_OP, "OP1", work, on_finally=done.set)
    assert entered.wait(timeout=1.0)
    # Second exclusive op is rejected while first is active
    assert not runner.submit_exclusive(AppState.DEVICE_OP, "OP2", lambda _c: None)

    gate.set()
    assert done.wait(timeout=1.0)
    assert fsm.is_idle


def test_device_task_runner_returns_to_idle_on_exception() -> None:
    fsm = StateMachine()
    runner = DeviceTaskRunner(fsm)
    errs: list[str] = []
    done = threading.Event()

    def boom(_cancel: threading.Event) -> None:
        raise RuntimeError("boom")

    assert runner.submit_exclusive(
        AppState.DEVICE_OP,
        "BOOM",
        boom,
        on_error=lambda e: errs.append(str(e)),
        on_finally=done.set,
    )
    assert done.wait(timeout=1.0)
    assert errs == ["boom"]
    assert fsm.is_idle


def test_device_task_runner_deduplicates_background_tasks() -> None:
    fsm = StateMachine()
    runner = DeviceTaskRunner(fsm)
    gate = threading.Event()
    entered = threading.Event()
    other_done = threading.Event()

    def slow_status() -> None:
        entered.set()
        gate.wait(timeout=2.0)

    assert runner.submit_background("status", slow_status)
    assert entered.wait(timeout=1.0)
    # Same-name duplicate is rejected while running
    assert not runner.submit_background("status", lambda: None)
    # Different-name background task runs concurrently
    assert runner.submit_background("gpu_probe", other_done.set)
    assert other_done.wait(timeout=1.0)
    gate.set()


def test_device_task_runner_shutdown_cancels_and_joins() -> None:
    fsm = StateMachine()
    runner = DeviceTaskRunner(fsm)
    started = threading.Event()
    saw_cancel = threading.Event()

    def long_stream(cancel: threading.Event) -> None:
        started.set()
        while not cancel.is_set():
            time.sleep(0.01)
        saw_cancel.set()

    assert runner.submit_exclusive(AppState.PREPARING_RECEIVER, "STARTING...", long_stream)
    assert started.wait(timeout=1.0)

    joined = runner.shutdown(timeout=2.0)
    assert joined
    assert saw_cancel.is_set()
    assert fsm.is_closing
    # No new work accepted after CLOSING
    assert not runner.submit_exclusive(AppState.DEVICE_OP, "LATE", lambda _c: None)
    assert not runner.submit_background("status", lambda: None)
