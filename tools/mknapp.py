#!/usr/bin/env python3
"""Wrap a flat 64-bit PIC binary with a NAPP64 header after validating ELF relocations."""
import re
import struct
import subprocess
import sys
from pathlib import Path

ALLOWED_RELOCS = {"R_X86_64_PC32", "R_X86_64_PLT32"}


def parse_symtab(elf_path):
    """Parse readelf -s -W into index-keyed symbol records and a name->addr map."""
    out = subprocess.check_output(["readelf", "-s", "-W", str(elf_path)], text=True)
    by_idx = {}
    by_name = {}
    sym_re = re.compile(
        r"^\s*(\d+):\s+([0-9a-fA-F]+)\s+(\d+|0x[0-9a-fA-F]+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)(?:\s+(.*))?$"
    )
    for line in out.splitlines():
        m = sym_re.match(line)
        if not m:
            continue
        idx = int(m.group(1))
        val = int(m.group(2), 16)
        size_s = m.group(3)
        size = int(size_s, 16) if size_s.startswith("0x") else int(size_s)
        stype = m.group(4)
        ndx = m.group(7)
        name = (m.group(8) or "").strip()
        by_idx[idx] = {
            "idx": idx,
            "val": val,
            "size": size,
            "type": stype,
            "ndx": ndx,
            "name": name,
        }
        if name and ndx not in ("UND", "ABS"):
            by_name[name] = val
    return by_idx, by_name


def find_containing_symbol(by_idx, offset):
    """Find the most specific non-section symbol covering a given image offset."""
    best = None
    for s in by_idx.values():
        if s["ndx"] in ("UND", "ABS") or s["type"] in ("SECTION", "FILE") or not s["name"]:
            continue
        if s["size"] > 0 and s["val"] <= offset < s["val"] + s["size"]:
            if best is None or s["size"] < best["size"]:
                best = s
    if best:
        return best["name"]
    for s in by_idx.values():
        if s["ndx"] not in ("UND", "ABS") and s["type"] not in ("SECTION", "FILE") and s["name"]:
            if s["val"] == offset:
                return s["name"]
    return None


def parse_addend(expr):
    """Split 'sym + 10' or 'sym - 4' into (sym_name, signed_addend)."""
    m = re.match(r"^(.*?)\s*([+-])\s*([0-9a-fA-F]+)$", expr.strip())
    if not m:
        return expr.strip(), 0
    sym_name = m.group(1).strip()
    sign = 1 if m.group(2) == "+" else -1
    addend = sign * int(m.group(3), 16)
    return sym_name, addend


def validate_relocations(elf_path, image_len, by_idx):
    """Verify every relocation in the linked ELF is PC-relative and resolved in-image."""
    out = subprocess.check_output(["readelf", "-r", "-W", str(elf_path)], text=True)
    cur_sec = "<unknown>"
    sec_re = re.compile(r"^Relocation section '([^']+)'")
    rel_re = re.compile(
        r"^\s*([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+(\S+)(?:\s+([0-9a-fA-F]+)\s+(.*))?$"
    )
    errors = []
    checked = 0

    for line in out.splitlines():
        sm = sec_re.match(line)
        if sm:
            cur_sec = sm.group(1)
            continue
        rm = rel_re.match(line)
        if not rm:
            continue

        checked += 1
        offset = int(rm.group(1), 16)
        info = int(rm.group(2), 16)
        rtype = rm.group(3)
        sym_idx = info >> 32
        sym_val = int(rm.group(4), 16) if rm.group(4) is not None else 0
        sym_expr = (rm.group(5) or "").strip()
        target_name, addend = parse_addend(sym_expr) if sym_expr else ("<none>", 0)

        sym_rec = by_idx.get(sym_idx)
        owner = find_containing_symbol(by_idx, offset)
        owner_desc = f" in symbol '{owner}'" if owner else ""
        target_desc = sym_expr if sym_expr else (sym_rec["name"] if sym_rec else f"sym#{sym_idx}")

        if rtype not in ALLOWED_RELOCS:
            errors.append(
                f"mknapp.py: unsupported relocation {rtype} in {cur_sec} at 0x{offset:x}"
                f"{owner_desc} targeting '{target_desc}' "
                f"(only R_X86_64_PC32 and R_X86_64_PLT32 resolved within the image are allowed)"
            )
            continue

        if sym_rec is None or sym_rec["ndx"] in ("UND", "ABS"):
            errors.append(
                f"mknapp.py: unresolved or absolute symbol '{target_desc}' for {rtype} "
                f"in {cur_sec} at 0x{offset:x}{owner_desc}"
            )
            continue

        if offset + 4 > image_len:
            errors.append(
                f"mknapp.py: relocation {rtype} in {cur_sec} at 0x{offset:x}{owner_desc} "
                f"lies outside image (size=0x{image_len:x})"
            )
            continue

        # Target symbol and resolved address (allowing PC-relative -4/-8 displacement bias)
        # must stay within the flat image footprint.
        resolved_sym = sym_rec["val"]
        target_addr = resolved_sym + addend
        if resolved_sym >= image_len or target_addr < -16 or target_addr > image_len:
            errors.append(
                f"mknapp.py: relocation {rtype} in {cur_sec} at 0x{offset:x}{owner_desc} "
                f"targeting '{target_name}' (0x{resolved_sym:x} + {addend}) resolves outside "
                f"image [0, 0x{image_len:x})"
            )

    if errors:
        for e in errors:
            print(e, file=sys.stderr)
        return False, checked
    return True, checked


def main():
    if len(sys.argv) != 5:
        print("usage: mknapp.py elf bin out name", file=sys.stderr)
        return 1
    elf, binary, out, name = sys.argv[1:5]
    data = Path(binary).read_bytes()
    by_idx, syms = parse_symtab(elf)

    ok, nrelocs = validate_relocations(elf, len(data), by_idx)
    if not ok:
        return 1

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
    print(f"{out}: NAPP64-x86_64-PIC {name} image={len(data)}B relocs={nrelocs} "
          f"main=0x{syms['app_main']:x} key=0x{syms['snake_key']:x} "
          f"timer=0x{syms['snake_timer']:x} draw=0x{syms['snake_draw']:x}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
