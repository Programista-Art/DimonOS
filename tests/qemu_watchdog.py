#!/usr/bin/env python3
"""Shared hard per-case wall-clock watchdog for DimonOS QEMU regression suites.

Guarantees that no QEMU invocation in any regression test can hang past
HARD_CASE_TIMEOUT (default 180 s). On expiry, the watchdog immediately
terminates/kills the QEMU process and surfaces the tail of serial.log.
"""

import sys
import threading
import time
from pathlib import Path

HARD_CASE_TIMEOUT = 180.0


def read_serial_tail(serial_path, max_lines=60):
    p = Path(serial_path) if serial_path is not None else None
    if p is None or not p.exists():
        return "<no serial.log>"
    try:
        lines = p.read_text(errors="replace").splitlines()
    except OSError as exc:
        return f"<failed reading serial.log: {exc}>"
    if not lines:
        return "<empty serial.log>"
    return "\n".join(lines[-max_lines:])


class QemuCaseWatchdog:
    """Background wall-clock watchdog that kills a hung QEMU process."""

    def __init__(self, proc, serial_path, label, timeout_s=HARD_CASE_TIMEOUT):
        self.proc = proc
        self.serial_path = Path(serial_path) if serial_path is not None else None
        self.label = label
        self.timeout_s = min(float(timeout_s), HARD_CASE_TIMEOUT)
        self.timed_out = False
        self.elapsed = 0.0
        self.serial_tail = ""
        self._stop = threading.Event()
        self._start = time.monotonic()
        self._deadline = self._start + self.timeout_s
        self._thread = threading.Thread(target=self._run, name=f"wd-{label}", daemon=True)
        self._thread.start()

    def _run(self):
        while not self._stop.is_set():
            if self.proc.poll() is not None:
                return
            now = time.monotonic()
            if now >= self._deadline:
                self.timed_out = True
                self.elapsed = now - self._start
                self.serial_tail = read_serial_tail(self.serial_path)
                sys.stderr.write(
                    f"\n[WATCHDOG] [{self.label}] HARD TIMEOUT after {self.elapsed:.1f}s "
                    f"(limit {self.timeout_s:.0f}s) — killing QEMU (pid={self.proc.pid})\n"
                )
                sys.stderr.flush()
                try:
                    self.proc.terminate()
                    self.proc.wait(timeout=2)
                except Exception:
                    try:
                        self.proc.kill()
                        self.proc.wait(timeout=2)
                    except Exception:
                        pass
                return
            remaining = self._deadline - now
            self._stop.wait(timeout=min(0.25, max(0.01, remaining)))

    def stop(self):
        self._stop.set()
        self._thread.join(timeout=2.0)

    def check(self):
        if self.timed_out:
            tail = self.serial_tail or read_serial_tail(self.serial_path)
            raise AssertionError(
                f"[{self.label}] HARD CASE TIMEOUT after {self.elapsed:.1f}s "
                f"(limit {self.timeout_s:.0f}s); QEMU killed.\n"
                f"--- serial.log tail ---\n{tail}"
            )

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.stop()
        if self.timed_out:
            self.check()
        return False


def attach_watchdog(proc, serial_path, label, timeout_s=HARD_CASE_TIMEOUT):
    wd = QemuCaseWatchdog(proc, serial_path, label, timeout_s=timeout_s)
    proc._dimon_wd = wd
    return wd


def stop_watchdog(proc, raise_on_timeout=True):
    wd = getattr(proc, "_dimon_wd", None)
    if wd is not None:
        wd.stop()
        if raise_on_timeout:
            wd.check()
    return wd
