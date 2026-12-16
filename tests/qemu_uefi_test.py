#!/usr/bin/env python3
"""Verify UEFI boot of DimonOS-64 under QEMU + OVMF to desktop and clean ACPI shutdown."""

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

OVMF_CODE_CANDIDATES = [
    Path("/usr/share/OVMF/OVMF_CODE_4M.fd"),
    Path("/usr/share/OVMF/OVMF_CODE.fd"),
    Path("/usr/share/ovmf/OVMF.fd"),
]

OVMF_VARS_CANDIDATES = [
    Path("/usr/share/OVMF/OVMF_VARS_4M.fd"),
    Path("/usr/share/OVMF/OVMF_VARS.fd"),
]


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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    args = ap.parse_args()

    root = Path(__file__).resolve().parents[1]
    build = (root / args.build_dir).resolve()
    iso = build / "dimon-regression.iso"
    assert iso.exists(), f"missing {iso}"

    ovmf_code, ovmf_vars_src = find_ovmf()
    out = build / "uefi-results"
    out.mkdir(parents=True, exist_ok=True)
    serial = out / "serial.log"
    monitor = out / "monitor.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    cmd = ["qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap"]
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
        "-cdrom", str(iso),
        "-boot", "d", "-m", "256M", "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off",
        "-no-reboot",
    ] + qemu_debug_args(out)

    log = qemu_log.open("w")
    proc = subprocess.Popen(cmd, cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, "uefi_ovmf", HARD_CASE_TIMEOUT)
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
                        f"QEMU OVMF exited prematurely (rc={proc.returncode}) waiting for {desc}:\n{ser}"
                    )
                time.sleep(0.1)
            ser = read_serial_tail(serial)
            raise AssertionError(f"timeout waiting for {desc}:\n{ser}")

        wait_boot(monitor.exists, 10, "UEFI QEMU monitor socket")
        wait_boot(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            60,
            "UEFI OVMF desktop start marker",
        )
        hmp = HMP(monitor)
        time.sleep(0.8)
        # Verify clean ACPI shutdown from UEFI boot.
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

    assert proc.returncode == 0, f"QEMU OVMF exit status {proc.returncode}; see {qemu_log}"
    text = serial.read_text(errors="replace")
    assert "vbe.mod' not found" not in text, f"Unexpected BIOS vbe.mod error under UEFI:\n{text}"
    assert "vga.mod' not found" not in text, f"Unexpected BIOS vga.mod error under UEFI:\n{text}"
    assert "[DimonOS] Long mode trampoline verified: EFER=0xD00 (LMA=1, NXE=1)" in text, text
    reloc_m = re.search(
        r"\[DimonOS\] Relocatable load base: "
        r"phys=0x([0-9A-Fa-f]+) \(link=0x([0-9A-Fa-f]+), delta=0x([0-9A-Fa-f]+), mb2_tag21=0x([0-9A-Fa-f]+)\)",
        text,
    )
    assert reloc_m, f"Missing relocatable load base marker in UEFI COM1 output:\n{text}"
    reloc_phys = int(reloc_m.group(1), 16)
    reloc_link = int(reloc_m.group(2), 16)
    reloc_delta = int(reloc_m.group(3), 16)
    reloc_tag21 = int(reloc_m.group(4), 16)
    assert reloc_delta != 0 and reloc_phys == reloc_tag21 and reloc_phys == reloc_link + reloc_delta, text
    assert "[PMM] Kernel phys" in text and "verified in usable RAM" in text, text
    assert "[VMM] 4-level paging + W^X active" in text, text
    assert "HHDM(ktext)" in text and "R--  (P=1 W=0 NX=1)" in text, text
    assert "PML4[0]" in text and "(UNMAPPED)" in text, text
    assert "[DimonOS] Starting native C desktop" in text, text
    assert "Shutdown requested; final frame flushed." in text, text
    print(f"QEMU UEFI (OVMF) boot regression: PASS ({out})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
