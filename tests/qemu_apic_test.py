#!/usr/bin/env python3
"""Phase 1E-1 ACPI, MMIO/PAT, LAPIC, IOAPIC, and Timer regression suite.

Verifies:
  1. -machine pc (BIOS, default CPU) + test=acpi_apic:
     - PAT MSR, WC LFB, RAM-only HHDM (MMIO holes unmapped), vmm_map_mmio guard & negative checks
     - Crafted hostile ACPI tables (RSDP, XSDT/RSDT, MADT, HPET: bad sig/checksum/ext-checksum,
       length overflow, zero-length/truncated MADT entries, bad IOAPIC/ISO/LINT, valid x2APIC Type 9/10)
     - 8259 PICs completely masked (0xFF/0xFF), HPET-calibrated LAPIC timer driving preemption
     - IOAPIC PS/2 mouse click + PS/2 keyboard clean ACPI S5 shutdown
  2. -machine pc (BIOS, -cpu qemu64,+smep,+smap,+x2apic):
     - Activates x2APIC when CPUID reports it, or cleanly operates in xAPIC MMIO when TCG strips x2apic
  3. -machine pc,hpet=off (BIOS):
     - PIT Channel 2 LAPIC timer calibration fallback (no HPET table)
  4. -machine pc (BIOS) + disposable writable FAT16 disk:
     - Write + reboot persistence + IOAPIC ATA IRQ 14 delivered (ata > 0, pit_irq0 == 0)
  5. -machine q35 (BIOS) + -device isa-ide + disposable writable FAT16 disk:
     - Write + reboot persistence + IOAPIC ATA IRQ 14 + keyboard + mouse + LAPIC timer
  6. -machine q35 (BIOS, -cpu qemu64,+smep,+smap,+x2apic):
     - q35 with +x2apic + mouse + keyboard + clean ACPI S5 shutdown
  7. -machine pc (OVMF UEFI) and -machine q35 (OVMF UEFI, without & with +x2apic):
     - ACPI 2.0 XSDT (MB2 Tag 15), MADT, HPET calibration, IOAPIC mouse + keyboard, ACPI S5 shutdown
"""

import argparse
import os
import re
import shutil
import socket
import struct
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


def wait_for(predicate, timeout, description):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if predicate():
            return
        time.sleep(0.05)
    raise AssertionError(f"timeout waiting for {description}")


