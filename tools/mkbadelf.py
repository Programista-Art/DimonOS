#!/usr/bin/env python3
"""Generate a deterministic malformed ELF64 corpus for Phase 1C negative testing.

Verifies the reference static PIE binary (SPAWNER.ELF) has genuine ET_DYN,
PT_DYNAMIC, and R_X86_64_RELATIVE relocations, then writes 14 targeted malformed
ELF64 test files into the output directory (all valid 8.3 names for FAT16).
"""

import argparse
import struct
from pathlib import Path

ET_EXEC = 2
ET_DYN = 3
EM_X86_64 = 62
EM_386 = 3

PT_LOAD = 1
PT_DYNAMIC = 2
PT_INTERP = 3
PT_GNU_STACK = 0x6474E551

PF_X = 0x1
PF_W = 0x2
PF_R = 0x4

DT_NULL = 0
DT_NEEDED = 1
DT_RELA = 7
DT_RELASZ = 8
DT_RELAENT = 9

R_X86_64_64 = 1
R_X86_64_RELATIVE = 8

EHDR_FMT = "<16sHHIQQQIHHHHHH"
PHDR_FMT = "<IIQQQQQQ"
DYN_FMT = "<qQ"
RELA_FMT = "<QQq"


def build_synthetic_elf(
    *,
    ident=None,
    e_type=ET_EXEC,
    e_machine=EM_X86_64,
    e_entry=0x400100,
    phdrs=None,
    file_size=512,
):
    if ident is None:
        ident = b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 8
    if phdrs is None:
        phdrs = [
            (PT_LOAD, PF_R | PF_X, 0, 0x400000, 0x400000, 0x200, 0x200, 0x1000),
        ]
    buf = bytearray(file_size)
    ehdr = struct.pack(
        EHDR_FMT,
        ident,
        e_type,
        e_machine,
        1,          # e_version
        e_entry,
        64,         # e_phoff
        0,          # e_shoff
        0,          # e_flags
        64,         # e_ehsize
        56,         # e_phentsize
        len(phdrs), # e_phnum
        0,          # e_shentsize
        0,          # e_shnum
        0,          # e_shstrndx
    )
    buf[0:64] = ehdr
    for idx, ph in enumerate(phdrs):
        off = 64 + idx * 56
        buf[off:off + 56] = struct.pack(PHDR_FMT, *ph)
    # Put a harmless ud2 at entry offset 0x100 in case anything ever jumped there.
    if file_size >= 0x102:
        buf[0x100:0x102] = b"\x0f\x0b"
    return bytes(buf)


