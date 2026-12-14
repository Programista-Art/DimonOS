#!/usr/bin/env python3
"""Wrap a flat 64-bit PIC binary with a NAPP64 header using nm symbol offsets."""
import struct, subprocess, sys
from pathlib import Path

def main():
    if len(sys.argv) != 5:
        print("usage: mknapp.py elf bin out name", file=sys.stderr)
        return 1
    elf, binary, out, name = sys.argv[1:5]
    nm = subprocess.check_output(["nm", elf], text=True)
    syms = {}
    for line in nm.splitlines():
        p = line.split()
        if len(p) >= 3:
            syms[p[2]] = int(p[0], 16)
    data = Path(binary).read_bytes()
    required = ("app_main", "snake_key", "snake_timer", "snake_draw")
    for sym in required:
        if sym not in syms:
            print(f"mknapp.py: missing required symbol {sym} in {elf}", file=sys.stderr)
            return 1
        if syms[sym] >= len(data):
            print(f"mknapp.py: symbol {sym} offset {syms[sym]} >= image size {len(data)}", file=sys.stderr)
            return 1
    hdr = bytearray(48)
    hdr[0:7] = b"NAPP64\0"
    struct.pack_into("<I", hdr, 8, 1)
    struct.pack_into("<I", hdr, 12, syms["app_main"])
    struct.pack_into("<I", hdr, 16, syms["snake_key"])
    struct.pack_into("<I", hdr, 20, syms["snake_timer"])
    struct.pack_into("<I", hdr, 24, syms["snake_draw"])
    struct.pack_into("<I", hdr, 28, len(data))
    nb = name.encode()[:15]
    hdr[32:32 + len(nb)] = nb
    Path(out).write_bytes(bytes(hdr) + data)
    print(f"{out}: NAPP64-x86_64-PIC {name} image={len(data)}B "
          f"main=0x{syms['app_main']:x} key=0x{syms['snake_key']:x} "
          f"timer=0x{syms['snake_timer']:x} draw=0x{syms['snake_draw']:x}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
