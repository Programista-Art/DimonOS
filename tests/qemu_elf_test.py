#!/usr/bin/env python3
"""Phase 1C ELF64 Static PIE Loader & DIMON_SYS_SPAWN regression suite in headless QEMU.

Verifies:
  1. Static ELF binary inspection on host:
     - /BIN/SPAWNER.ELF is genuine ET_DYN static PIE with R_X86_64_RELATIVE relocations,
       non-executable PT_GNU_STACK, zero PT_INTERP, and zero DT_NEEDED.
     - Release dimon-kernel.elf has no removed flat loader (process_spawn_flat) or
       embedded flat user binaries (_user_bin_).
  2. Headless QEMU run with test=elf (-cpu qemu64,+smep,+smap):
     - Static PIE /BIN/SPAWNER.ELF runs from FAT16 disk, verifies argc/argv/auxv
       (AT_PHDR, AT_PHNUM, AT_PAGESZ, AT_ENTRY), BSS zeroing, and R_X86_64_RELATIVE
       static pointer table relocation.
     - Hostile DIMON_SYS_SPAWN path checks from Ring 3 (NULL, kernel ptr, unmapped ptr,
       non-canonical ptr, empty, relative, .., directory, missing, >128B, page-boundary
       string, and malformed ELF) all return exact negative errnos.
     - Two ELF64 programs (/BIN/WORKERA.ELF and /BIN/WORKERB.ELF) spawned from disk via
       DIMON_SYS_SPAWN execute concurrently and exit cleanly with 0 leaks.
     - 14-case malformed ELF64 corpus in /BAD/*.ELF (truncated header, bad magic, wrong
       class, wrong machine, overlapping segments, W+X segment, p_filesz > p_memsz,
       offset overflow, kernel-space segment, unsupported relocation, PT_INTERP,
       executable PT_GNU_STACK, non-writable relocation target, DT_NEEDED) all rejected
       with exact negative errno, 0 panics, and 0 frame leaks.
     - 64-iteration deterministic mutation fuzzer mutating valid static PIE ELF64
       completes with 0 kernel panics and 0 frame leaks.
     - Native desktop boots, stays responsive, and shuts down cleanly via ACPI.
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


def verify_host_elf_hygiene(root, build):
    spawner = build / "user" / "SPAWNER.ELF"
    assert spawner.exists(), f"missing {spawner}"

    r_hdr = subprocess.run(["readelf", "-h", "-l", "-d", "-r", str(spawner)], capture_output=True, text=True)
    assert r_hdr.returncode == 0, r_hdr.stderr
    info = r_hdr.stdout
    assert "DYN" in info, f"SPAWNER.ELF is not ET_DYN:\n{info}"
    assert "R_X86_64_RELATIVE" in info, f"SPAWNER.ELF lacks R_X86_64_RELATIVE relocs:\n{info}"
    assert "INTERP" not in info, f"SPAWNER.ELF unexpectedly contains PT_INTERP:\n{info}"
    assert "(NEEDED)" not in info, f"SPAWNER.ELF unexpectedly contains DT_NEEDED:\n{info}"
    assert "GNU_STACK" in info and "RWE" not in info, f"SPAWNER.ELF has executable GNU_STACK:\n{info}"

    # Verify flat loader was completely removed from both test and release kernels.
    for kelf in (build / "dimon-kernel.elf", root / "dimon-kernel.elf"):
        if kelf.exists():
            nm = subprocess.run(["nm", str(kelf)], capture_output=True, text=True)
            assert nm.returncode == 0, nm.stderr
            assert "process_spawn_flat" not in nm.stdout, f"flat loader still present in {kelf}"
            assert "_user_bin_" not in nm.stdout, f"embedded flat user bins still present in {kelf}"
    print("PASS host ELF hygiene (SPAWNER.ELF is static PIE with R_X86_64_RELATIVE; flat loader removed)")


def run_elf_suite(root, iso, base_out, name, smp=1):
    out = base_out / name
    out.mkdir(parents=True, exist_ok=True)
    serial = out / "serial.log"
    monitor = out / "mon.sock"
    qemu_log = out / "qemu.log"
    for p in (serial, monitor):
        if p.exists():
            p.unlink()

    cmd = [
        "qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+smep,+smap", "-smp", str(smp),
        "-cdrom", str(iso), "-boot", "d", "-m", "256M",
        "-vga", "std", "-display", "none",
        "-serial", f"file:{serial}",
        "-monitor", f"unix:{monitor},server=on,wait=off",
        "-no-reboot",
    ] + qemu_debug_args(out)

    log = qemu_log.open("w")
    proc = subprocess.Popen(cmd, cwd=root, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    wd = QemuCaseWatchdog(proc, serial, f"elf_{name}", HARD_CASE_TIMEOUT)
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
                        f"[elf:{name}] QEMU exited prematurely (rc={proc.returncode}) waiting for {desc}:\n{ser}"
                    )
                time.sleep(0.1)
            ser = read_serial_tail(serial)
            raise AssertionError(f"[elf:{name}] timeout waiting for {desc}:\n{ser}")

        wait_boot(monitor.exists, 10, f"elf {name} monitor socket")
        wait_boot(
            lambda: serial.exists() and "Starting native C desktop" in serial.read_text(errors="replace"),
            90,
            f"desktop start after ELF loader + corpus + fuzz suite ({name})",
        )
        hmp = HMP(monitor)
        time.sleep(0.5)
        hmp.key("1")
        end = time.monotonic() + 5
        while time.monotonic() < end:
            if pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE:
                break
            time.sleep(0.1)
        assert pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE, f"[elf:{name}] desktop unresponsive after ELF suite"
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

    assert proc.returncode == 0, f"[elf:{name}] QEMU exit status {proc.returncode}; see {qemu_log}"
    text = serial.read_text(errors="replace")
    assert "KERNEL PANIC" not in text, text
    assert "[TEST] elf FAIL" not in text, text
    corpus_marker = "[TEST] elf_corpus PASS (14/14 rejected with expected errno, leak=0)"
    assert corpus_marker in text, text
    phase1_text = text.split(corpus_marker, 1)[0]
    assert "[USER] spawner FAIL" not in phase1_text, phase1_text
    assert "[DimonOS] Syscall ABI v4 active" in text, text
    assert "[USER] spawner reloc OK" in phase1_text, phase1_text
    assert "[USER] spawner PASS (pie_reloc=OK auxv=OK hostile_spawn=OK children=2)" in phase1_text, phase1_text
    assert re.search(r"\[USER\] Process pid=\d+ \(SPAWNER\.ELF\) exited \(code=0\)", phase1_text), phase1_text

    for tag in ("A", "B"):
        for step in range(4):
            assert re.search(rf"\[U-{tag}\] pid=\d+ step={step}", phase1_text), f"missing U-{tag} step={step}:\n{phase1_text}"
        assert f"[U-{tag}] DONE" in phase1_text, phase1_text
    assert re.search(r"\[USER\] Process pid=\d+ \(WORKERA\.ELF\) exited \(code=0\)", phase1_text), phase1_text
    assert re.search(r"\[USER\] Process pid=\d+ \(WORKERB\.ELF\) exited \(code=0\)", phase1_text), phase1_text

    # Verify ASLR entropy log + distinct randomized PIE/stack/mmap bases across 2 runs.
    assert "ASLR" in text and "28-bit PIE/stack/mmap" in text, text
    aslr_runs = re.findall(r"\[ASLR\] entry=0x([0-9A-Fa-f]+) stack=0x([0-9A-Fa-f]+) mmap=0x([0-9A-Fa-f]+)", phase1_text)
    assert len(aslr_runs) == 2, f"expected 2 ASLRCHK runs, got {aslr_runs}:\n{phase1_text}"
    e1, s1, m1 = (int(x, 16) for x in aslr_runs[0])
    e2, s2, m2 = (int(x, 16) for x in aslr_runs[1])
    assert e1 != e2 and s1 != s2 and m1 != m2, f"ASLR failed to randomize PIE/stack/mmap: {aslr_runs}"

    # Verify PT_GNU_RELRO hardware read-only enforcement (#PF Err=0x7: present, write, user).
    assert re.search(r"\[USER\] Process pid=\d+ \(CRELRO\.ELF\) killed by exception 14 \(Page Fault \(#PF\)\).*Err=0x7", phase1_text), phase1_text

    fuzz_m = re.search(r"\[TEST\] elf_fuzz PASS \(iters=64 rejected=(\d+) accepted=(\d+) leak=0\)", text)
    assert fuzz_m, f"missing elf_fuzz PASS marker:\n{text}"
    assert int(fuzz_m.group(1)) >= 30, f"too few mutated ELFs rejected ({fuzz_m.group(0)}):\n{text}"
    elf_m = re.search(r"\[TEST\] elf PASS: spawner=OK corpus=14/14 fuzz=64 leak=0 free_restored=\d+ user_cpus_used=(\d+)", text)
    assert elf_m, f"missing elf PASS marker:\n{text}"
    cpus_used = int(elf_m.group(1))
    if smp > 1:
        assert cpus_used >= 2, f"[elf:{name}] expected user processes on >=2 CPUs under -smp {smp}, got {cpus_used}:\n{text}"
    assert "Shutdown requested; final frame flushed." in text, text

    print(
        f"PASS elf {name} (-smp {smp}: user_cpus_used={cpus_used}, SPAWNER.ELF pie_reloc+auxv+hostile_spawn, "
        f"2 concurrent disk ELFs, ASLR 28-bit PIE/stack/mmap, PT_GNU_RELRO #PF Err=0x7, "
        f"14/14 malformed corpus, 64 fuzz variants [rejected={fuzz_m.group(1)} accepted={fuzz_m.group(2)}], 0 leaks)"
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

    verify_host_elf_hygiene(root, build)

    out = build / "elf"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=elf")

    run_elf_suite(root, iso, out, "smp1", smp=1)
    run_elf_suite(root, iso, out, "smp4", smp=4)
    print(f"QEMU Phase 1C ELF64 loader regressions: PASS ({out})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
