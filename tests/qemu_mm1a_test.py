#!/usr/bin/env python3
"""Phase 1A Memory Foundation regression tests in headless QEMU.

Verifies:
  1. Multiboot2 relocatable loading (non-zero delta, Tag 21 match, relocated HHDM R-- code split).
  2. PMM and HHDM above 4 GiB with QEMU -m 6G (test=highmem): allocates and verifies
     distinct frames >= 4 GiB via HHDM, checks RW+NX PTEs, negative range checks, 0 leaks.
  3. Per-process address spaces (test=vmm_as): CR3 switching, user-space isolation at the
     same VA, dynamic shared kernel half, 15 negative validation checks (NULL/kernel/non-canonical/
     unaligned/RWX/double-map/active-destroy/kernel-destroy), and 0 leaked frames.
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

HHDM_BASE = 0xFFFF880000000000
RELOC_RE = re.compile(
    r"\[DimonOS\] Relocatable load base: "
    r"phys=0x([0-9A-Fa-f]+) \(link=0x([0-9A-Fa-f]+), delta=0x([0-9A-Fa-f]+), mb2_tag21=0x([0-9A-Fa-f]+)\)"
)
HHDM_KTEXT_RE = re.compile(
    r"HHDM\(ktext\)\s+@ 0x([0-9A-Fa-f]+)\s+R--\s+\(P=1 W=0 NX=1\)"
)
PMM_BMP_RE = re.compile(
    r"\[PMM\] Dynamic bitmap @ phys 0x[0-9A-Fa-f]+ \(\d+ KB, max_phys=0x([0-9A-Fa-f]+)\)\."
)


def qemu_debug_args(out):
    if os.environ.get("DIMON_QEMU_DEBUG") == "1" or os.environ.get("CI", "").lower() in ("1", "true", "yes"):
        return ["-d", "int,cpu_reset", "-D", str(out / "qemu-debug.log")]
    return []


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

    def key(self, key):
        self.sock.sendall(f"sendkey {key}\n".encode())
        reply = self._response()
        assert "unknown command" not in reply.lower(), reply
        time.sleep(0.25)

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


def verify_relocated(text, label):
    m = RELOC_RE.search(text)
    assert m, f"[{label}] Missing relocatable load base marker in COM1 output:\n{text}"
    phys = int(m.group(1), 16)
    link = int(m.group(2), 16)
    delta = int(m.group(3), 16)
    tag21 = int(m.group(4), 16)
    assert delta != 0, f"[{label}] Expected non-zero relocation delta, got phys=0x{phys:X} link=0x{link:X}"
    assert phys == tag21, f"[{label}] Runtime phys=0x{phys:X} != mb2_tag21=0x{tag21:X}"
    assert phys == link + delta, f"[{label}] phys=0x{phys:X} != link=0x{link:X} + delta=0x{delta:X}"

    km = HHDM_KTEXT_RE.search(text)
    assert km, f"[{label}] Missing read-only NX HHDM(ktext) entry in COM1 output:\n{text}"
    ktext_hhdm = int(km.group(1), 16)
    ktext_pa = ktext_hhdm - HHDM_BASE
    assert phys <= ktext_pa < phys + 0x100000, (
        f"[{label}] HHDM(ktext) pa=0x{ktext_pa:X} outside relocated kernel base 0x{phys:X}"
    )
    return phys, delta


def run_boot_and_shutdown(root, iso, out, mem_arg, label, timeout_s=60):
    serial = out / "serial.log"
    monitor = out / "mon.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    cmd = [
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap", "-cdrom", str(iso),
        "-boot", "d", "-m", mem_arg, "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off",
        "-no-reboot",
    ] + qemu_debug_args(out)

    log = qemu_log.open("w")
    proc = subprocess.Popen(cmd, cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, label, HARD_CASE_TIMEOUT)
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
                        f"[{label}] QEMU exited prematurely (rc={proc.returncode}) waiting for {desc}:\n{ser}"
                    )
                time.sleep(0.1)
            ser = read_serial_tail(serial)
            raise AssertionError(f"[{label}] timeout waiting for {desc}:\n{ser}")

        wait_boot(monitor.exists, 10, f"{label} monitor socket")
        wait_boot(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            timeout_s,
            f"{label} desktop start marker",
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
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=3)
        log.close()
        wd.stop()
        wd.check()

    assert proc.returncode == 0, f"[{label}] QEMU exit status {proc.returncode}; see {qemu_log}"
    text = serial.read_text(errors="replace")
    assert "KERNEL PANIC" not in text, text
    assert "FAIL:" not in text, text
    assert "Shutdown requested; final frame flushed." in text, text
    return text


def run_highmem_test(root, kernel_elf, grub_cfg, base_out):
    out = base_out / "highmem"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=highmem")
    text = run_boot_and_shutdown(root, iso, out, "6G", "mm1a_highmem")

    phys, delta = verify_relocated(text, "mm1a_highmem")
    bm = PMM_BMP_RE.search(text)
    assert bm, f"Missing dynamic PMM bitmap summary:\n{text}"
    max_phys = int(bm.group(1), 16)
    assert max_phys > 0x100000000, f"Expected max_phys > 4 GiB with -m 6G, got 0x{max_phys:X}"
    assert "HHDM(>4GiB)" in text and "RW-  (P=1 W=1 NX=1)" in text, text
    assert "HHDM(krodata)" in text and "R--  (P=1 W=0 NX=1)" in text, text
    assert "[TEST] highmem PASS:" in text, text
    print(
        f"PASS mm1a highmem (-m 6G: relocated phys=0x{phys:X} delta=0x{delta:X}, "
        f"max_phys=0x{max_phys:X}, >4 GiB PMM/HHDM verified)"
    )


def run_vmm_as_test(root, kernel_elf, grub_cfg, base_out):
    out = base_out / "vmm_as"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=vmm_as")
    text = run_boot_and_shutdown(root, iso, out, "256M", "mm1a_vmm_as")

    phys, delta = verify_relocated(text, "mm1a_vmm_as")
    assert "[TEST] vmm_as PASS: isolation=OK dyn_share=OK shared_own=OK neg_checks=15 leak=0" in text, text
    print(
        f"PASS mm1a vmm_as (relocated phys=0x{phys:X} delta=0x{delta:X}, "
        "isolation + dynamic kernel share + shared frame ownership + 15 negative checks + 0 leaks)"
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    args = ap.parse_args()

    root = Path(__file__).resolve().parents[1]
    build = (root / args.build_dir).resolve()
    kernel_elf = build / "dimon-kernel.elf"
    grub_cfg = root / "arch" / "x86" / "grub.cfg"
    assert kernel_elf.exists(), kernel_elf

    out = build / "mm1a"
    out.mkdir(parents=True, exist_ok=True)

    run_highmem_test(root, kernel_elf, grub_cfg, out)
    run_vmm_as_test(root, kernel_elf, grub_cfg, out)
    print(f"QEMU Phase 1A memory foundation regressions: PASS ({out})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
