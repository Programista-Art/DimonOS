#!/usr/bin/env python3
"""Phase 1B User Mode, Syscall ABI v1, and SMEP/SMAP regression suite in headless QEMU.

Verifies:
  1. Full user-mode suite with SMEP+SMAP enabled (-cpu qemu64,+smep,+smap):
     - Two concurrent Ring 3 processes printing interleaved output via debug_write,
       yielding, allocating/verifying/unmapping anonymous memory.
     - 30 negative syscall argument checks (unknown syscall, NULL/kernel/non-canonical/
       unmapped/overflow pointers, huge/zero/unaligned sizes, RWX rejection, double map,
       unmapping code/stack/unmapped/partial ranges).
     - Fault containment: null deref (#PF), write to own R-X code (#PF), kernel read (#PF),
       privileged instruction cli (#GP), ud2 (#UD), div0 (#DE), and non-canonical syscall
       return RIP (CVE-2012-0217 iretq #GP) each kill only the offending process while
       healthy sibling user processes and the desktop keep running and stay responsive.
     - Zero physical frame leaks after all 12 user processes exit/crash and are reaped.
  2. SMEP violation test (-cpu qemu64,+smep,+smap): Ring 0 exec of user R-X page -> #PF 0x11.
  3. SMAP violation test (-cpu qemu64,+smep,+smap): Ring 0 direct read of user page -> #PF 0x1.
  4. Fallback without SMEP/SMAP (-cpu qemu64): verifies COM1 warnings for missing SMEP/SMAP
     and boot-time NOP patching of stac/clac, and proves the full user-mode suite still passes.
"""

import argparse
import os
import re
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
        end = time.monotonic() + 3
        while time.monotonic() < end and not path.exists():
            time.sleep(0.05)
        assert path.exists(), f"missing screenshot {path}"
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
        if stripped.startswith("multiboot2 /boot/dimon-kernel.elf"):
            lines.append(f"{line} {cmdline}")
            patched = True
        else:
            lines.append(line)
    assert patched, f"Could not find multiboot2 line in {grub_cfg_src}"
    (iso_tree / "boot" / "grub" / "grub.cfg").write_text("\n".join(lines) + "\n")

    iso_path = out_dir / "test.iso"
    r = subprocess.run(
        ["grub-mkrescue", "-o", str(iso_path), str(iso_tree)],
        capture_output=True,
        text=True,
    )
    assert r.returncode == 0, f"grub-mkrescue failed:\n{r.stderr}"
    return iso_path


