#!/usr/bin/env python3
"""Kernel self-tests in headless QEMU (exceptions + thread exit/reaping).

Builds tiny disposable GRUB ISOs with Multiboot command-line arguments to test:
  1. Deliberate division by zero (#DE) panic output on COM1.
  2. Deliberate page fault (#PF) panic output on COM1 (when --test-pf is passed).
  3. Returning from a kernel thread (with no other worker running), verifying
     slot reaping and that the desktop continues running and responds to input.
"""

import argparse
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

from qemu_watchdog import HARD_CASE_TIMEOUT, QemuCaseWatchdog, read_serial_tail

WIDTH = 800
TITLE = (0x25, 0x63, 0xEB)


def qemu_debug_args(out):
    if os.environ.get("DIMON_QEMU_DEBUG") == "1" or os.environ.get("CI", "").lower() in ("1", "true", "yes"):
        return ["-d", "int,cpu_reset", "-D", str(out / "qemu-debug.log")]
    return []


def wait_for(predicate, timeout, description):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if predicate():
            return
        time.sleep(0.05)
    raise AssertionError(f"timeout waiting for {description}")


def read_ppm(path):
    raw = path.read_bytes()
    header, pixels = raw.split(b"\n255\n", 1)
    assert header == b"P6\n800 600", header
    return pixels


def pixel(data, x, y):
    pos = (y * WIDTH + x) * 3
    return tuple(data[pos:pos + 3])


class HMP:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(5)
        self.sock.connect(str(path))
        self._response()

    def _response(self):
        data = b""
        while b"(qemu)" not in data:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            data += chunk
        return data.decode(errors="replace")

    def command(self, cmd, settle=0.15):
        self.sock.sendall(cmd.encode() + b"\n")
        reply = self._response()
        assert "unknown command" not in reply.lower(), reply
        time.sleep(settle)
        return reply

    def key(self, key):
        self.command(f"sendkey {key}", 0.25)

    def screenshot(self, path):
        self.command(f"screendump {path}", 0.15)
        wait_for(path.exists, 3, path.name)
        return read_ppm(path)

    def close(self):
        self.sock.close()


def make_test_iso(kernel_elf, grub_cfg_src, out_dir, cmdline):
    iso_tree = out_dir / "iso"
    if iso_tree.exists():
        shutil.rmtree(iso_tree)
    (iso_tree / "boot" / "grub").mkdir(parents=True)
    shutil.copy2(kernel_elf, iso_tree / "boot" / "dimon-kernel.elf")

    cfg_text = grub_cfg_src.read_text()
    lines = []
    patched = False
    for line in cfg_text.splitlines():
        stripped = line.strip()
        if stripped.startswith("multiboot2 /boot/dimon-kernel.elf") or stripped.startswith("multiboot /boot/dimon-kernel.elf"):
            lines.append(f"{line} {cmdline}")
            patched = True
        else:
            lines.append(line)
    assert patched, f"Could not find multiboot/multiboot2 line in {grub_cfg_src}"
    (iso_tree / "boot" / "grub" / "grub.cfg").write_text("\n".join(lines) + "\n")

    iso_path = out_dir / "test.iso"
    r = subprocess.run(
        ["grub-mkrescue", "-o", str(iso_path), str(iso_tree)],
        capture_output=True,
        text=True,
    )
    assert r.returncode == 0, f"grub-mkrescue failed:\n{r.stderr}"
    return iso_path


def run_panic_test(root, kernel_elf, grub_cfg, base_out, name, cmdline, expected_markers):
    out = base_out / name
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, cmdline)
    serial = out / "serial.log"
    qemu_log = out / "qemu.log"
    if serial.exists():
        serial.unlink()

    log = qemu_log.open("w")
    proc = subprocess.Popen([
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap", "-cdrom", str(iso),
        "-boot", "d", "-m", "256M", "-vga", "std", "-display", "none",
        "-monitor", "none", "-serial", f"file:{serial}", "-no-reboot",
    ] + qemu_debug_args(out), cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, f"selftest_{name}", HARD_CASE_TIMEOUT)
    try:
        wait_for(
            lambda: serial.exists() and "System halted." in serial.read_text(errors="replace"),
            45,
            f"{name} panic halt marker on COM1",
        )
        time.sleep(0.2)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        log.close()
        wd.stop()
        wd.check()

    text = serial.read_text(errors="replace")
    assert "*** KERNEL PANIC: CPU EXCEPTION ***" in text, text
    for marker in expected_markers:
        assert marker in text, f"missing {marker!r} in COM1 output:\n{text}"
    print(f"PASS selftest {name} (COM1 panic verified)")


