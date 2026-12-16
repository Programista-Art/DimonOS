#!/usr/bin/env python3
"""Phase 1E Step 0 review-fix regression test in headless QEMU.

Verifies:
  1. arch_random_u64() AMD erratum hardening: rejects 0 and 0xFFFFFFFFFFFFFFFF
     from RDSEED and RDRAND, retries transient bad values, and falls back cleanly
     to the logged weak TSC-mixed PRNG on persistent hardware failure.
  2. dimonfs-layer fs_lock serialization: desktop thread performs repeated
     mkdir/write/stat/list/read/remove/ATA-flush operations while two Ring 3
     processes (FSPAWNR.ELF) concurrently spawn /BIN/WORKERA.ELF in waves,
     with 0 data corruption, 0 frame leaks, and responsive desktop + clean shutdown.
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


def run_step0_case(root, iso, reg_disk, base_out, name, smp=1):
    out = base_out / name
    out.mkdir(parents=True, exist_ok=True)

    # Disposable writable ATA disk cloned from test-disk.img (contains /BIN/*.ELF).
    ata_disk = out / "step0-ata.img"
    shutil.copy2(reg_disk, ata_disk)

    serial = out / "serial.log"
    monitor = out / "mon.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    cmd = [
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap", "-smp", str(smp),
        "-cdrom", str(iso),
        "-drive", f"file={ata_disk},format=raw,index=0,media=disk,file.locking=off",
        "-boot", "d", "-m", "256M",
        "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off",
        "-no-reboot",
    ] + qemu_debug_args(out)

    log = qemu_log.open("w")
    proc = subprocess.Popen(cmd, cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, f"step0_{name}", HARD_CASE_TIMEOUT)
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
                        f"[step0:{name}] QEMU exited prematurely (rc={proc.returncode}) waiting for {desc}:\n{ser}"
                    )
                time.sleep(0.1)
            ser = read_serial_tail(serial)
            raise AssertionError(f"[step0:{name}] timeout waiting for {desc}:\n{ser}")

        wait_boot(monitor.exists, 10, f"step0 {name} monitor socket")
        wait_boot(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            60,
            f"desktop start after test=step0 ({name})",
        )
        hmp = HMP(monitor)
        time.sleep(0.4)
        hmp.key("1")
        end = time.monotonic() + 5
        while time.monotonic() < end:
            if pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE:
                break
            time.sleep(0.1)
        assert pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE, f"[step0:{name}] desktop unresponsive"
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

    assert proc.returncode == 0, f"[step0:{name}] QEMU exit status {proc.returncode}; see {qemu_log}"
    text = serial.read_text(errors="replace")
    assert "KERNEL PANIC" not in text, text
    assert "[TEST] step0 FAIL" not in text, text
    assert "[FS-SPAWNR] FAIL" not in text, text
    assert "[STORAGE] Mode=WRITABLE disk" in text, text
    assert "[WARN] Hardware RNG (RDSEED/RDRAND) failed or returned 0/0xFFFFFFFFFFFFFFFF; falling back to weak TSC-mixed PRNG" in text, text
    assert "[TEST] rng_erratum PASS (reject_0=OK reject_all1=OK retry=OK fallback=OK)" in text, text
    assert text.count("[FS-SPAWNR] PASS (waves=8)") == 2, text
    m = re.search(
        r"\[TEST\] step0 PASS: rng=OK fs_race=OK writes=(\d+) lock_acquires=(\d+) contentions=(\d+) leak=0 free_restored=\d+ user_cpus_used=(\d+)",
        text,
    )
    assert m, f"[step0:{name}] missing step0 PASS marker:\n{text}"
    assert int(m.group(3)) > 0, f"[step0:{name}] expected contentions > 0, got {m.group(3)}"
    cpus_used = int(m.group(4))
    if smp > 1:
        assert cpus_used >= 2, f"[step0:{name}] expected user processes on >=2 CPUs under -smp {smp}, got {cpus_used}:\n{text}"
    assert "Shutdown requested; final frame flushed." in text, text

    print(
        f"PASS step0 {name} (-smp {smp}: user_cpus_used={cpus_used}, rng_erratum=OK, "
        f"fs_race writes={m.group(1)} lock_acquires={m.group(2)} contentions={m.group(3)} "
        f"+ 2x8 Ring 3 spawns + ATA flush, 0 corruption, 0 leaks, desktop=OK)"
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    args = ap.parse_args()

    root = Path(__file__).resolve().parents[1]
    build = (root / args.build_dir).resolve()
    kernel_elf = build / "dimon-kernel.elf"
    reg_disk = build / "test-disk.img"
    grub_cfg = root / "arch" / "x86" / "grub.cfg"
    assert kernel_elf.exists(), kernel_elf
    assert reg_disk.exists(), reg_disk

    out = build / "step0"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=step0")

    run_step0_case(root, iso, reg_disk, out, "smp1", smp=1)
    run_step0_case(root, iso, reg_disk, out, "smp4", smp=4)

    rel_elf = root / "dimon-kernel.elf"
    if rel_elf.exists():
        nm = subprocess.run(["nm", str(rel_elf)], capture_output=True, text=True, check=True)
        for sym in ("dimonfs_set_write_yield_hook", "dimonfs_selftest_yield_hook"):
            assert sym not in nm.stdout, f"release ELF contains selftest symbol {sym}"

    print(f"QEMU Phase 1E Step 0 regressions: PASS ({out})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