def verify_usermode_log(text, label, smp=1):
    assert "KERNEL PANIC" not in text, text
    assert "[TEST] usermode FAIL" not in text, text
    assert "[USER] syscall_neg FAIL" not in text, text
    assert "[DimonOS] Syscall ABI v4 active" in text, text

    # Batch 1: concurrent user processes A & B interleaved via yield + debug_write.
    for tag in ("A", "B"):
        for step in range(4):
            assert re.search(rf"\[U-{tag}\] pid=\d+ step={step}", text), f"[{label}] missing U-{tag} step={step}:\n{text}"
        assert f"[U-{tag}] DONE" in text, text

    # Batch 2: all 30 negative syscall argument checks passed.
    assert "[USER] syscall_neg PASS (30/30)" in text, text

    # Batch 3 & 4: every crasher killed with expected exception vector while healthy survivors exit code=0.
    kill_queued_pat = (
        r"\[USER\] Deferred kill queued for pid=\d+ \(KILLVIC\.ELF, in_syscall=1\)"
        if smp == 1
        else r"\[USER\] Deferred kill queued for pid=\d+ \(KILLVIC\.ELF, in_syscall=[01]\)"
    )
    kill_term_pat = (
        r"\[USER\] Process pid=\d+ \(KILLVIC\.ELF\) terminated on syscall exit \(deferred kill, code=-9\)"
        if smp == 1
        else r"\[USER\] Process pid=\d+ \(KILLVIC\.ELF\) terminated on (?:syscall exit|interrupt return) \(deferred kill, code=-9\)"
    )
    expected_kills = [
        r"\[USER\] Process pid=\d+ \(CNULL\.ELF\) killed by exception 14 \(Page Fault \(#PF\)\).*CR2=0x0",
        r"\[USER\] Process pid=\d+ \(CCODEWR\.ELF\) killed by exception 14 \(Page Fault \(#PF\)\).*Err=0x7",
        r"\[USER\] Process pid=\d+ \(CKREAD\.ELF\) killed by exception 14 \(Page Fault \(#PF\)\).*CR2=0xFFFFFFFF8020C000",
        r"\[USER\] Process pid=\d+ \(CPRIV\.ELF\) killed by exception 13 \(General Protection Fault \(#GP\)\)",
        r"\[USER\] Process pid=\d+ \(CUD2\.ELF\) killed by exception 6 \(Invalid Opcode \(#UD\)\)",
        r"\[USER\] Process pid=\d+ \(CDIV0\.ELF\) killed by exception 0 \(Divide Error \(#DE\)\)",
        r"\[USER\] Process pid=\d+ \(crash_noncanon\) killed(: non-canonical syscall return RIP \(CVE-2012-0217 iretq #GP\)| by exception (13|14) .*RIP=0x800000000000)",
        r"\[USER\] mem_hog PASS \(limited cleanly, unmap accounted\)",
        r"\[USER\] Process pid=\d+ \(MEMHOG\.ELF\) exited \(code=0\)",
        kill_queued_pat,
        kill_term_pat,
        r"\[USER\] Process pid=\d+ \(CTF\.ELF\) killed by exception 1 \(Debug \(#DB\)\)",
        # QEMU >= 9 / KVM / real CPUs deliver #DB (1) for icebp (0xF1); QEMU 8.2 TCG raises #UD (6).
        r"\[USER\] Process pid=\d+ \(CICEBP\.ELF\) killed by exception (1 \(Debug \(#DB\)\)|6 \(Invalid Opcode \(#UD\)\))",
        r"\[USER\] Process pid=\d+ \(CINT3\.ELF\) killed by exception 3 \(Breakpoint \(#BP\)\)",
        r"\[USER\] Process pid=\d+ \(COF\.ELF\) killed by exception 4 \(Overflow \(#OF\)\)",
        r"\[TEST\] global_mem_budget PASS \(global cap enforced, leak=0\)",
        r"\[USER\] spawncap PASS \(child_limit=4 eagain=OK escal=EPERM\)",
        r"\[TEST\] proc_limits PASS \(child_cap=4 global_cap=12 eagain=OK\)",
    ]
    for pat in expected_kills:
        assert re.search(pat, text), f"[{label}] missing expected log {pat!r}:\n{text}"
    # WORKERA.ELF runs 4 times (Batch 1, Batch 3, Batch 5, Batch 7 survivors) and WORKERB.ELF twice (Batch 1, Batch 4).
    wa_exits = re.findall(r"\[USER\] Process pid=\d+ \(WORKERA\.ELF\) exited \(code=0\)", text)
    wb_exits = re.findall(r"\[USER\] Process pid=\d+ \(WORKERB\.ELF\) exited \(code=0\)", text)
    assert len(wa_exits) >= 4, f"[{label}] expected >=4 WORKERA.ELF clean exits, got {len(wa_exits)}:\n{text}"
    assert len(wb_exits) >= 2, f"[{label}] expected >=2 WORKERB.ELF clean exits, got {len(wb_exits)}:\n{text}"

    # Exact zero physical frame leak + verified CVE-2012-0217 iretq fallback path.
    m = re.search(r"\[TEST\] usermode PASS: leak=0 iretq_fallback=1 free_restored=\d+ user_cpus_used=(\d+)", text)
    assert m, f"[{label}] missing usermode PASS marker:\n{text}"
    cpus_used = int(m.group(1))
    if smp > 1:
        assert cpus_used >= 2, f"[{label}] expected user processes on >=2 CPUs under -smp {smp}, got {cpus_used}:\n{text}"
    assert "Shutdown requested; final frame flushed." in text, text
    return cpus_used


def run_usermode_suite(root, kernel_elf, grub_cfg, base_out, name, cpu_arg, expect_smep_smap, smp=1):
    out = base_out / name
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=usermode")
    serial = out / "serial.log"
    monitor = out / "mon.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    cmd = [
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", cpu_arg, "-smp", str(smp),
        "-cdrom", str(iso), "-boot", "d", "-m", "256M",
        "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off",
        "-no-reboot",
    ] + qemu_debug_args(out)

    log = qemu_log.open("w")
    proc = subprocess.Popen(cmd, cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, f"usermode_{name}", HARD_CASE_TIMEOUT)
    hmp = None
    try:
        def wait_boot(pred, timeout, desc):
            end = time.monotonic() + min(float(timeout), HARD_CASE_TIMEOUT)
            while time.monotonic() < end:
                if pred():
                    return
                if wd.timed_out:
                    wd.stop()
                    wd.check()
                if proc.poll() is not None:
                    ser = read_serial_tail(serial)
                    raise AssertionError(
                        f"[{name}] QEMU exited prematurely (rc={proc.returncode}) waiting for {desc}:\n{ser}"
                    )
                time.sleep(0.1)
            ser = read_serial_tail(serial)
            raise AssertionError(f"[{name}] timeout waiting for {desc}:\n{ser}")

        wait_boot(monitor.exists, 10, f"{name} monitor socket")
        wait_boot(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            60,
            f"{name} desktop start after usermode suite",
        )
        hmp = HMP(monitor)
        time.sleep(0.5)
        # Prove desktop stays responsive after user crashes by opening Calculator.
        hmp.key("1")
        end = time.monotonic() + 5
        while time.monotonic() < end:
            if pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE:
                break
            time.sleep(0.1)
        assert pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE, f"[{name}] desktop unresponsive after usermode"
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
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        log.close()
        wd.stop()
        wd.check()

    assert proc.returncode == 0, f"[{name}] QEMU exit status {proc.returncode}; see {qemu_log}"
    text = serial.read_text(errors="replace")
    if expect_smep_smap:
        assert "[DimonOS] CPU protections: SMEP=ON SMAP=ON" in text, text
        assert "[WARN] CPU lacks SMEP" not in text, text
        assert "[WARN] CPU lacks SMAP" not in text, text
    else:
        assert "[WARN] CPU lacks SMEP" in text, text
        assert "[WARN] CPU lacks SMAP" in text and "patched" in text and "NOPs" in text, text
        assert "[DimonOS] CPU protections: SMEP=OFF SMAP=OFF" in text, text

    cpus_used = verify_usermode_log(text, name, smp=smp)
    print(f"PASS usermode {name} (-smp {smp} -cpu {cpu_arg}: user_cpus_used={cpus_used}, concurrent, 30 neg syscalls, 11 crashers, mem_hog cap, deferred kill, 0 leaks)")