def run_thread_exit_test(root, kernel_elf, grub_cfg, base_out):
    out = base_out / "thread_exit"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=thread_exit")
    serial = out / "serial.log"
    monitor = out / "mon.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    log = qemu_log.open("w")
    proc = subprocess.Popen([
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap", "-cdrom", str(iso),
        "-boot", "d", "-m", "256M", "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off", "-no-reboot",
    ] + qemu_debug_args(out), cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, "selftest_thread_exit", HARD_CASE_TIMEOUT)
    hmp = None
    try:
        wait_for(monitor.exists, 5, "selftest monitor socket")
        wait_for(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            45,
            "desktop start after thread_exit",
        )
        hmp = HMP(monitor)
        time.sleep(0.5)
        # Prove desktop keeps running and stays responsive after thread return.
        hmp.key("1")
        wait_for(
            lambda: pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE,
            5,
            "calculator opens after thread_exit",
        )
        # Clean ACPI shutdown.
        hmp.key("f1")
        hmp.key("x")
        hmp.close()
        hmp = None
        proc.wait(timeout=15)
    finally:
        if hmp is not None:
            hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log.close()
        wd.stop()
        wd.check()

    assert proc.returncode == 0, f"QEMU exit status {proc.returncode}"
    text = serial.read_text(errors="replace")
    assert "[TEST] oneshot thread running" in text, text
    assert "[TEST] SysV ABI check: ok=1" in text, text
    assert "[TEST] thread_exit PASS: pid1=1 count_after=1 pid2=1 count_final=1" in text, text
    assert "Shutdown requested; final frame flushed." in text, text
    print("PASS selftest thread_exit (thread returned, reaped, desktop kept running)")


def run_napp_test(root, kernel_elf, grub_cfg, base_out):
    out = base_out / "napp"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=napp")
    serial = out / "serial.log"
    monitor = out / "mon.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    log = qemu_log.open("w")
    proc = subprocess.Popen([
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap", "-cdrom", str(iso),
        "-boot", "d", "-m", "256M", "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off", "-no-reboot",
    ] + qemu_debug_args(out), cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, "selftest_napp", HARD_CASE_TIMEOUT)
    hmp = None
    try:
        wait_for(monitor.exists, 5, "napp monitor socket")
        wait_for(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            40,
            "desktop start after NAPP64 selftest",
        )
        hmp = HMP(monitor)
        time.sleep(0.5)
        hmp.key("f1")
        hmp.key("x")
        hmp.close()
        hmp = None
        proc.wait(timeout=15)
    finally:
        if hmp is not None:
            hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log.close()
        wd.stop()
        wd.check()

    assert proc.returncode == 0, f"QEMU exit status {proc.returncode}"
    text = serial.read_text(errors="replace")
    assert "[TEST] NAPP64 /SNAKE.APP 64-bit PIC selftest rc=0" in text, text
    assert "[TEST] NAPP64 /BIGCODE.APP >4KB code selftest rc=0" in text, text
    assert "[TEST] NAPP64 PASS" in text, text
    assert "NAPP(code)    @ 0xFFFFC00000000000  R-X  (P=1 W=0 NX=0)" in text, text
    assert "NAPP(data)    @ 0xFFFFC00000001000  RW-  (P=1 W=1 NX=1)" in text, text
    assert "NAPP(codeHi)  @ 0xFFFFC00000002000  R-X  (P=1 W=0 NX=0)" in text, text
    assert "NAPP(data)    @ 0xFFFFC00000003000  RW-  (P=1 W=1 NX=1)" in text, text
    assert "HHDM(ktext)   @" in text and "R--  (P=1 W=0 NX=1)" in text, text
    assert "Shutdown requested; final frame flushed." in text, text
    print("PASS selftest napp (SNAKE.APP + >4KB BIGCODE.APP W^X RX/RW- verified, bad magic & v1 rejected)")


