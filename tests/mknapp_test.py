#!/usr/bin/env python3
"""Unit tests for tools/mknapp.py relocation validation."""
import argparse
import struct
import subprocess
import sys
from pathlib import Path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build/regression")
    args = ap.parse_args()

    root = Path(__file__).resolve().parents[1]
    out = (root / args.build_dir / "mknapp-test").resolve()
    out.mkdir(parents=True, exist_ok=True)

    # 1. Negative test: static pointer table emits R_X86_64_64 and must fail.
    bad_src = root / "tests" / "bad_reloc_app.c"
    bad_obj = out / "bad_reloc_app.o"
    bad_elf = out / "bad_reloc_app.elf"
    bad_bin = out / "bad_reloc_app.bin"
    bad_app = out / "BAD.APP"
    if bad_app.exists():
        bad_app.unlink()

    subprocess.run([
        "gcc", "-m64", "-std=c11", "-Wall", "-Wextra", "-Werror",
        "-ffreestanding", "-nostdlib", "-fpie", "-fvisibility=hidden",
        "-mno-red-zone", "-mno-mmx", "-mno-sse", "-mno-sse2",
        "-fno-stack-protector", "-O2",
        "-c", str(bad_src), "-o", str(bad_obj),
    ], check=True, cwd=root)

    subprocess.run([
        "ld", "-m", "elf_x86_64", "-z", "noexecstack", "--emit-relocs",
        "-T", str(root / "apps" / "napp.ld"), "-nostdlib",
        "-o", str(bad_elf), str(bad_obj),
    ], check=True, cwd=root)

    subprocess.run([
        "objcopy", "-O", "binary", str(bad_elf), str(bad_bin),
    ], check=True, cwd=root)

    r = subprocess.run([
        "python3", str(root / "tools" / "mknapp.py"),
        str(bad_elf), str(bad_bin), str(bad_app), "BAD",
    ], capture_output=True, text=True, cwd=root)

    assert r.returncode != 0, "mknapp.py unexpectedly accepted app with R_X86_64_64 relocations!"
    assert "R_X86_64_64" in r.stderr, f"expected R_X86_64_64 in stderr, got:\n{r.stderr}"
    assert "bad_names" in r.stderr, f"expected offending symbol 'bad_names' in stderr, got:\n{r.stderr}"
    assert not bad_app.exists(), "mknapp.py wrote output file despite failing validation!"
    print(f"PASS: mknapp rejected R_X86_64_64 pointer table ({r.stderr.strip().splitlines()[0]})")

    # 2. Positive test: SNAKE.APP built by make apps must pass cleanly with v2 header.
    snake_elf = root / "build" / "snake_app.elf"
    snake_bin = root / "build" / "snake_app.bin"
    snake_out = out / "SNAKE_CHECK.APP"
    assert snake_elf.exists() and snake_bin.exists(), "build/snake_app.elf missing; run make apps first"
    r2 = subprocess.run([
        "python3", str(root / "tools" / "mknapp.py"),
        str(snake_elf), str(snake_bin), str(snake_out), "SNAKE",
    ], capture_output=True, text=True, cwd=root)
    assert r2.returncode == 0, f"mknapp.py rejected valid SNAKE.APP:\n{r2.stderr}"
    raw_snake = snake_out.read_bytes()
    assert raw_snake[0:7] == b"NAPP64\0"
    ver, emain, ekey, etimer, edraw, img_sz, code_sz, rsv = struct.unpack_from("<8I", raw_snake, 8)
    assert ver == 2, f"expected NAPP version 2, got {ver}"
    assert rsv == 0, f"expected reserved=0, got {rsv}"
    assert code_sz == 4096 and code_sz <= img_sz, f"unexpected SNAKE code_sz={code_sz} img_sz={img_sz}"
    print(f"PASS: mknapp accepted PIC SNAKE.APP ({r2.stdout.strip()})")

    # 3. Multi-page code test (> 4 KiB .text + .rodata): BIGCODE.APP must record code_size > 4096.
    big_app = (root / args.build_dir / "apps" / "BIGCODE.APP").resolve()
    assert big_app.exists(), f"missing {big_app}"
    raw_big = big_app.read_bytes()
    assert raw_big[0:7] == b"NAPP64\0"
    bver, bmain, bkey, btimer, bdraw, bimg, bcode, brsv = struct.unpack_from("<8I", raw_big, 8)
    assert bver == 2 and brsv == 0, f"unexpected BIGCODE header ver={bver} rsv={brsv}"
    assert bcode > 4096 and (bcode % 4096) == 0, f"expected page-aligned code_size > 4096, got {bcode}"
    assert bcode <= bimg, f"code_size {bcode} > image_size {bimg}"
    assert bkey >= 0x2000 and btimer >= 0x2000 and bdraw >= 0x2000, (
        f"expected high entrypoints past 8 KiB, got key=0x{bkey:x} timer=0x{btimer:x} draw=0x{bdraw:x}"
    )
    assert max(bmain, bkey, btimer, bdraw) < bcode
    print(f"PASS: BIGCODE.APP v{bver} multi-page code_size={bcode}B image={bimg}B key=0x{bkey:x}")
    print("=== mknapp relocation tests passed ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