def run_strict_smep_test(root, kernel_elf, grub_cfg, base_out):
    out = base_out / "strict_smep_refusal"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "require_smep_smap=1 test=strict_smep")
    serial = out / "serial.log"
    monitor = out / "mon.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    cmd = [
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64",
        "-cdrom", str(iso), "-boot", "d", "-m", "256M",
        "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off",
        "-no-reboot",
    ] + qemu_debug_args(out)

    log = qemu_log.open("w")
    proc = subprocess.Popen(cmd, cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, "usermode_strict_smep", HARD_CASE_TIMEOUT)
    hmp = None
    try:
        end = time.monotonic() + 10
        while time.monotonic() < end and not monitor.exists():
            time.sleep(0.05)
        assert monitor.exists(), "[strict_smep] monitor socket missing"
        end = time.monotonic() + 60
        while time.monotonic() < end:
            if serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"):
                break
            if proc.poll() is not None:
                ser = serial.read_text(errors="replace") if serial.exists() else "<no serial.log>"
                raise AssertionError(f"[strict_smep] QEMU exited prematurely:\n{ser}")
            time.sleep(0.1)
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
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        log.close()
        wd.stop()
        wd.check()

    assert proc.returncode == 0, f"[strict_smep] QEMU exit status {proc.returncode}"
    text = serial.read_text(errors="replace")
    assert "Boot option: require_smep_smap=1" in text, text
    assert "[SEC] Refusing to start user process '/BIN/WORKERA.ELF': require_smep_smap=1 set but SMEP=OFF SMAP=OFF" in text, text
    assert "[TEST] strict_smep PASS (refused user process rc=-1 leak=0)" in text, text
    assert "Shutdown requested; final frame flushed." in text, text
    print("PASS strict_smep_refusal (-cpu qemu64 + require_smep_smap=1 refused Ring 3 process cleanly, 0 leaks)")


def run_kernel_protection_panic(root, kernel_elf, grub_cfg, base_out, name, cmdline, expected_markers):
    out = base_out / name
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, cmdline)
    serial = out / "serial.log"
    qemu_log = out / "qemu.log"
    if serial.exists():
        serial.unlink()

    log = qemu_log.open("w")
    proc = subprocess.Popen([
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap",
        "-cdrom", str(iso), "-boot", "d", "-m", "256M",
        "-vga", "std", "-display", "none", "-monitor", "none",
        "-serial", f"file:{serial}", "-no-reboot",
    ] + qemu_debug_args(out), cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, f"usermode_{name}", HARD_CASE_TIMEOUT)
    try:
        end = time.monotonic() + 45
        while time.monotonic() < end:
            if serial.exists() and "System halted." in serial.read_text(errors="replace"):
                break
            if proc.poll() is not None:
                break
            time.sleep(0.1)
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
    assert "[DimonOS] CPU protections: SMEP=ON SMAP=ON" in text, text
    assert "*** KERNEL PANIC: CPU EXCEPTION ***" in text, text
    for marker in expected_markers:
        assert marker in text, f"[{name}] missing {marker!r} in COM1 output:\n{text}"
    print(f"PASS protection {name} (-cpu qemu64,+smep,+smap: hardware #PF violation caught)")


