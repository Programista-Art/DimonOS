#!/usr/bin/env python3
"""Phase 1E-2 SMP Application Processor (AP) bringup regression suite.

Verifies:
  1. Release kernel ELF check: zero SMP selftest symbols in dimon-kernel.elf,
     and release cmdline support for smp=off and maxcpus=2 (-smp 4).
  2. Full SMP bringup matrix: -smp 1, 2, 4, and 8 on -machine pc and -machine q35,
     under both BIOS (SeaBIOS) and UEFI (OVMF), with test=smp verifying:
     - exact online CPU count, distinct APIC IDs, per-CPU GS self pointers
     - CR0/CR4/EFER/XCR0/PAT/STAR/LSTAR/FMASK parity across every AP vs BSP
     - disjoint kernel + IST1..IST4 stacks with unmapped guard pages
     - paranoid IST2 entry in both normal Ring 0 and simulated swapgs window
     - 32-round bidirectional IPI ping-pong per AP + all-but-self broadcasts
     - unresponsive AP (0xFE) calibrated INIT-SIPI-SIPI timeout -> CPU_FAILED
     - hostile MADT unit tests (duplicates, missing BSP, disabled, online-capable, x2APIC > 255)
     - interactive desktop (PS/2 mouse + keyboard) and clean ACPI S5 shutdown
  3. -smp 4,maxcpus=8 on pc and q35: only 4 enabled CPUs start (4 non-enabled skipped).
  4. smp=off and maxcpus=2 cmdline overrides with test=smp on -smp 4.
  5. test=smp_nmi on -smp 4: HMP NMI delivered to all 4 CPUs while BSP runs Ring 3
     user processes (NMISPIN.ELF + WORKERA.ELF); all 4 CPUs handle NMI on IST2 with
     valid GS, resume cleanly, answer post-NMI IPIs, and exit with 0 leaks.
  6. x2APIC SMP (-smp 4 -cpu qemu64,+smep,+smap,+x2apic) on q35 BIOS and q35 OVMF:
     enforces real mode=x2APIC on QEMU >= 9.0 or DIMON_REQUIRE_X2APIC=1; prints
     explicit SKIP (never PASS) on QEMU < 9.0 when TCG strips x2apic.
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

from qemu_watchdog import HARD_CASE_TIMEOUT, attach_watchdog, read_serial_tail, stop_watchdog

WIDTH = 800
TITLE = (0x25, 0x63, 0xEB)

OVMF_CODE_CANDIDATES = [
    Path("/usr/share/OVMF/OVMF_CODE_4M.fd"),
    Path("/usr/share/OVMF/OVMF_CODE.fd"),
    Path("/usr/share/ovmf/OVMF.fd"),
]

OVMF_VARS_CANDIDATES = [
    Path("/usr/share/OVMF/OVMF_VARS_4M.fd"),
    Path("/usr/share/OVMF/OVMF_VARS.fd"),
]

IRQ_SUMMARY_RE = re.compile(
    r"\[APIC\] IRQ summary: active=(\d+) mode=(\S+) lapic_timer=(\d+) pit_irq0=(\d+) "
    r"kbd=(\d+) mouse=(\d+) ata=(\d+) spurious=(\d+)"
)

SMP_TEST_RE = re.compile(
    r"\[TEST\] smp PASS: online=(\d+) total=(\d+) mode=(\S+) parity=OK stacks=OK "
    r"paranoid_gs=OK ipi_pongs=(\d+) bcast=OK timeout_ap=OK hostile_madt=4/4"
)

SMP_NMI_RE = re.compile(
    r"\[TEST\] smp_nmi PASS: online=(\d+) min_nmi=(\d+) total_nmi=(\d+) "
    r"all_gs_ok=1 post_ipi=OK leak=0 free_restored=(\d+)"
)

SMP_1E3A_RE = re.compile(
    r"\[TEST\] smp_1e3a PASS: online=(\d+) lockdep=5/5 mtx_cont=(\d+) "
    r"mmio_sd=OK range_global_sd=OK downgrade_vs_upgrade=OK leak=0"
)

SMP_LOCKS_RE = re.compile(
    r"\[TEST\] smp_locks PASS: online=(\d+) spin=(\d+)\(cont=(\d+)\) "
    r"irqspin=(\d+)\(cont=(\d+)\) mtx=(\d+)\(cont=(\d+)\) rank_check=OK leak=0"
)

SMP_SCHED_RE = re.compile(
    r"\[TEST\] smp_sched PASS: online=(\d+) all_cpus_ran=1 forced_mig=(\d+) "
    r"aff_kern=OK aff_user=OK xcpu_wake=8\(cont=(\d+)\) xcpu_reap=OK leak=0"
)

SMP_FPU_RE = re.compile(
    r"\[TEST\] smp_fpu PASS: mode=(\S+) avx=(\S+) migrations=(\d+) user_cpus_used=(\d+) leak=0"
)

SMP_TLB_RE = re.compile(
    r"\[TEST\] smp_tlb PASS: remote_unmap_pf=OK munmap_reuse_pf=OK rw_to_ro_pf=OK "
    r"concurrent_sd=(\d+) mmio_sd=OK leak=0"
)

SMP_STORM_RE = re.compile(
    r"\[TEST\] smp_storm PASS: online=(\d+) total_nmi=(\d+) min_nmi=(\d+) "
    r"nest_violations=0 locks=OK sd=(\d+) leak=0"
)

SMP_S0_RE = re.compile(
    r"\[TEST\] smp_s0 PASS: online=(\d+) s0_1_mutex_kill=OK s0_2_safe_kill=OK s0_3_kill_race=OK s0_4_tlb_quarantine=(\d+) s0_5_get_aff=OK s0_6_preempt=OK zombies=0 leak=0"
)


def qemu_debug_args(out):
    if os.environ.get("DIMON_QEMU_DEBUG") == "1" or os.environ.get("CI", "").lower() in ("1", "true", "yes"):
        return ["-d", "int,cpu_reset", "-D", str(out / "qemu-debug.log")]
    return []


def find_ovmf():
    code = next((p for p in OVMF_CODE_CANDIDATES if p.exists()), None)
    if code is None:
        raise FileNotFoundError(
            "OVMF firmware not found (install Debian/Ubuntu package 'ovmf'; "
            f"checked {', '.join(str(p) for p in OVMF_CODE_CANDIDATES)})"
        )
    vars_src = None
    if code.name == "OVMF_CODE_4M.fd":
        p = Path("/usr/share/OVMF/OVMF_VARS_4M.fd")
        if p.exists():
            vars_src = p
    elif code.name == "OVMF_CODE.fd":
        p = Path("/usr/share/OVMF/OVMF_VARS.fd")
        if p.exists():
            vars_src = p
    if vars_src is None and code.name != "OVMF.fd":
        vars_src = next((p for p in OVMF_VARS_CANDIDATES if p.exists()), None)
    return code, vars_src


def make_test_iso(kernel_elf, grub_cfg, out_dir, extra_cmdline):
    iso_root = out_dir / "iso"
    grub_dir = iso_root / "boot" / "grub"
    grub_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(kernel_elf, iso_root / "boot" / "dimon-kernel.elf")
    cfg = grub_cfg.read_text()
    if extra_cmdline:
        cfg = cfg.replace(
            "multiboot2 /boot/dimon-kernel.elf",
            f"multiboot2 /boot/dimon-kernel.elf {extra_cmdline}",
            1,
        )
    (grub_dir / "grub.cfg").write_text(cfg)
    iso = out_dir / "test.iso"
    r = subprocess.run(["grub-mkrescue", "-o", str(iso), str(iso_root)], capture_output=True, text=True)
    assert r.returncode == 0, f"grub-mkrescue failed:\n{r.stderr}"
    return iso


def read_ppm(path):
    raw = path.read_bytes()
    header, pixels = raw.split(b"\n255\n", 1)
    assert header == b"P6\n800 600", header
    return pixels


def pixel(data, x, y):
    pos = (y * WIDTH + x) * 3
    return tuple(data[pos:pos + 3])


def wait_for(predicate, timeout, description, serial_path=None):
    end = time.monotonic() + min(float(timeout), HARD_CASE_TIMEOUT)
    while time.monotonic() < end:
        if predicate():
            return
        time.sleep(0.05)
    tail = f"\n--- serial.log tail ---\n{read_serial_tail(serial_path)}" if serial_path else ""
    raise AssertionError(f"timeout waiting for {description}{tail}")


def get_qemu_version():
    r = subprocess.run(["qemu-system-x86_64", "--version"], capture_output=True, text=True, check=True)
    m = re.search(r"version\s+(\d+)\.(\d+)", r.stdout)
    assert m, f"Could not parse QEMU version: {r.stdout}"
    return (int(m.group(1)), int(m.group(2)))


class HMP:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(5)
        self.sock.connect(str(path))
        self._response()
        self.x = 400
        self.y = 300

    def _response(self):
        data = b""
        while b"(qemu)" not in data:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            data += chunk
        return data.decode(errors="replace")

    def cmd(self, text):
        self.sock.sendall((text + "\n").encode())
        reply = self._response()
        assert "unknown command" not in reply.lower(), reply
        return reply

    def key(self, key, delay=0.18):
        self.cmd(f"sendkey {key}")
        time.sleep(delay)

    def move_to(self, tx, ty):
        dx, dy = tx - self.x, ty - self.y
        while dx or dy:
            sx = max(-40, min(40, dx))
            sy = max(-40, min(40, dy))
            self.cmd(f"mouse_move {sx} {sy}")
            dx -= sx
            dy -= sy
            time.sleep(0.03)
        self.x, self.y = tx, ty
        time.sleep(0.10)

    def click(self, tx, ty):
        self.move_to(tx, ty)
        self.cmd("mouse_button 1")
        time.sleep(0.10)
        self.cmd("mouse_button 0")
        time.sleep(0.25)

    def screenshot(self, path):
        if path.exists():
            path.unlink()
        self.cmd(f"screendump {path}")
        wait_for(lambda: path.exists() and path.stat().st_size > 1000, 3, f"screendump {path.name}")
        return read_ppm(path)

    def close(self):
        self.sock.close()


def launch_qemu(root, iso, out, machine="pc", cpu="qemu64,+smep,+smap", smp="4",
                ovmf=False, wait_marker="Starting native C desktop"):
    for attempt in range(2):
        out.mkdir(parents=True, exist_ok=True)
        serial = out / "serial.log"
        monitor = out / "monitor.sock"
        qemu_log = out / "qemu.log"
        for p in (serial, monitor):
            if p.exists():
                p.unlink()

        cmd = ["qemu-system-x86_64", "-accel", "tcg", "-machine", machine, "-cpu", cpu, "-smp", str(smp)]
        if ovmf:
            ovmf_code, ovmf_vars_src = find_ovmf()
            if ovmf_vars_src is not None:
                ovmf_vars = out / "OVMF_VARS.fd"
                shutil.copy2(ovmf_vars_src, ovmf_vars)
                cmd += [
                    "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf_code}",
                    "-drive", f"if=pflash,format=raw,file={ovmf_vars}",
                ]
            else:
                cmd += ["-bios", str(ovmf_code)]

        cmd += [
            "-nic", "none",
            "-cdrom", str(iso),
            "-boot", "d", "-m", "256M", "-vga", "std", "-display", "none",
            "-serial", f"file:{serial}",
            "-monitor", f"unix:{monitor},server=on,wait=off",
            "-no-reboot",
        ] + qemu_debug_args(out)

        log_f = qemu_log.open("w")
        proc = subprocess.Popen(cmd, cwd=root, stdin=subprocess.DEVNULL, stdout=log_f, stderr=subprocess.STDOUT)
        wd = attach_watchdog(proc, serial, out.name, HARD_CASE_TIMEOUT)

        def wait_boot(pred, timeout, desc):
            end = time.monotonic() + min(float(timeout), HARD_CASE_TIMEOUT)
            while time.monotonic() < end:
                if pred():
                    return True
                if wd.timed_out:
                    log_f.close()
                    wd.stop()
                    wd.check()
                if proc.poll() is not None:
                    wd.stop()
                    ser = read_serial_tail(serial)
                    qlog = qemu_log.read_text(errors="replace") if qemu_log.exists() else ""
                    log_f.close()
                    if attempt == 0 and proc.returncode == -11 and "DimonOS-64 Native Bare-Metal Kernel" not in ser:
                        print(f"WARN QEMU 8.2 MTTCG segfaulted (rc=-11) during firmware boot before kernel start; retrying once...")
                        return False
                    raise AssertionError(
                        f"QEMU exited prematurely (rc={proc.returncode}) waiting for {desc}.\n"
                        f"--- qemu.log ---\n{qlog}\n--- serial.log tail ---\n{ser}"
                    )
                time.sleep(0.08)
            wd.stop()
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
            log_f.close()
            ser = read_serial_tail(serial)
            qlog = qemu_log.read_text(errors="replace") if qemu_log.exists() else ""
            raise AssertionError(f"timeout waiting for {desc}:\n--- qemu.log ---\n{qlog}\n--- serial.log tail ---\n{ser}")

        timeout_boot = 90 if ovmf else 45
        if not wait_boot(monitor.exists, 10, "monitor socket"):
            continue
        if wait_marker and not wait_boot(
            lambda: serial.exists() and wait_marker in serial.read_text(errors="replace"),
            timeout_boot,
            wait_marker,
        ):
            continue
        return proc, log_f, serial, monitor, qemu_log
    raise AssertionError("unreachable")


def shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label):
    try:
        hmp.key("f1", delay=0.25)
        hmp.key("x", delay=0.25)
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
        log_f.close()
        stop_watchdog(proc)

    assert proc.returncode == 0, f"[{label}] QEMU exit rc={proc.returncode}"
    serial_text = serial.read_text(errors="replace")
    qemu_text = qemu_log.read_text(errors="replace") if qemu_log.exists() else ""
    assert "KERNEL PANIC" not in serial_text, f"[{label}] unexpected panic:\n{serial_text}"
    assert "Shutdown requested; final frame flushed." in serial_text, serial_text
    assert "Requesting QEMU ACPI power-off." in serial_text, serial_text
    return serial_text, qemu_text


def parse_irq_summary(serial_text, label):
    m = IRQ_SUMMARY_RE.search(serial_text)
    assert m, f"[{label}] Missing [APIC] IRQ summary in serial output:\n{serial_text[-2000:]}"
    return {
        "active": int(m.group(1)),
        "mode": m.group(2),
        "lapic_timer": int(m.group(3)),
        "pit_irq0": int(m.group(4)),
        "kbd": int(m.group(5)),
        "mouse": int(m.group(6)),
        "ata": int(m.group(7)),
        "spurious": int(m.group(8)),
    }


def check_x2apic_expectation(stats, qemu_text, requested_x2apic, qemu_ver, require_x2apic, label):
    if not requested_x2apic:
        assert stats["mode"] == "xAPIC", f"[{label}] expected xAPIC, got {stats}"
        return "xAPIC", False
    tcg_stripped = "TCG doesn't support requested feature: CPUID.01H:ECX.x2apic" in qemu_text
    if tcg_stripped:
        if require_x2apic or qemu_ver >= (9, 0):
            raise AssertionError(
                f"[{label}] x2APIC required (QEMU {qemu_ver[0]}.{qemu_ver[1]}, require={require_x2apic}) "
                f"but QEMU TCG stripped CPUID.01H:ECX.x2apic"
            )
        assert stats["mode"] == "xAPIC", f"[{label}] TCG stripped x2apic, expected xAPIC fallback: {stats}"
        return f"QEMU {qemu_ver[0]}.{qemu_ver[1]} TCG lacks x2apic", True
    if stats["mode"] != "x2APIC":
        raise AssertionError(
            f"[{label}] QEMU {qemu_ver[0]}.{qemu_ver[1]} exposed x2APIC, but kernel stayed in {stats['mode']}!"
        )
    return "x2APIC", False


def verify_desktop_responsive(hmp, out, label):
    time.sleep(0.4)
    # Click Calculator desktop icon at (50, 70) to prove PS/2 mouse + desktop responsiveness.
    hmp.click(50, 70)
    wait_for(
        lambda: pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE,
        5,
        f"[{label}] Calculator window via IOAPIC mouse click",
    )


def run_smp_selftest_case(root, iso, out, label, machine, smp, expect_online,
                          cpu="qemu64,+smep,+smap", ovmf=False,
                          qemu_ver=(8, 2), require_x2apic=False):
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine=machine, cpu=cpu, smp=smp, ovmf=ovmf
    )
    hmp = HMP(monitor)
    try:
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, qemu_text = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    stats = parse_irq_summary(serial_text, label)
    assert stats["active"] == 1, stats
    assert stats["lapic_timer"] > 0, stats
    assert stats["pit_irq0"] == 0, stats
    assert stats["kbd"] > 0 and stats["mouse"] > 0, stats
    assert stats["spurious"] == 0, stats

    m = SMP_TEST_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp PASS marker:\n{serial_text}"
    got_online = int(m.group(1))
    got_total = int(m.group(2))
    got_mode = m.group(3)
    got_pongs = int(m.group(4))
    assert got_online == expect_online, f"[{label}] expected online={expect_online}, got {got_online}:\n{serial_text}"
    assert got_pongs == (expect_online - 1) * 32, f"[{label}] expected {(expect_online - 1) * 32} pongs, got {got_pongs}"
    assert "PML4[0]       @ 0x0000000000000000  ---  (UNMAPPED)" in serial_text, serial_text

    mode_note, skipped = check_x2apic_expectation(
        stats, qemu_text, "+x2apic" in cpu, qemu_ver, require_x2apic, label
    )
    if skipped:
        print(
            f"SKIP {label} (machine={machine} fw={'OVMF' if ovmf else 'BIOS'} smp={smp} "
            f"reason={mode_note}; xAPIC fallback verified online={got_online}/{got_total} pongs={got_pongs})"
        )
    else:
        assert got_mode == mode_note, f"[{label}] smp mode {got_mode} != IRQ summary mode {mode_note}"
        print(
            f"PASS {label} (machine={machine} fw={'OVMF' if ovmf else 'BIOS'} smp={smp} "
            f"mode={got_mode} online={got_online}/{got_total} pongs={got_pongs} desktop=OK)"
        )


def run_smp_nmi_case(root, kernel_elf, grub_cfg, out):
    label = "smp_nmi_q35_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=smp_nmi")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4",
        ovmf=False, wait_marker="[TEST] smp_nmi_ready online=4",
    )
    hmp = HMP(monitor)
    try:
        # Deliver two hardware NMIs to ALL 4 vCPUs while BSP executes Ring 3 user
        # processes (NMISPIN.ELF + WORKERA.ELF) and APs idle in Ring 0.
        time.sleep(0.15)
        hmp.cmd("nmi")
        time.sleep(0.20)
        hmp.cmd("nmi")
        wait_for(
            lambda: "Starting native C desktop" in serial.read_text(errors="replace"),
            30,
            f"[{label}] desktop start after smp_nmi",
        )
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    m = SMP_NMI_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_nmi PASS marker:\n{serial_text}"
    online = int(m.group(1))
    min_nmi = int(m.group(2))
    total_nmi = int(m.group(3))
    assert online == 4 and min_nmi >= 1 and total_nmi >= 4, (online, min_nmi, total_nmi)
    print(f"PASS {label} (online={online} min_nmi={min_nmi} total_nmi={total_nmi} all_gs_ok=1 post_ipi=OK leak=0 desktop=OK)")


def run_smp_fail_ap_nmi_case(root, kernel_elf, grub_cfg, out):
    """S0.1: Force AP 1 to fail parity -> parked via INIT -> deliver HMP NMI to all CPUs."""
    label = "smp_fail_ap_parked_nmi"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "smp_fail_ap=1 test=smp_nmi")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4",
        ovmf=False, wait_marker="[TEST] smp_nmi_ready online=3",
    )
    hmp = HMP(monitor)
    try:
        time.sleep(0.15)
        hmp.cmd("nmi")
        time.sleep(0.20)
        hmp.cmd("nmi")
        wait_for(
            lambda: "Starting native C desktop" in serial.read_text(errors="replace"),
            30,
            f"[{label}] desktop start after NMI with parked failed AP",
        )
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    assert "selftest injected parity failure (S0.1)" in serial_text, serial_text
    assert "parked via INIT, marked FAILED" in serial_text, serial_text
    assert "online=3/4" in serial_text and "failed=1" in serial_text, serial_text
    m = SMP_NMI_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_nmi PASS marker:\n{serial_text}"
    online = int(m.group(1))
    min_nmi = int(m.group(2))
    total_nmi = int(m.group(3))
    assert online == 3 and min_nmi >= 1 and total_nmi >= 3, (online, min_nmi, total_nmi)
    print(f"PASS {label} (failed_ap1_parked_via_INIT=OK online={online}/4 min_nmi={min_nmi} total_nmi={total_nmi} no_triple_fault=OK desktop=OK)")


def run_panic_smp_case(root, kernel_elf, grub_cfg, out):
    """S0.6: Trigger panic on AP 1 while BSP + APs 2..3 spin busy; verify 1 report,
    all CPUs halted with IF=0, red panic FB drawn, and survival of subsequent NMIs."""
    label = "panic_smp_q35_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=panic_smp")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4",
        ovmf=False, wait_marker="System halted.",
    )
    hmp = HMP(monitor)
    try:
        time.sleep(0.3)
        # Deliver additional NMIs after panic stop to verify stopped CPUs survive cleanly.
        hmp.cmd("nmi")
        time.sleep(0.1)
        hmp.cmd("nmi")
        time.sleep(0.1)
        regs = hmp.cmd("info registers -a")
        # Verify panic red framebuffer background (0x7F, 0x1D, 0x1D) was rendered.
        ppm = hmp.screenshot(out / "panic.ppm")
        bg_px = pixel(ppm, 10, 10)
        assert bg_px == (0x7F, 0x1D, 0x1D), f"[{label}] expected red panic FB pixel, got {bg_px}"
        hmp.cmd("quit")
    finally:
        hmp.close()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)

    serial_text = serial.read_text(errors="replace")
    assert serial_text.count("*** KERNEL PANIC") == 1, f"[{label}] expected exactly 1 panic banner:\n{serial_text}"
    assert serial_text.count("System halted.") == 1, f"[{label}] expected exactly 1 'System halted.':\n{serial_text}"
    assert "CPU    : index=1 apic_id=1 (stopped 3/3 other online CPUs)" in serial_text, serial_text
    assert "selftest panic_smp triggered on AP cpu=1 apic_id=1" in serial_text, serial_text

    # Verify all 4 vCPUs are halted with IF=0 in QEMU HMP register dump.
    cpu_blocks = re.split(r"(?=CPU#\d+)", regs)
    checked = 0
    for blk in cpu_blocks:
        cm = re.match(r"CPU#(\d+)", blk)
        if not cm:
            continue
        checked += 1
        assert "HLT=1" in blk, f"[{label}] CPU#{cm.group(1)} is NOT halted:\n{blk}"
        em = re.search(r"[ER]FL=([0-9a-fA-F]+)", blk)
        assert em, f"[{label}] could not parse RFL/EFL for CPU#{cm.group(1)}:\n{blk}"
        efl = int(em.group(1), 16)
        assert (efl & 0x200) == 0, f"[{label}] CPU#{cm.group(1)} still has IF=1 (RFL=0x{efl:X})"
    assert checked == 4, f"[{label}] expected 4 CPUs in info registers -a, found {checked}:\n{regs}"
    print(f"PASS {label} (reports=1 stopped=3/3 all_4_cpus_HLT_IF0=OK post_panic_nmi=OK panic_fb=OK)")


def run_smp_1e3a_case(root, kernel_elf, grub_cfg, out):
    """1E-3a: Verify lockdep (rank/recursion/sleep/non-owner), ticket spinlocks + sleeping
    mutexes, and cross-CPU TLB shootdown (MMIO unmap, large/global range, downgrade vs upgrade)."""
    label = "smp_1e3a_q35_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=smp_1e3a")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4", ovmf=False
    )
    hmp = HMP(monitor)
    try:
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    m = SMP_1E3A_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_1e3a PASS marker:\n{serial_text}"
    online = int(m.group(1))
    mtx_cont = int(m.group(2))
    assert online == 4 and mtx_cont > 0, (online, mtx_cont)
    print(f"PASS {label} (online={online} lockdep=5/5 mtx_cont={mtx_cont} mmio_sd=OK range_global_sd=OK downgrade_vs_upgrade=OK leak=0 desktop=OK)")


def run_smp_locks_case(root, kernel_elf, grub_cfg, out):
    """I.1: 4-CPU lock torture (SpinLock, spin_lock_irqsave, Mutex) + rank violation check."""
    label = "smp_locks_q35_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=smp_locks")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4", ovmf=False
    )
    hmp = HMP(monitor)
    try:
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    m = SMP_LOCKS_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_locks PASS marker:\n{serial_text}"
    online = int(m.group(1))
    assert online == 4 and int(m.group(2)) == 6000 and int(m.group(4)) == 6000 and int(m.group(6)) == 1200, m.groups()
    assert int(m.group(7)) > 0, f"[{label}] expected mutex contention > 0: {m.group(0)}"
    print(
        f"PASS {label} (online={online} spin={m.group(2)}[cont={m.group(3)}] "
        f"irqspin={m.group(4)}[cont={m.group(5)}] mtx={m.group(6)}[cont={m.group(7)}] "
        f"rank_check=OK leak=0 desktop=OK)"
    )


def run_smp_sched_case(root, kernel_elf, grub_cfg, out):
    """I.2: SMP scheduler spread, forced migration, kernel+user affinity, cross-CPU wake & reap."""
    label = "smp_sched_q35_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=smp_sched")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4", ovmf=False
    )
    hmp = HMP(monitor)
    try:
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    assert "[USER] smp_aff PASS (narrow=OK cpu_check=OK widen_eperm=OK efault=OK)" in serial_text, serial_text
    assert re.search(r"\[USER\] Process pid=\d+ \(SMPAFF\.ELF\) exited \(code=0\)", serial_text), serial_text
    m = SMP_SCHED_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_sched PASS marker:\n{serial_text}"
    online, migs, xcont = int(m.group(1)), int(m.group(2)), int(m.group(3))
    assert online == 4 and migs >= 6 and xcont >= 8, (online, migs, xcont)
    print(
        f"PASS {label} (online={online} all_cpus_ran=1 forced_mig={migs} "
        f"aff_kern=OK aff_user=OK xcpu_wake=8[cont={xcont}] xcpu_reap=OK leak=0 desktop=OK)"
    )


def run_smp_fpu_case(root, kernel_elf, grub_cfg, out):
    """I.4: User x87/SSE/AVX register isolation under repeated forced cross-CPU migrations."""
    label = "smp_fpu_broadwell_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=smp_fpu")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="Broadwell", smp="4", ovmf=False
    )
    hmp = HMP(monitor)
    try:
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    assert "[FPU-MIG] PASS (x87=OK sse=OK avx=ON mxcsr=OK)" in serial_text, serial_text
    assert "[FPU-B] PASS (x87=OK sse=OK avx=ON mxcsr=OK)" in serial_text, serial_text
    assert "[FPU-MIG] FAIL" not in serial_text and "[FPU-B] FAIL" not in serial_text, serial_text
    m = SMP_FPU_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_fpu PASS marker:\n{serial_text}"
    mode, avx, migs, cpus_used = m.group(1), m.group(2), int(m.group(3)), int(m.group(4))
    assert mode == "XSAVE" and avx == "ON" and migs >= 6 and cpus_used >= 2, m.groups()
    print(
        f"PASS {label} (mode={mode} avx={avx} forced_migrations={migs} "
        f"user_cpus_used={cpus_used} x87+sse+avx+mxcsr=OK leak=0 desktop=OK)"
    )


def run_smp_tlb_case(root, kernel_elf, grub_cfg, out):
    """I.5: Cross-CPU TLB shootdown torture (live unmap fault, munmap+reuse, RW->RO, concurrent, MMIO)."""
    label = "smp_tlb_q35_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=smp_tlb")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4", ovmf=False
    )
    hmp = HMP(monitor)
    try:
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    assert "[TLB-RD] FAIL" not in serial_text and "[TLB-UNMAP] FAIL" not in serial_text, serial_text
    assert re.search(
        r"\[USER\] Process pid=\d+ \(TLBRD\.ELF\) killed by exception 14 \(Page Fault \(#PF\)\).*CR2=0x80000000",
        serial_text,
    ), serial_text
    assert re.search(
        r"\[USER\] Process pid=\d+ \(TLBUNMAP\.ELF\) killed by exception 14 \(Page Fault \(#PF\)\)",
        serial_text,
    ), serial_text
    assert re.search(
        r"\[USER\] Process pid=\d+ \(TLBWR\.ELF\) killed by exception 14 \(Page Fault \(#PF\)\).*Err=0x7.*CR2=0x80000000",
        serial_text,
    ), serial_text
    m = SMP_TLB_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_tlb PASS marker:\n{serial_text}"
    conc_sd = int(m.group(1))
    assert conc_sd >= 192, f"[{label}] expected >=192 concurrent shootdowns, got {conc_sd}"
    print(
        f"PASS {label} (remote_unmap_pf=OK munmap_reuse_pf=OK rw_to_ro_pf=OK "
        f"concurrent_sd={conc_sd} mmio_sd=OK leak=0 desktop=OK)"
    )


def run_smp_storm_case(root, kernel_elf, grub_cfg, out):
    """I.6: Repeated HMP NMI storm during concurrent 4-CPU lock torture + TLB shootdowns."""
    label = "smp_storm_q35_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=smp_storm")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4",
        ovmf=False, wait_marker="[TEST] smp_storm_ready online=4",
    )
    hmp = HMP(monitor)
    try:
        for _ in range(6):
            time.sleep(0.15)
            hmp.cmd("nmi")
        wait_for(
            lambda: "Starting native C desktop" in serial.read_text(errors="replace"),
            45,
            f"[{label}] desktop start after smp_storm",
            serial_path=serial,
        )
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    m = SMP_STORM_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_storm PASS marker:\n{serial_text}"
    online, total_nmi, min_nmi, sd = (int(m.group(i)) for i in range(1, 5))
    assert online == 4 and min_nmi >= 3 and total_nmi >= 12 and sd > 0, (online, total_nmi, min_nmi, sd)
    print(
        f"PASS {label} (online={online} total_nmi={total_nmi} min_nmi={min_nmi} "
        f"nest_violations=0 locks=OK sd={sd} leak=0 desktop=OK)"
    )


def run_smp_s0_case(root, kernel_elf, grub_cfg, out):
    """Step 0 (1E-3 review fixes): sleeping-mutex kill safety and SMP hardening checks."""
    label = "smp_s0_q35_4cpu"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", "test=smp_s0")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(
        root, iso, out, machine="q35", cpu="qemu64,+smep,+smap", smp="4", ovmf=False
    )
    hmp = HMP(monitor)
    try:
        verify_desktop_responsive(hmp, out, label)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        stop_watchdog(proc)
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    assert "[USER] smp_aff PASS (bit63=OK efault=OK)" in serial_text, serial_text
    assert "[USER] smp_aff FAIL" not in serial_text, serial_text
    assert re.search(r"\[USER\] Process pid=\d+ \(SMPAFF\.ELF\) exited \(code=0\)", serial_text), serial_text
    m = SMP_S0_RE.search(serial_text)
    assert m, f"[{label}] Missing [TEST] smp_s0 PASS marker:\n{serial_text}"
    online = int(m.group(1))
    q_delta = int(m.group(2))
    assert online == 4 and q_delta == 10, (online, q_delta, m.groups())
    print(f"PASS {label} ({m.group(0)} desktop=OK)")


def run_release_smp_checks(root, grub_cfg, out):
    rel_elf = root / "dimon-kernel.elf"
    assert rel_elf.exists(), f"missing release kernel {rel_elf}"
    nm = subprocess.run(["nm", str(rel_elf)], capture_output=True, text=True, check=True)
    for forbidden in ("selftest_smp", "selftest_smp_nmi", "selftest_panic_smp",
                      "selftest_smp_1e3a", "selftest_smp_locks", "selftest_smp_sched",
                      "selftest_smp_fpu", "selftest_smp_tlb", "selftest_smp_storm",
                      "selftest_smp_s0", "selftest_s0_1_mutex_kill", "selftest_s0_2_safe_kill",
                      "selftest_s0_3_sched_kill_race", "selftest_s03_force_zombie",
                      "selftest_s0_4_tlb_quarantine", "vmm_tlb_selftest_set_inject",
                      "selftest_s0_5_get_affinity", "g_selftest_get_aff_or_mask",
                      "selftest_s0_6_preempt_latency",
                      "lockdep_expect_violation",
                      "smp_test_unresponsive_ap", "smp_set_selftest_fail_ap",
                      "smp_trigger_selftest_panic"):
        assert forbidden not in nm.stdout, f"release ELF contains selftest symbol {forbidden}"

    for label, cmdline, expect_online in [
        ("release_smp_off", "smp=off", 1),
        ("release_maxcpus2", "maxcpus=2", 2),
    ]:
        case_out = out / label
        iso = make_test_iso(rel_elf, grub_cfg, case_out / "iso_build", cmdline)
        proc, log_f, serial, monitor, qemu_log = launch_qemu(
            root, iso, case_out, machine="pc", cpu="qemu64,+smep,+smap", smp="4"
        )
        hmp = HMP(monitor)
        try:
            verify_desktop_responsive(hmp, case_out, label)
        except Exception:
            hmp.close()
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=3)
            log_f.close()
            raise
        serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
        assert f"online={expect_online}/4" in serial_text, serial_text
        assert "[TEST]" not in serial_text, f"[{label}] release kernel printed selftest output!"
    print("PASS release_smp_checks (0 SMP selftest symbols; release smp=off=1/4, maxcpus=2=2/4, desktop=OK)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    args = ap.parse_args()

    root = Path(__file__).resolve().parents[1]
    build = (root / args.build_dir).resolve()
    kernel_elf = build / "dimon-kernel.elf"
    grub_cfg = root / "arch" / "x86" / "grub.cfg"
    assert kernel_elf.exists(), f"missing {kernel_elf}"
    assert grub_cfg.exists(), f"missing {grub_cfg}"

    qemu_ver = get_qemu_version()
    require_x2apic = os.environ.get("DIMON_REQUIRE_X2APIC", "").lower() in ("1", "true", "yes")

    out_base = build / "smp"
    if out_base.exists():
        shutil.rmtree(out_base)
    out_base.mkdir(parents=True, exist_ok=True)

    # 1. Release binary checks (0 selftest symbols + release smp=off & maxcpus=2).
    run_release_smp_checks(root, grub_cfg, out_base / "release")

    # Build reusable selftest ISOs once.
    iso_smp = make_test_iso(kernel_elf, grub_cfg, out_base / "iso_smp", "test=smp")
    iso_smp_off = make_test_iso(kernel_elf, grub_cfg, out_base / "iso_smp_off", "smp=off test=smp")
    iso_maxcpus2 = make_test_iso(kernel_elf, grub_cfg, out_base / "iso_maxcpus2", "maxcpus=2 test=smp")

    # 2. Full matrix: -smp 1, 2, 4, 8 on -machine pc and q35, BIOS and OVMF.
    for machine in ("pc", "q35"):
        for ovmf in (False, True):
            fw = "ovmf" if ovmf else "bios"
            for ncpu in (1, 2, 4, 8):
                label = f"{machine}_{fw}_smp{ncpu}"
                run_smp_selftest_case(
                    root, iso_smp, out_base / label, label,
                    machine=machine, smp=str(ncpu), expect_online=ncpu,
                    ovmf=ovmf, qemu_ver=qemu_ver, require_x2apic=require_x2apic,
                )

    # 3. -smp 4,maxcpus=8: only 4 enabled CPUs must start.
    for machine in ("pc", "q35"):
        label = f"{machine}_bios_smp4_maxcpus8"
        run_smp_selftest_case(
            root, iso_smp, out_base / label, label,
            machine=machine, smp="4,maxcpus=8", expect_online=4,
            ovmf=False, qemu_ver=qemu_ver, require_x2apic=require_x2apic,
        )

    # 4. Release cmdline overrides (smp=off and maxcpus=2) with test=smp.
    run_smp_selftest_case(
        root, iso_smp_off, out_base / "cmdline_smp_off", "cmdline_smp_off",
        machine="pc", smp="4", expect_online=1,
        ovmf=False, qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )
    run_smp_selftest_case(
        root, iso_maxcpus2, out_base / "cmdline_maxcpus2", "cmdline_maxcpus2",
        machine="q35", smp="4", expect_online=2,
        ovmf=False, qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )

    # 5. Multi-CPU paranoid NMI stress while BSP runs Ring 3 user processes.
    run_smp_nmi_case(root, kernel_elf, grub_cfg, out_base / "smp_nmi")

    # 5b. S0.1: Failed AP parity rejection -> parked via INIT -> HMP NMI to all CPUs survives cleanly.
    run_smp_fail_ap_nmi_case(root, kernel_elf, grub_cfg, out_base / "smp_fail_ap_nmi")

    # 5c. S0.6: SMP-safe panic triggered on AP 1 while BSP + APs 2..3 spin busy.
    run_panic_smp_case(root, kernel_elf, grub_cfg, out_base / "panic_smp")

    # 5d. 1E-3a: Lockdep, sleeping mutexes, and cross-CPU TLB shootdown (MMIO, range/global, downgrade vs upgrade).
    run_smp_1e3a_case(root, kernel_elf, grub_cfg, out_base / "smp_1e3a")

    # 5e. 1E-3b (I.1, I.2, I.4, I.5, I.6): Full 4-CPU SMP torture suites.
    run_smp_locks_case(root, kernel_elf, grub_cfg, out_base / "smp_locks")
    run_smp_sched_case(root, kernel_elf, grub_cfg, out_base / "smp_sched")
    run_smp_fpu_case(root, kernel_elf, grub_cfg, out_base / "smp_fpu")
    run_smp_tlb_case(root, kernel_elf, grub_cfg, out_base / "smp_tlb")
    run_smp_storm_case(root, kernel_elf, grub_cfg, out_base / "smp_storm")
    run_smp_s0_case(root, kernel_elf, grub_cfg, out_base / "smp_s0")

    # 6. x2APIC SMP (-smp 4 +x2apic) on q35 BIOS and q35 OVMF.
    for ovmf in (False, True):
        fw = "ovmf" if ovmf else "bios"
        label = f"q35_{fw}_smp4_x2apic"
        run_smp_selftest_case(
            root, iso_smp, out_base / label, label,
            machine="q35", smp="4", expect_online=4,
            cpu="qemu64,+smep,+smap,+x2apic", ovmf=ovmf,
            qemu_ver=qemu_ver, require_x2apic=require_x2apic,
        )

    print(f"QEMU Phase 1E-2 SMP AP bringup regressions: PASS ({out_base})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
