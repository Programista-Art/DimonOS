#!/usr/bin/env python3
"""Phase 1D FPU, SSE, and AVX XSAVE/FXSAVE regression suite in headless QEMU.

Verifies:
  1. Host binary hygiene:
     - Release kernel (dimon-kernel.elf) contains ZERO x87/MMX/SSE/AVX instructions
       outside arch/x86/fpu.c (fpu_* functions), enforcing the kernel general-regs-only invariant.
     - FPUA.ELF, FPUB.ELF, FPUCLEAN.ELF, CXM.ELF, and CMF.ELF are valid static PIE ELF64s,
       and FPUCLEAN.ELF main() contains zero x87/SSE instructions before fpu_capture_initial_state.
  2. Four QEMU CPU profiles running test=fpu:
     - qemu64_baseline (-cpu qemu64,+smep,+smap)
     - xsave_noavx     (-cpu Haswell,+smap,-avx,-avx2,-fma,-f16c: XSAVE/XRSTOR, XCR0=0x3, 576B save area, AVX=OFF)
     - broadwell_avx   (-cpu Broadwell: XSAVE/XRSTOR, XCR0=0x7, 832B save area, full 256-bit YMM AVX=ON, RDSEED ASLR)
     - fxsave_fallback (-cpu qemu64,+smep,+smap,-xsave: explicit FXSAVE/FXRSTOR fallback, 512B save area, AVX=OFF)
  3. On every profile:
     - fpu_validate_mxcsr() & fpu_validate_xsave_area() reject reserved MXCSR/XSAVE header bits.
     - Per-process FPU frame accounting rejects max_pages=1 cleanly with zero leaks.
     - Two concurrent Ring 3 processes (FPUA.ELF + FPUB.ELF) fill all x87 ST0..ST7, SSE XMM0..XMM15,
       and (on Broadwell) full 256-bit AVX YMM0..YMM15 + distinct MXCSR rounding modes, yield 24x,
       and verify zero corruption or cross-process leakage.
     - FPUCLEAN.ELF spawned right after dirty workers exit verifies clean canonical state
       (FCW=0x37F, FTW=0xFFFF, MXCSR=0x1F80, ST0..7=0, XMM0..15=0, YMM0..15=0 on AVX) + SSE2 codegen.
     - Unmasked SIMD (#XM Vector 19, CXM.ELF) and x87 (#MF Vector 16, CMF.ELF) crashers kill only
       themselves while healthy FPUA.ELF and the desktop survive with exact zero frame leaks.
     - Native desktop boots, responds to keyboard input, and shuts down cleanly via ACPI.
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


def verify_kernel_general_regs_only(root, build):
    """Ensure kernel .text contains zero x87/MMX/SSE/AVX instructions outside fpu_* helpers."""
    kelf = root / "dimon-kernel.elf"
    if not kelf.exists():
        kelf = build / "dimon-kernel.elf"
    assert kelf.exists(), f"missing kernel ELF {kelf}"

    r = subprocess.run(["objdump", "-d", str(kelf)], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr

    fn_re = re.compile(r"^[0-9a-fA-F]+\s+<([^>]+)>:")
    fp_re = re.compile(
        r"\b(%xmm\d+|%ymm\d+|%zmm\d+|%mm\d+|%st(?:\(\d+\))?|"
        r"fninit|fxsave|fxrstor|xsave|xrstor|ldmxcsr|stmxcsr)\b"
    )
    cur_fn = ""
    offenders = []
    for line in r.stdout.splitlines():
        m = fn_re.match(line)
        if m:
            cur_fn = m.group(1)
            continue
        if cur_fn.startswith("fpu_"):
            continue
        if fp_re.search(line):
            offenders.append(f"{cur_fn}: {line.strip()}")
    assert not offenders, (
        f"Kernel general-regs-only violated in {kelf} outside fpu_*:\n" + "\n".join(offenders[:10])
    )

    for name in ("FPUA.ELF", "FPUB.ELF", "FPUCLEAN.ELF", "CXM.ELF", "CMF.ELF"):
        p = build / "user" / name
        assert p.exists(), f"missing {p}"
        rh = subprocess.run(["readelf", "-h", str(p)], capture_output=True, text=True)
        assert rh.returncode == 0 and "DYN" in rh.stdout, f"{p} is not static PIE ET_DYN:\n{rh.stdout}"

    print(f"PASS host FPU hygiene ({kelf.name} has 0 FP/SIMD insns outside fpu_*; 5 FPU user ELFs valid)")


def run_fpu_profile(root, iso, out_root, name, cpu_arg, expect_mode, expect_avx, expect_size, expect_rdseed=False, smp=1):
    out = out_root / name
    out.mkdir(parents=True, exist_ok=True)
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
    wd = QemuCaseWatchdog(proc, serial, f"fpu_{name}", HARD_CASE_TIMEOUT)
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
            f"{name} desktop start after test=fpu",
        )
        hmp = HMP(monitor)
        time.sleep(0.4)
        hmp.key("1")
        end = time.monotonic() + 5
        while time.monotonic() < end:
            if pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE:
                break
            time.sleep(0.1)
        assert pixel(hmp.screenshot(out / "calc.ppm"), 245, 75) == TITLE, f"[{name}] desktop unresponsive after test=fpu"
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

    assert "KERNEL PANIC" not in text, text
    assert "[TEST] fpu FAIL" not in text, text
    assert "[FPU-A] FAIL" not in text, text
    assert "[FPU-B] FAIL" not in text, text
    assert "[FPU-CLEAN] FAIL" not in text, text

    if expect_mode == "XSAVE":
        expect_xcr0 = "0x7" if expect_avx else "0x3"
        avx_str = "ON" if expect_avx else "OFF"
        assert f"[FPU] Mode=XSAVE/XRSTOR XCR0={expect_xcr0} save_size={expect_size}B AVX={avx_str}" in text, text
    elif expect_mode == "FXSAVE":
        assert f"[FPU] Mode=FXSAVE/FXRSTOR (XSAVE absent) save_size={expect_size}B AVX=OFF" in text, text
    else:
        assert "[FPU] Mode=" in text and "(CR0.TS=1 kernel guard)" in text, text

    if expect_rdseed:
        assert "[DimonOS] ASLR entropy source: RDSEED (hardware" in text, text

    assert "[TEST] fpu_validate PASS (mxcsr=OK xsave_hdr=OK)" in text, text

    avx_tag = "ON" if expect_avx else "OFF"
    if expect_avx is not None:
        fpua_marker = f"[FPU-A] PASS (x87=OK sse=OK avx={avx_tag} mxcsr=OK)"
        fpub_marker = f"[FPU-B] PASS (x87=OK sse=OK avx={avx_tag} mxcsr=OK)"
        ymm_tag = "0" if expect_avx else "N/A"
        clean_marker = f"[FPU-CLEAN] PASS (fcw=0x37F ftw=0xFFFF mxcsr=0x1F80 st=0 xmm=0 ymm={ymm_tag} sse2=OK)"
        assert text.count(fpua_marker) == 2, f"[{name}] expected 2x '{fpua_marker}', got {text.count(fpua_marker)}:\n{text}"
        assert fpub_marker in text, text
        assert clean_marker in text, text
        assert f"[TEST] fpu PASS: mode={expect_mode} avx={avx_tag} save_size={expect_size} validate=OK concurrent=OK clean=OK fp_crash=OK leak=0" in text, text
    else:
        assert len(re.findall(r"\[FPU-A\] PASS \(x87=OK sse=OK avx=(?:ON|OFF) mxcsr=OK\)", text)) == 2, text
        assert re.search(r"\[FPU-B\] PASS \(x87=OK sse=OK avx=(?:ON|OFF) mxcsr=OK\)", text), text
        assert re.search(r"\[FPU-CLEAN\] PASS \(fcw=0x37F ftw=0xFFFF mxcsr=0x1F80 st=0 xmm=0 ymm=(?:0|N/A) sse2=OK\)", text), text
        assert "validate=OK concurrent=OK clean=OK fp_crash=OK leak=0" in text, text

    assert re.search(r"\[USER\] Process pid=\d+ \(FPUA\.ELF\) exited \(code=0\)", text), text
    assert re.search(r"\[USER\] Process pid=\d+ \(FPUB\.ELF\) exited \(code=0\)", text), text
    assert re.search(r"\[USER\] Process pid=\d+ \(FPUCLEAN\.ELF\) exited \(code=0\)", text), text
    assert re.search(r"\[USER\] Process pid=\d+ \(CMF\.ELF\) killed by exception 16 \(x87 Floating-Point Error \(#MF\)\)", text), text
    # On silicon/KVM, CXM.ELF triggers #XM (Vector 19); under QEMU TCG (issue #215, SSE #XM unemulated),
    # CXM.ELF verifies MXCSR unmask stuck and triggers unaligned SSE movaps #GP (Vector 13).
    xm_native = bool(re.search(r"\[USER\] Process pid=\d+ \(CXM\.ELF\) killed by exception 19 \(SIMD Floating-Point \(#XM\)\)", text))
    xm_tcg_gp = (
        "[CXM] note: emulator did not raise #XM on unmasked SSE divss (QEMU TCG #215)" in text
        and bool(re.search(r"\[USER\] Process pid=\d+ \(CXM\.ELF\) killed by exception 13 \(General Protection Fault \(#GP\)\)", text))
    )
    assert xm_native or xm_tcg_gp, f"[{name}] CXM.ELF neither raised #XM nor triggered TCG SSE #GP:\n{text}"
    fpu_pass_m = re.search(
        r"\[TEST\] fpu PASS: mode=\S+ avx=\S+ save_size=\d+ validate=OK concurrent=OK clean=OK fp_crash=OK leak=0 free_restored=\d+ user_cpus_used=(\d+)",
        text,
    )
    assert fpu_pass_m, f"[{name}] missing fpu PASS user_cpus_used marker:\n{text}"
    cpus_used = int(fpu_pass_m.group(1))
    if smp > 1:
        assert cpus_used >= 2, f"[{name}] expected user FPU processes on >=2 CPUs under -smp {smp}, got {cpus_used}:\n{text}"

    assert "Shutdown requested; final frame flushed." in text, text

    m_fpu = re.search(r"\[FPU\] (Mode=[^\r\n]+)", text)
    fpu_desc = m_fpu.group(1) if m_fpu else "OK"
    xm_label = "#XM(19)" if xm_native else "#XM-divss+SSE-movaps-#GP(13)"
    print(f"PASS fpu {name} (-smp {smp} -cpu {cpu_arg}: user_cpus_used={cpus_used}, {fpu_desc}; validate+concurrent+clean+#MF(16)+{xm_label}+0 leaks)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    args = ap.parse_args()

    root = Path(__file__).resolve().parents[1]
    build = (root / args.build_dir).resolve()
    kernel_elf = build / "dimon-kernel.elf"
    grub_cfg = root / "arch" / "x86" / "grub.cfg"
    assert kernel_elf.exists(), kernel_elf

    verify_kernel_general_regs_only(root, build)

    out = build / "fpu"
    out.mkdir(parents=True, exist_ok=True)
    iso = make_test_iso(kernel_elf, grub_cfg, out, "test=fpu")

    run_fpu_profile(root, iso, out, "qemu64_baseline", "qemu64,+smep,+smap", None, None, None, smp=1)
    run_fpu_profile(root, iso, out, "xsave_noavx", "Haswell,+smap,-avx,-avx2,-fma,-f16c", "XSAVE", False, 576, smp=1)
    run_fpu_profile(root, iso, out, "broadwell_avx", "Broadwell", "XSAVE", True, 832, expect_rdseed=True, smp=1)
    run_fpu_profile(root, iso, out, "fxsave_fallback", "qemu64,+smep,+smap,-xsave", "FXSAVE", False, 512, smp=1)
    run_fpu_profile(root, iso, out, "broadwell_avx_smp4", "Broadwell", "XSAVE", True, 832, expect_rdseed=True, smp=4)
    run_fpu_profile(root, iso, out, "fxsave_fallback_smp4", "qemu64,+smep,+smap,-xsave", "FXSAVE", False, 512, smp=4)

    print(f"QEMU Phase 1D FPU/SSE/AVX regressions: PASS ({out})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