def run_nmi_test(root, kernel_elf, grub_cfg, base_out):
    out = base_out / "nmi_injection"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=nmi")
    serial = out / "serial.log"
    monitor = out / "mon.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    cmd = [
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap",
        "-cdrom", str(iso), "-boot", "d", "-m", "256M",
        "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off",
        "-no-reboot",
    ] + qemu_debug_args(out)

    log = qemu_log.open("w")
    proc = subprocess.Popen(cmd, cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, "usermode_nmi_injection", HARD_CASE_TIMEOUT)
    hmp = None
    try:
        def wait_boot(pred, timeout, desc):
            end = time.monotonic() + min(float(timeout), HARD_CASE_TIMEOUT)
            while time.monotonic() < end:
                if pred():
                    return
                if wd.timed_out:
                    wd.stop()
                    wd.check()
                if proc.poll() is not None:
                    ser = read_serial_tail(serial)
                    raise AssertionError(
                        f"[nmi_injection] QEMU exited prematurely (rc={proc.returncode}) waiting for {desc}:\n{ser}"
                    )
                time.sleep(0.05)
            ser = read_serial_tail(serial)
            raise AssertionError(f"[nmi_injection] timeout waiting for {desc}:\n{ser}")

        wait_boot(monitor.exists, 10, "nmi monitor socket")
        hmp = HMP(monitor)

        # Phase 1: inject NMI during active copy_to_user / copy_from_user loop.
        wait_boot(
            lambda: serial.exists() and "[TEST] nmi_copy_ready" in serial.read_text(errors="replace"),
            45,
            "nmi_copy_ready marker",
        )
        time.sleep(0.05)
        hmp.command("nmi", 0.1)

        # Phase 2: inject NMI during actively running Ring 3 user process.
        wait_boot(
            lambda: serial.exists() and "[TEST] nmi_user_ready" in serial.read_text(errors="replace"),
            30,
            "nmi_user_ready marker",
        )
        time.sleep(0.05)
        hmp.command("nmi", 0.15)
        hmp.command("nmi", 0.1)

        wait_boot(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            60,
            "desktop start after NMI tests",
        )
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
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        log.close()
        wd.stop()
        wd.check()

    assert proc.returncode == 0, f"[nmi_injection] QEMU exit status {proc.returncode}; see {qemu_log}"
    text = serial.read_text(errors="replace")
    assert "KERNEL PANIC" not in text, text
    assert "[TEST] nmi FAIL" not in text, text
    assert "IST3=#DB" in text and "IST4=#MC" in text, text
    assert "guard(IST3)" in text and "(UNMAPPED)" in text, text
    assert "guard(IST4)" in text and "(UNMAPPED)" in text, text
    assert "[NMI] Received NMI #" in text and "deferred log (resumed)." in text, text
    assert "[TEST] nmi_copy PASS" in text, text
    assert "[TEST] nmi_user_done" in text, text
    assert re.search(r"\[USER\] Process pid=\d+ \(NMISPIN\.ELF\) exited \(code=0\)", text), text
    assert "[TEST] nmi PASS:" in text and "leak=0" in text, text
    assert "Shutdown requested; final frame flushed." in text, text
    print("PASS nmi_injection (HMP NMI during user copies & running user process logged/resumed, IST3/IST4 verified, 0 leaks)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    args = ap.parse_args()

    root = Path(__file__).resolve().parents[1]
    build = (root / args.build_dir).resolve()
    kernel_elf = build / "dimon-kernel.elf"
    grub_cfg = root / "arch" / "x86" / "grub.cfg"
    assert kernel_elf.exists(), kernel_elf

    out = build / "usermode"
    out.mkdir(parents=True, exist_ok=True)

    run_usermode_suite(root, kernel_elf, grub_cfg, out, "smep_smap_on", "qemu64,+smep,+smap", True, smp=1)
    run_usermode_suite(root, kernel_elf, grub_cfg, out, "smep_smap_on_smp4", "qemu64,+smep,+smap", True, smp=4)
    run_nmi_test(root, kernel_elf, grub_cfg, out)
    run_kernel_protection_panic(
        root, kernel_elf, grub_cfg, out, "smep_violation", "test=smep",
        [
            "Vector : 14 (Page Fault (#PF))",
            "ErrCode: 0x11",
            "CR2    : 0x40000000",
            "System halted.",
        ],
    )
    run_kernel_protection_panic(
        root, kernel_elf, grub_cfg, out, "smap_violation", "test=smap",
        [
            "Vector : 14 (Page Fault (#PF))",
            "ErrCode: 0x1",
            "CR2    : 0x40000000",
            "System halted.",
        ],
    )
    run_usermode_suite(root, kernel_elf, grub_cfg, out, "nosmap_fallback", "qemu64", False)
    run_strict_smep_test(root, kernel_elf, grub_cfg, out)
    print(f"QEMU Phase 1B user-mode & SMEP/SMAP regressions: PASS ({out})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