def fat_read_file(img, name83):
    bps, spc, rsv, nf, nroot, tot, spf = struct.unpack_from("<HBHBHHxH", img, 11)
    if tot == 0:
        tot = struct.unpack_from("<I", img, 32)[0]
    root_off = (rsv + nf * spf) * bps
    root_sz = ((nroot * 32 + bps - 1) // bps) * bps
    data_off = root_off + root_sz
    fat_off = rsv * bps
    for i in range(nroot):
        e = img[root_off + i * 32:root_off + (i + 1) * 32]
        if e[0] == 0:
            break
        if e[0] == 0xE5 or (e[11] & 0x0F) == 0x0F:
            continue
        if e[:11] == name83:
            clu = struct.unpack_from("<H", e, 26)[0]
            size = struct.unpack_from("<I", e, 28)[0]
            out = bytearray()
            while 2 <= clu < 0xFFF8 and len(out) < size:
                off = data_off + (clu - 2) * spc * bps
                out.extend(img[off:off + spc * bps])
                clu = struct.unpack_from("<H", img, fat_off + clu * 2)[0]
            return bytes(out[:size])
    return None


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


def launch_qemu(root, iso, out, machine="pc", cpu="qemu64,+smep,+smap", ovmf=False, disk=None):
    out.mkdir(parents=True, exist_ok=True)
    serial = out / "serial.log"
    monitor = out / "monitor.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    cmd = ["qemu-system-x86_64", "-accel", "tcg", "-machine", machine, "-cpu", cpu]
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

    cmd += ["-cdrom", str(iso)]
    if disk is not None:
        if machine.startswith("q35"):
            cmd += [
                "-device", "isa-ide,id=isaide",
                "-drive", f"file={disk},format=raw,if=none,id=d0,file.locking=off",
                "-device", "ide-hd,drive=d0,bus=isaide.0,unit=0",
            ]
        else:
            cmd += ["-drive", f"file={disk},format=raw,index=0,media=disk,file.locking=off"]

    cmd += [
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
                return
            if wd.timed_out:
                log_f.close()
                wd.stop()
                wd.check()
            if proc.poll() is not None:
                wd.stop()
                ser = read_serial_tail(serial)
                qlog = qemu_log.read_text(errors="replace") if qemu_log.exists() else ""
                log_f.close()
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
        raise AssertionError(f"timeout waiting for {desc}:\n--- serial.log tail ---\n{ser}")

    timeout_boot = 60 if ovmf else 40
    wait_boot(monitor.exists, 10, "monitor socket")
    wait_boot(
        lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
        timeout_boot,
        "desktop start marker",
    )
    return proc, log_f, serial, monitor, qemu_log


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


def get_qemu_version():
    r = subprocess.run(["qemu-system-x86_64", "--version"], capture_output=True, text=True, check=True)
    m = re.search(r"version\s+(\d+)\.(\d+)", r.stdout)
    assert m, f"Could not parse QEMU version: {r.stdout}"
    return (int(m.group(1)), int(m.group(2)))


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


def run_interactive_case(root, iso, out, label, machine="pc", cpu="qemu64,+smep,+smap",
                         ovmf=False, expect_calib="HPET", expect_selftest=False,
                         qemu_ver=(8, 2), require_x2apic=False):
    proc, log_f, serial, monitor, qemu_log = launch_qemu(root, iso, out, machine=machine, cpu=cpu, ovmf=ovmf)
    hmp = HMP(monitor)
    try:
        time.sleep(0.5)
        # Click Calculator desktop icon at (50, 70) -> proves PS/2 mouse IRQ 12 via IOAPIC.
        hmp.click(50, 70)
        wait_for(
            lambda: pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE,
            5,
            f"[{label}] Calculator window via IOAPIC mouse click",
        )
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        raise

    serial_text, qemu_text = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    stats = parse_irq_summary(serial_text, label)
    assert stats["active"] == 1, stats
    assert stats["lapic_timer"] > 0, stats
    assert stats["pit_irq0"] == 0, stats
    assert stats["kbd"] > 0, stats
    assert stats["mouse"] > 0, stats
    assert stats["spurious"] == 0, stats
    assert f"LAPIC timer calibrated via {expect_calib}:" in serial_text, serial_text
    assert "HHDM(LAPIC)   @ 0xFFFF8800FEE00000  ---  (UNMAPPED)" in serial_text, serial_text
    assert "LFB(MMIO)" in serial_text and "PAT=WC)" in serial_text, serial_text
    if ovmf:
        assert "RSDP rev=2 (MB2 Tag 15) -> XSDT" in serial_text, serial_text
    if expect_selftest:
        assert "[TEST] acpi_apic PASS: mmio_pat=OK" in serial_text, serial_text
        assert "pic_masked=0xFF/0xFF" in serial_text, serial_text
        assert "pit_irq0=0" in serial_text, serial_text

    mode_note, skipped = check_x2apic_expectation(
        stats, qemu_text, "+x2apic" in cpu, qemu_ver, require_x2apic, label
    )
    if skipped:
        print(
            f"SKIP {label} (machine={machine} fw={'OVMF' if ovmf else 'BIOS'} reason={mode_note}; "
            f"xAPIC fallback worked: timer={stats['lapic_timer']} kbd={stats['kbd']} mouse={stats['mouse']})"
        )
    else:
        print(
            f"PASS {label} (machine={machine} fw={'OVMF' if ovmf else 'BIOS'} mode={mode_note} "
            f"calib={expect_calib} timer={stats['lapic_timer']} kbd={stats['kbd']} mouse={stats['mouse']} pit0=0)"
        )


def run_pic_fallback_case(root, kernel_elf, grub_cfg, out, fault_name):
    label = f"pic_fallback_{fault_name}"
    iso = make_test_iso(kernel_elf, grub_cfg, out / "iso_build", f"apic_fail={fault_name}")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(root, iso, out, machine="pc", cpu="qemu64,+smep,+smap")
    hmp = HMP(monitor)
    try:
        time.sleep(0.5)
        # Prove keyboard IRQ 1 works through restored LAPIC Virtual Wire LINT0 -> opens Calculator.
        hmp.key("1", delay=0.5)
        wait_for(
            lambda: pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE,
            5,
            f"[{label}] Calculator window via PIC keyboard IRQ 1",
        )
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        raise

    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, label)
    assert "Restored LAPIC virtual wire mode" in serial_text, serial_text
    assert "Hardware initialized (PIC fallback, IDT, PIT 1000Hz" in serial_text, serial_text
    assert f"[TEST] apic_fallback PASS: fault={fault_name}" in serial_text, serial_text
    stats = parse_irq_summary(serial_text, label)
    assert stats["active"] == 0 and stats["mode"] == "PIC", stats
    assert stats["pit_irq0"] >= 1000, f"[{label}] expected >=1000 PIT ticks, got {stats}"
    assert stats["lapic_timer"] == 0, stats
    assert stats["kbd"] > 0, stats
    print(
        f"PASS {label} (virtual_wire=OK mode=PIC pit_irq0={stats['pit_irq0']} "
        f"kbd={stats['kbd']} lapic_timer=0)"
    )


def run_release_ignores_fault_case(root, grub_cfg, out):
    rel_elf = root / "dimon-kernel.elf"
    assert rel_elf.exists(), f"missing release kernel {rel_elf}"
    nm = subprocess.run(["nm", str(rel_elf)], capture_output=True, text=True, check=True)
    for forbidden in ("apic_set_fault_inject", "selftest_acpi_apic", "acpi_test_map_window"):
        assert forbidden not in nm.stdout, f"release ELF contains selftest symbol {forbidden}"

    iso = make_test_iso(rel_elf, grub_cfg, out / "iso_build", "apic_fail=calib")
    proc, log_f, serial, monitor, qemu_log = launch_qemu(root, iso, out, machine="pc", cpu="qemu64,+smep,+smap")
    hmp = HMP(monitor)
    time.sleep(0.5)
    serial_text, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, "release_ignore_apic_fail")
    stats = parse_irq_summary(serial_text, "release_ignore_apic_fail")
    assert stats["active"] == 1 and stats["mode"] in ("xAPIC", "x2APIC"), stats
    assert stats["pit_irq0"] == 0 and stats["lapic_timer"] > 0, stats
    print("PASS release_ignore_apic_fail (release ELF has 0 APIC selftest symbols and ignores apic_fail=calib)")