def run_release_ignores_test_cmdline(root, release_elf, grub_cfg, base_out):
    out = base_out / "release_ignore_test"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(release_elf, grub_cfg, out, "test=div0")
    serial = out / "serial.log"
    qemu_log = out / "qemu.log"
    if serial.exists():
        serial.unlink()

    log = qemu_log.open("w")
    proc = subprocess.Popen([
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap", "-cdrom", str(iso),
        "-boot", "d", "-m", "256M", "-vga", "std", "-display", "none",
        "-monitor", "none", "-serial", f"file:{serial}", "-no-reboot",
    ] + qemu_debug_args(out), cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, "selftest_release_ignore_test", HARD_CASE_TIMEOUT)
    try:
        wait_for(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            45,
            "release kernel desktop start with test=div0 ignored",
        )
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        log.close()
        wd.stop()
        wd.check()

    text = serial.read_text(errors="replace")
    assert "KERNEL PANIC" not in text, text
    assert "[TEST]" not in text, text
    assert "Starting native C desktop" in text, text
    print("PASS release cmdline check (dimon-kernel.elf ignores test=div0 and boots desktop)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    ap.add_argument("--test-pf", action="store_true", help="also test deliberate page fault (#PF)")
    args = ap.parse_args()

    root = Path(__file__).resolve().parents[1]
    build = (root / args.build_dir).resolve()
    kernel_elf = build / "dimon-kernel.elf"
    grub_cfg = root / "arch" / "x86" / "grub.cfg"
    assert kernel_elf.exists(), kernel_elf

    out = build / "selftest"
    out.mkdir(parents=True, exist_ok=True)

    # Verify release dimon-kernel.elf (if built) contains zero selftest symbols
    # and ignores test= on the Multiboot2 command line.
    release_elf = root / "dimon-kernel.elf"
    if release_elf.exists():
        nm_out = subprocess.check_output(["nm", str(release_elf)], text=True)
        forbidden = ("selftest", "test_oneshot", "sysv_abi_check", "cmdline_has_token", "g_test_", "_user_bin_")
        leaked = [ln for ln in nm_out.splitlines() if any(tok in ln for tok in forbidden)]
        assert not leaked, f"Release dimon-kernel.elf leaked selftest symbols:\n" + "\n".join(leaked)
        print("PASS release ELF check (dimon-kernel.elf has zero selftest symbols)")
        run_release_ignores_test_cmdline(root, release_elf, grub_cfg, out)

    run_panic_test(
        root, kernel_elf, grub_cfg, out, "div0", "test=div0",
        [
            "Vector : 0 (Divide Error (#DE))",
            "RIP    : 0xFFFFFFFF8",
            "R15:",
            "CR2    :",
            "System halted.",
        ],
    )
    if args.test_pf:
        run_panic_test(
            root, kernel_elf, grub_cfg, out, "pf", "test=pf",
            [
                "Vector : 14 (Page Fault (#PF))",
                "CR2    : 0x123456789000",
                "RIP    : 0xFFFFFFFF8",
                "System halted.",
            ],
        )
        run_panic_test(
            root, kernel_elf, grub_cfg, out, "wx_write", "test=wx_write",
            [
                "Vector : 14 (Page Fault (#PF))",
                "ErrCode: 0x3",
                "CR2    : 0xFFFFFFFF8",
                "System halted.",
            ],
        )
        run_panic_test(
            root, kernel_elf, grub_cfg, out, "wx_exec", "test=wx_exec",
            [
                "Vector : 14 (Page Fault (#PF))",
                "ErrCode: 0x11",
                "CR2    : 0xFFFFB",
                "System halted.",
            ],
        )
    run_thread_exit_test(root, kernel_elf, grub_cfg, out)
    run_napp_test(root, kernel_elf, grub_cfg, out)
    print(f"QEMU kernel selftests: PASS ({out})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