def inspect_valid_pie(raw):
    eh = struct.unpack_from(EHDR_FMT, raw, 0)
    ident, e_type, e_machine = eh[0], eh[1], eh[2]
    e_phoff, e_phentsize, e_phnum = eh[5], eh[9], eh[10]
    assert ident[:4] == b"\x7fELF" and ident[4] == 2 and ident[5] == 1
    assert e_type == ET_DYN and e_machine == EM_X86_64
    assert e_phentsize == 56 and e_phnum >= 2

    loads = []
    dyn_ph = None
    exec_vaddr = None
    for i in range(e_phnum):
        ph = struct.unpack_from(PHDR_FMT, raw, e_phoff + i * 56)
        p_type, p_flags, p_off, p_vaddr, _paddr, p_filesz, p_memsz, _align = ph
        if p_type == PT_LOAD:
            loads.append((p_flags, p_off, p_vaddr, p_filesz, p_memsz))
            if (p_flags & PF_X) and exec_vaddr is None:
                exec_vaddr = p_vaddr
        elif p_type == PT_DYNAMIC:
            dyn_ph = (p_off, p_filesz)

    assert dyn_ph is not None, "Reference static PIE must contain PT_DYNAMIC"
    assert exec_vaddr is not None, "Reference static PIE must contain an executable PT_LOAD"

    dyn_off, dyn_sz = dyn_ph
    rela_va = None
    rela_sz = 0
    rela_ent = 0
    for i in range(dyn_sz // 16):
        d_tag, d_val = struct.unpack_from(DYN_FMT, raw, dyn_off + i * 16)
        if d_tag == DT_NULL:
            break
        if d_tag == DT_RELA:
            rela_va = d_val
        elif d_tag == DT_RELASZ:
            rela_sz = d_val
        elif d_tag == DT_RELAENT:
            rela_ent = d_val

    assert rela_va is not None and rela_sz >= 24 and rela_ent == 24, (
        f"Reference static PIE must emit DT_RELA R_X86_64_RELATIVE entries "
        f"(got rela_va={rela_va}, rela_sz={rela_sz}, rela_ent={rela_ent})"
    )

    rela_file_off = None
    for _fl, p_off, p_vaddr, p_filesz, _memsz in loads:
        if p_vaddr <= rela_va and (rela_va - p_vaddr) + rela_sz <= p_filesz:
            rela_file_off = p_off + (rela_va - p_vaddr)
            break
    assert rela_file_off is not None, "Could not map DT_RELA into a PT_LOAD segment"

    count = rela_sz // 24
    for i in range(count):
        _roff, r_info, _radd = struct.unpack_from(RELA_FMT, raw, rela_file_off + i * 24)
        assert (r_info & 0xFFFFFFFF) == R_X86_64_RELATIVE and (r_info >> 32) == 0, (
            f"Unexpected relocation in reference static PIE: r_info=0x{r_info:x}"
        )

    return dyn_off, rela_file_off, count, exec_vaddr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref-pie", required=True, help="Valid static PIE ELF64 with R_X86_64_RELATIVE (e.g. SPAWNER.ELF)")
    ap.add_argument("--out-dir", required=True, help="Output directory for /BAD/*.ELF corpus")
    args = ap.parse_args()

    ref_raw = Path(args.ref_pie).read_bytes()
    dyn_off, rela_off, rela_count, exec_vaddr = inspect_valid_pie(ref_raw)

    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)

    # 1. Truncated header (32 bytes < 64) -> -DIMON_ENOEXEC
    (out / "TRUNC.ELF").write_bytes(build_synthetic_elf()[:32])

    # 2. Bad ELF magic -> -DIMON_ENOEXEC
    (out / "MAGIC.ELF").write_bytes(
        build_synthetic_elf(ident=b"XELF\x02\x01\x01\x00" + b"\x00" * 8)
    )

    # 3. Wrong class (ELFCLASS32 = 1) -> -DIMON_ENOEXEC
    (out / "CLASS32.ELF").write_bytes(
        build_synthetic_elf(ident=b"\x7fELF\x01\x01\x01\x00" + b"\x00" * 8)
    )

    # 4. Wrong machine (EM_386 = 3) -> -DIMON_ENOEXEC
    (out / "MACH.ELF").write_bytes(build_synthetic_elf(e_machine=EM_386))

    # 5. Overlapping PT_LOAD virtual pages -> -DIMON_ENOEXEC
    (out / "OVERLAP.ELF").write_bytes(
        build_synthetic_elf(
            phdrs=[
                (PT_LOAD, PF_R | PF_X, 0, 0x400000, 0x400000, 0x200, 0x1200, 0x1000),
                (PT_LOAD, PF_R | PF_W, 0, 0x401000, 0x401000, 0x200, 0x200, 0x1000),
            ]
        )
    )

    # 6. W+X PT_LOAD segment -> -DIMON_EACCES
    (out / "WXSEG.ELF").write_bytes(
        build_synthetic_elf(
            phdrs=[
                (PT_LOAD, PF_R | PF_W | PF_X, 0, 0x400000, 0x400000, 0x200, 0x200, 0x1000),
            ]
        )
    )

    # 7. p_filesz > p_memsz -> -DIMON_ENOEXEC
    (out / "FILESZ.ELF").write_bytes(
        build_synthetic_elf(
            phdrs=[
                (PT_LOAD, PF_R | PF_X, 0, 0x400000, 0x400000, 0x200, 0x100, 0x1000),
            ]
        )
    )

    # 8. p_offset + p_filesz 64-bit integer overflow -> -DIMON_ENOEXEC
    (out / "OFFOVF.ELF").write_bytes(
        build_synthetic_elf(
            phdrs=[
                (PT_LOAD, PF_R | PF_X, 0xFFFFFFFFFFFFF000, 0x400000, 0x400000, 0x2000, 0x2000, 0x1000),
            ]
        )
    )

    # 9. PT_LOAD in kernel virtual address space -> -DIMON_EINVAL
    (out / "KERNVA.ELF").write_bytes(
        build_synthetic_elf(
            e_entry=0xFFFFFFFF80200100,
            phdrs=[
                (PT_LOAD, PF_R | PF_X, 0, 0xFFFFFFFF80200000, 0xFFFFFFFF80200000, 0x200, 0x200, 0x1000),
            ],
        )
    )

    # 10. PT_INTERP dynamic interpreter present -> -DIMON_ENOEXEC
    (out / "INTERP.ELF").write_bytes(
        build_synthetic_elf(
            phdrs=[
                (PT_LOAD, PF_R | PF_X, 0, 0x400000, 0x400000, 0x200, 0x200, 0x1000),
                (PT_INTERP, PF_R, 0x180, 0x400180, 0x400180, 16, 16, 1),
            ]
        )
    )

    # 11. Executable PT_GNU_STACK -> -DIMON_EACCES
    (out / "XSTACK.ELF").write_bytes(
        build_synthetic_elf(
            phdrs=[
                (PT_LOAD, PF_R | PF_X, 0, 0x400000, 0x400000, 0x200, 0x200, 0x1000),
                (PT_GNU_STACK, PF_R | PF_W | PF_X, 0, 0, 0, 0, 0, 16),
            ]
        )
    )

    # 12. Unsupported relocation type (R_X86_64_64 with sym=1) -> -DIMON_ENOEXEC
    badrel = bytearray(ref_raw)
    r_off, _r_info, r_add = struct.unpack_from(RELA_FMT, badrel, rela_off)
    struct.pack_into(RELA_FMT, badrel, rela_off, r_off, (1 << 32) | R_X86_64_64, r_add)
    (out / "BADREL.ELF").write_bytes(bytes(badrel))

    # 13. R_X86_64_RELATIVE targeting non-writable R-X .text segment -> -DIMON_EACCES
    relrowr = bytearray(ref_raw)
    _r_off, r_info, r_add = struct.unpack_from(RELA_FMT, relrowr, rela_off)
    struct.pack_into(RELA_FMT, relrowr, rela_off, exec_vaddr, r_info, r_add)
    (out / "RELROWR.ELF").write_bytes(bytes(relrowr))

    # 14. DT_NEEDED shared library dependency in PT_DYNAMIC -> -DIMON_ENOEXEC
    needed = bytearray(ref_raw)
    struct.pack_into(DYN_FMT, needed, dyn_off, DT_NEEDED, 0)
    (out / "NEEDED.ELF").write_bytes(bytes(needed))

    print(
        f"mkbadelf: verified {args.ref_pie} (ET_DYN, {rela_count} R_X86_64_RELATIVE relocs), "
        f"generated 14 malformed ELF64 test cases in {out}"
    )


if __name__ == "__main__":
    main()