def run_ata_persistence_case(root, iso, out, machine):
    label = f"{machine}_bios_ata_persist"
    out.mkdir(parents=True, exist_ok=True)
    disk = out / f"{machine}-data.img"
    if disk.exists():
        disk.unlink()
    snake_app = root / "build" / "apps" / "SNAKE.APP"
    assert snake_app.exists(), snake_app
    subprocess.run(
        [str(root / "dimon-mkiso"), "-o", str(disk), f"{snake_app}:SNAKE.APP"],
        cwd=root,
        check=True,
        capture_output=True,
    )

    # Boot 1: mount writable ATA disk, create /APIC.TXT via Notepad UI, save, clean ACPI shutdown.
    run1 = out / "run1"
    proc, log_f, serial, monitor, qemu_log = launch_qemu(root, iso, run1, machine=machine, disk=disk)
    hmp = HMP(monitor)
    try:
        time.sleep(0.8)
        ser_now = serial.read_text(errors="replace")
        assert "Mounted writable ATA data disk" in ser_now, ser_now[-1500:]
        assert "Mode=WRITABLE" in ser_now, ser_now[-1500:]
        hmp.key("2", delay=0.8)  # Open Notepad
        hmp.click(120, 95)       # New document
        time.sleep(0.4)
        for k in ["a", "p", "i", "c", "spc", "o", "k"]:
            hmp.key(k, delay=0.12)
        hmp.click(420, 95)       # Save As
        time.sleep(0.5)
        for k in ["a", "p", "i", "c", "dot", "t", "x", "t"]:
            hmp.key(k, delay=0.12)
        hmp.key("ret", delay=1.5)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        raise

    ser1, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, f"{label}_run1")
    st1 = parse_irq_summary(ser1, f"{label}_run1")
    assert st1["active"] == 1 and st1["pit_irq0"] == 0, st1
    assert st1["lapic_timer"] > 0 and st1["kbd"] > 0 and st1["mouse"] > 0, st1
    assert st1["ata"] > 0, f"[{label}] expected ATA IRQ 14 via IOAPIC (ata > 0), got {st1}"

    content1 = fat_read_file(disk.read_bytes(), b"APIC    TXT")
    assert content1 == b"apic ok", f"[{label}] unexpected persisted file content: {content1!r}"

    # Boot 2: reboot with same disk, open /APIC.TXT via UI, verify ATA IRQ 14 & intact persistence.
    run2 = out / "run2"
    proc, log_f, serial, monitor, qemu_log = launch_qemu(root, iso, run2, machine=machine, disk=disk)
    hmp = HMP(monitor)
    try:
        time.sleep(0.8)
        ser_now = serial.read_text(errors="replace")
        assert "Mounted writable ATA data disk" in ser_now, ser_now[-1500:]
        hmp.key("2", delay=0.8)
        hmp.key("f10", delay=0.8)
        for k in ["a", "p", "i", "c", "dot", "t", "x", "t"]:
            hmp.key(k, delay=0.12)
        hmp.key("ret", delay=0.8)
    except Exception:
        hmp.close()
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=3)
        log_f.close()
        raise

    ser2, _ = shutdown_and_collect(proc, log_f, hmp, serial, qemu_log, f"{label}_run2")
    st2 = parse_irq_summary(ser2, f"{label}_run2")
    assert st2["active"] == 1 and st2["pit_irq0"] == 0 and st2["ata"] > 0, st2
    assert fat_read_file(disk.read_bytes(), b"APIC    TXT") == b"apic ok"
    print(
        f"PASS {label} (machine={machine} run1_ata_irqs={st1['ata']} run2_ata_irqs={st2['ata']} "
        f"content=b'apic ok' pit0=0)"
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    ap.add_argument("--require-x2apic", action="store_true")
    args = ap.parse_args()

    qemu_ver = get_qemu_version()
    require_x2apic = args.require_x2apic or (os.environ.get("DIMON_REQUIRE_X2APIC") == "1")

    root = Path(__file__).resolve().parents[1]
    build = (root / args.build_dir).resolve()
    kernel_elf = build / "dimon-kernel.elf"
    base_iso = build / "dimon-regression.iso"
    grub_cfg = root / "arch" / "x86" / "grub.cfg"
    assert kernel_elf.exists(), kernel_elf
    assert base_iso.exists(), base_iso

    out = build / "apic"
    out.mkdir(parents=True, exist_ok=True)

    selftest_iso = make_test_iso(kernel_elf, grub_cfg, out / "selftest_iso", "test=acpi_apic")

    # 0. S0.1: Partial APIC init abort -> Virtual Wire Mode -> PIC/PIT fallback (3 fault paths) + release check
    for fault in ("ioapic_map", "route", "calib"):
        run_pic_fallback_case(root, kernel_elf, grub_cfg, out / f"fallback_{fault}", fault)
    run_release_ignores_fault_case(root, grub_cfg, out / "release_ignore_fault")

    # 1. pc BIOS + hostile ACPI/MMIO/PAT/APIC/scheduler selftest + IOAPIC mouse/kbd
    run_interactive_case(
        root, selftest_iso, out / "pc_bios_selftest",
        label="pc_bios_selftest", machine="pc", cpu="qemu64,+smep,+smap",
        ovmf=False, expect_calib="HPET", expect_selftest=True,
        qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )
    # 2. pc BIOS with +x2apic
    run_interactive_case(
        root, base_iso, out / "pc_bios_x2apic",
        label="pc_bios_x2apic", machine="pc", cpu="qemu64,+smep,+smap,+x2apic",
        ovmf=False, expect_calib="HPET",
        qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )
    # 3. pc BIOS without HPET -> PIT Channel 2 LAPIC timer calibration fallback
    run_interactive_case(
        root, base_iso, out / "pc_bios_pit_calib",
        label="pc_bios_pit_calib", machine="pc,hpet=off", cpu="qemu64,+smep,+smap",
        ovmf=False, expect_calib="PIT",
        qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )
    # 4. pc BIOS ATA persistence through IOAPIC IRQ 14
    run_ata_persistence_case(root, base_iso, out / "pc_ata", machine="pc")
    # 5. q35 BIOS ATA persistence through IOAPIC IRQ 14 (via isa-ide)
    run_ata_persistence_case(root, base_iso, out / "q35_ata", machine="q35")
    # 6. q35 BIOS with +x2apic
    run_interactive_case(
        root, base_iso, out / "q35_bios_x2apic",
        label="q35_bios_x2apic", machine="q35", cpu="qemu64,+smep,+smap,+x2apic",
        ovmf=False, expect_calib="HPET",
        qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )
    # 7. pc OVMF UEFI (ACPI 2.0 XSDT)
    run_interactive_case(
        root, base_iso, out / "pc_ovmf",
        label="pc_ovmf", machine="pc", cpu="qemu64,+smep,+smap",
        ovmf=True, expect_calib="HPET",
        qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )
    # 8. q35 OVMF UEFI (without & with +x2apic)
    run_interactive_case(
        root, base_iso, out / "q35_ovmf",
        label="q35_ovmf", machine="q35", cpu="qemu64,+smep,+smap",
        ovmf=True, expect_calib="HPET",
        qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )
    run_interactive_case(
        root, base_iso, out / "q35_ovmf_x2apic",
        label="q35_ovmf_x2apic", machine="q35", cpu="qemu64,+smep,+smap,+x2apic",
        ovmf=True, expect_calib="HPET",
        qemu_ver=qemu_ver, require_x2apic=require_x2apic,
    )

    print(f"QEMU Phase 1E-1 ACPI/APIC/IOAPIC regressions: PASS ({out})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
