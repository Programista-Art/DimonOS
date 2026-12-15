# Dimon OS Phase 1C Design Note — Static PIE ELF64 Loader & User Runtime

- **Status:** Active design for Milestone 1C (Phase 1 Core)
- **Depends on:** Milestone 1A (`docs/PHASE1A_MEMORY_DESIGN.md`), Milestone 1B (`docs/PHASE1B_USERMODE_DESIGN.md`, `docs/SYSCALL_ABI.md`)
- **Scope:** Hostile-input static PIE (`ET_DYN`) and `ET_EXEC` ELF64 loader from the FAT16 root filesystem, `R_X86_64_RELATIVE` relocation engine, SysV AMD64 initial stack with auxiliary vector (`auxv`), minimal static-PIE user runtime (`user/crt0.S`, `user/libdimon`), and `DIMON_SYS_SPAWN` (Syscall ABI v2). Removes the temporary Milestone 1B flat user loader while keeping NAPP64 for in-kernel desktop apps until Milestone 1F.

---

## 1. Supported ELF64 Subset

Dimon OS loads **standalone static PIE (`ET_DYN`)** and **non-PIE static (`ET_EXEC`)** x86_64 ELF64 executables from the active FAT16 filesystem (`dimonfs`). Dynamic linking (shared objects, `PT_INTERP`, PLT/GOT symbol resolution) is explicitly unsupported and rejected.

| Property | Accepted Value(s) |
|---|---|
| Magic (`e_ident[0..3]`) | `0x7F, 'E', 'L', 'F'` |
| Class (`e_ident[EI_CLASS]`) | `ELFCLASS64` (`2`) |
| Endianness (`e_ident[EI_DATA]`) | `ELFDATA2LSB` (`1`) |
| Ident version (`e_ident[EI_VERSION]`) | `EV_CURRENT` (`1`) |
| OS ABI (`e_ident[EI_OSABI]`) | `ELFOSABI_NONE` (`0`) or `ELFOSABI_LINUX` (`3`) |
| ABI version (`e_ident[EI_ABIVERSION]`) | `0` |
| Object type (`e_type`) | `ET_DYN` (`3`, static PIE — preferred) or `ET_EXEC` (`2`) |
| Machine (`e_machine`) | `EM_X86_64` (`62`) |
| Object version (`e_version`) | `EV_CURRENT` (`1`) |
| Header size (`e_ehsize`) | `64` (`sizeof(Elf64_Ehdr)`) |
| Program header size (`e_phentsize`) | `56` (`sizeof(Elf64_Phdr)`) |
| Program header count (`e_phnum`) | `1 .. 32` (`ELF_MAX_PHDRS = 32`) |
| Loadable segments (`PT_LOAD`) | `1 .. 16` (`ELF_MAX_LOAD_SEGS = 16`) |
| File size | `64 .. 4194304` bytes (`ELF_MAX_FILE_SIZE = 4 MiB`) |
| Image memory footprint | `<= ELF_MAX_IMAGE_PAGES` (`16384` pages = `64 MiB`), bounded by per-process `max_pages` (default `64 MiB`, hard ceiling `256 MiB`) and the global user page budget |

### Allowed & Rejected Program Header Types

| `p_type` | Handling |
|---|---|
| `PT_LOAD` (`1`) | Validated and mapped into the user address space with exact W^X permissions |
| `PT_DYNAMIC` (`2`) | At most one allowed; parsed exclusively to validate and collect `DT_RELA` (`R_X86_64_RELATIVE`) relocations |
| `PT_GNU_STACK` (`0x6474e551`) | Must NOT have `PF_X` set; executable stack request rejected with `-DIMON_EACCES` |
| `PT_GNU_RELRO` (`0x6474e552`) | At most one allowed; validated inside a `PT_LOAD` segment and remapped read-only (`R--`, clearing `PTE_WRITABLE`) after `R_X86_64_RELATIVE` relocations complete |
| `PT_NULL`, `PT_PHDR`, `PT_NOTE`, `PT_GNU_EH_FRAME`, `PT_GNU_PROPERTY` | Ignored (metadata/informational headers) |
| `PT_INTERP` (`3`) | **Rejected** (`-DIMON_ENOEXEC`) — dynamic interpreter unsupported |
| `PT_SHLIB` (`5`), `PT_TLS` (`7`), any unknown type | **Rejected** (`-DIMON_ENOEXEC`) |

---

## 2. Hostile Input Validation Rules

Every ELF file read from disk or passed to `elf64_load_image()` is treated as completely untrusted. **All header, segment, overlap, budget, entry-point, and relocation checks complete BEFORE any physical frame is allocated or mapped**, except where a final OOM during page mapping triggers a full `vmm_as_destroy()` rollback with zero frame leaks.

1. **Header & Program Header Table Bounds:**
   - Reject `buf == NULL`, `buf_len < 64`, or `buf_len > ELF_MAX_FILE_SIZE` (`-DIMON_ENOEXEC`).
   - Verify all `e_ident`, `e_type`, `e_machine`, `e_version`, `e_ehsize`, `e_phentsize`, and `1 <= e_phnum <= 32` checks (`-DIMON_ENOEXEC`).
   - Require `e_phoff >= sizeof(Elf64_Ehdr)`, overflow-free `phdr_bytes = (uint64_t)e_phnum * 56`, and `e_phoff <= buf_len && phdr_bytes <= buf_len - e_phoff` (`-DIMON_ENOEXEC`).

2. **ASLR Entropy Source & Load Bias Selection:**
   - Entropy source (`arch_random_u64()`): prefers hardware `RDSEED` (CPUID 7.0 EBX bit 18, up to 16 retries), falls back to hardware `RDRAND` (CPUID 1 ECX bit 30, up to 16 retries), and falls back to a TSC-mixed SplitMix64 PRNG when neither is available (logged at boot as `[WARN] CPU lacks RDSEED/RDRAND; ASLR using weak TSC-mixed PRNG fallback`).
   - Per-region ASLR entropy:
     - **PIE load bias (`ET_DYN`):** **28 bits** (`2^28` 4 KiB-aligned slots in `[0x0000000100000000, 0x0000010100000000)` = `[4 GiB, 1028 GiB)`). `ET_EXEC` uses `load_bias = 0`.
     - **Anonymous mmap base:** **28 bits** (`2^28` 4 KiB-aligned slots in `[0x0000100000000000, 0x0000110000000000)` inside the 16 TiB `[16 TiB, 32 TiB)` arena).
     - **User stack top:** **28 bits** (`2^28` 4 KiB-aligned slots inside `[0x00007EFF00000000, 0x00007FFFFFFFF000]`), with a 4 KiB unmapped guard page directly below each process's randomized `stack_base`.

3. **Per-`PT_LOAD` Validation:**
   - Reject `p_filesz > p_memsz` (`-DIMON_ENOEXEC`). Empty `p_filesz == 0 && p_memsz == 0` `PT_LOAD` headers (emitted by GNU `ld` for empty read-only sections such as `.eh_frame`) still undergo full flag, congruence, and user VA checks, then map zero pages.
   - Overflow-free file range check: `p_offset <= buf_len && p_filesz <= buf_len - p_offset` (`-DIMON_ENOEXEC`).
   - Page alignment & congruence:
     - `(p_offset & 0xFFFULL) == (p_vaddr & 0xFFFULL)` is mandatory (`-DIMON_ENOEXEC`).
     - If `p_align > 1`: `p_align` must be a power of two and `(p_offset & (p_align - 1)) == (p_vaddr & (p_align - 1))` (`-DIMON_ENOEXEC`).
   - Strict W^X and flag hygiene:
     - Reject unknown flag bits `(p_flags & ~(PF_R | PF_W | PF_X)) != 0` (`-DIMON_ENOEXEC`).
     - Reject missing `PF_R` (`-DIMON_EACCES`, x86_64 page tables have no write-only or execute-only mappings).
     - Reject `(p_flags & PF_W) && (p_flags & PF_X)` (`-DIMON_EACCES`, strict W^X).
   - Overflow-free virtual range & user-space bounds:
     - Compute `vaddr = load_bias + p_vaddr` (reject wraparound), `vend = vaddr + p_memsz` (reject wraparound).
     - Compute `page_start = vaddr & ~0xFFFULL` and `page_end = (vend + 0xFFFULL) & ~0xFFFULL` (reject wraparound).
     - Require `page_start >= USER_VA_MIN` (`0x1000`) and `page_end <= USER_IMAGE_MAX` (`USER_MMAP_BASE = 0x0000001000000000`) and `page_end > page_start`. Violations (including kernel-half or stack-overlapping addresses) return `-DIMON_EINVAL`.
   - Non-overlapping virtual page ranges:
     - Compare `[page_start, page_end)` against every previously validated `PT_LOAD` segment. Any overlap (`a.start < b.end && b.start < a.end`) is rejected with `-DIMON_ENOEXEC`.
   - Per-process memory budget:
     - Accumulate `total_image_pages += (page_end - page_start) / PAGE_SIZE`.
     - Reject if `total_image_pages > ELF_MAX_IMAGE_PAGES` or `total_image_pages + (USER_STACK_SIZE / PAGE_SIZE) > max_pages` (`-DIMON_ENOMEM`).

4. **Entry Point & `AT_PHDR` Validation:**
   - Compute `entry_va = load_bias + e_entry` (reject wraparound).
   - Require `entry_va` to lie inside `[seg.vaddr, seg.vaddr + seg.p_filesz)` of a `PT_LOAD` segment with `PF_X` set (`-DIMON_ENOEXEC`).
   - If the program header table `[e_phoff, e_phoff + phdr_bytes)` lies completely inside some `PT_LOAD` segment's file-backed region `[p_offset, p_offset + p_filesz)`, set `AT_PHDR = seg.vaddr + (e_phoff - seg.p_offset)`; otherwise `AT_PHDR = 0`.

---

## 3. Relocation Handling (`PT_DYNAMIC` / `DT_RELA`)

Static PIE binaries linked with `gcc -m64 -nostdlib -static-pie` emit a `PT_DYNAMIC` segment and a `DT_RELA` table containing `R_X86_64_RELATIVE` entries for data pointers (for example, static pointer tables such as `static const char *const table[] = { ... };`).

When `PT_DYNAMIC` is present:
1. Require at most one `PT_DYNAMIC` header, file-backed (`p_offset <= buf_len && p_filesz <= buf_len - p_offset`), non-empty, and a multiple of `sizeof(Elf64_Dyn)` (`16` bytes).
2. Iterate `Elf64_Dyn` entries until `DT_NULL` or the end of `PT_DYNAMIC`:
   - Reject `DT_NEEDED` (`1`), non-zero `DT_PLTRELSZ` (`2`), `DT_JMPREL` (`23`), `DT_REL` (`17`), non-zero `DT_RELSZ` (`18`), `DT_RELR` (`36`), or non-zero `DT_RELRSZ` (`35`) with `-DIMON_ENOEXEC`.
   - Reject `DT_TEXTREL` (`22`) or `DT_FLAGS` (`30`) with `DF_TEXTREL` (`0x4`) set with `-DIMON_EACCES`.
   - Record `DT_RELA` (`7`), `DT_RELASZ` (`8`), and `DT_RELAENT` (`9`).
3. If `DT_RELA` or non-zero `DT_RELASZ` is present:
   - Require `DT_RELA` present, `DT_RELAENT == sizeof(Elf64_Rela)` (`24`), `DT_RELASZ % 24 == 0`, and `DT_RELASZ <= ELF_MAX_RELA_BYTES` (`64 KiB`).
   - Resolve link-time virtual range `[DT_RELA, DT_RELA + DT_RELASZ)` through a single `PT_LOAD` segment's `[p_vaddr, p_vaddr + p_filesz)` to a verified file range inside `buf`.
   - Pre-validate **every** `Elf64_Rela` entry before mapping memory:
     - `ELF64_R_TYPE(r_info) == R_X86_64_RELATIVE` (`8`) and `ELF64_R_SYM(r_info) == 0`; any other relocation type or symbol reference is rejected with `-DIMON_ENOEXEC`.
     - `target_va = load_bias + r_offset` and `target_va + 8` must not overflow.
     - `[target_va, target_va + 8)` must lie completely inside a `PT_LOAD` segment with `PF_W` set (writable data only; never read-only or executable code). Otherwise reject with `-DIMON_EACCES`.
4. After all `PT_LOAD` frames are allocated, zeroed, copied, and mapped with exact W^X PTEs (`PF_W -> RW-|NX`, `PF_X -> R-X`, `PF_R -> R--|NX`, all with `PTE_USER | PTE_OWNED`), apply each relocation via `vmm_as_query_pte()` + `vmm_phys_to_hhdm()`:
   ```text
   *(uint64_t *)(target_va) = load_bias + (uint64_t)r_addend
   ```
   Writes handle unaligned or page-crossing 8-byte targets byte-by-byte through per-page PTE lookups so a hostile unaligned `r_offset` inside a writable segment can never corrupt an adjacent physical frame.

---

## 4. User Virtual Memory Layout & Initial SysV Stack

```text
0x0000000000000000 .. 0x0000000000000FFF   Unmapped NULL guard page (4 KiB)
0x0000000000001000 .. 0x000001FFFFFFFFFF   ELF64 image region (USER_VA_MIN .. USER_IMAGE_MAX, 2 TiB)
                                           - ET_DYN loaded at 28-bit ASLR 4 KiB-aligned bias
                                             in [0x0000000100000000, 0x0000010100000000)
                                           - ET_EXEC loaded at link-time vaddr (bias = 0)
                                           - Exact W^X per PT_LOAD, all frames PTE_OWNED
                                           - PT_GNU_RELRO pages downgraded to R-- post-relocation
                                           - Leading partial page & BSS tail zero-filled
0x0000100000000000 .. 0x00001FFFFFFFFFFF   Anonymous mmap arena (16 TiB; initial base 28-bit ASLR)
0x00007EFF00000000 .. 0x00007FFFFFFFEFFF   Randomized user stack window (28-bit ASLR; 16 KiB RW-
                                           stack + 4 KiB unmapped guard page directly below)
0x00007FFFFFFFF000 .. 0x00007FFFFFFFFFFF   Unmapped top canonical guard page
0xFFFF800000000000 .. 0xFFFFFFFFFFFFFFFF   Shared kernel higher half (supervisor-only)
```

### Initial Stack Frame (`_start` Entry, System V AMD64 ABI)

Per the System V AMD64 ABI, `%rsp` is **16-byte aligned** (`(%rsp & 15) == 0`) on entry to `_start`, and `argv[0]` is stored as a NUL-terminated string immediately below `USER_STACK_TOP`:

```text
High address: USER_STACK_TOP (0x00007FFFFFFFF000)
              [ argv[0] NUL-terminated string bytes (e.g. "/BIN/SPAWNER.ELF\0") ]
              [ 0..15 bytes zero padding so frame starts 16-byte aligned ]
rsp + 104:    0                  (AT_NULL value)
rsp +  96:    AT_NULL   (0)
rsp +  88:    entry_va           (runtime entry RIP)
rsp +  80:    AT_ENTRY  (9)
rsp +  72:    4096               (PAGE_SIZE)
rsp +  64:    AT_PAGESZ (6)
rsp +  56:    e_phnum
rsp +  48:    AT_PHNUM  (5)
rsp +  40:    at_phdr            (runtime phdr address, or 0)
rsp +  32:    AT_PHDR   (3)
rsp +  24:    0                  (envp[0] = NULL)
rsp +  16:    0                  (argv[1] = NULL)
rsp +   8:    &argv0_string      (argv[0])
rsp +   0:    1                  (argc = 1)        <-- initial %rsp (16-byte aligned)
```

---

## 5. User Runtime (`user/crt0.S` & `user/libdimon`)

User programs are built with no libc as static PIE ELF64 binaries:
```sh
gcc -m64 -ffreestanding -fno-builtin -fno-stack-protector -fno-asynchronous-unwind-tables \
    -fpie -O2 -Wall -Wextra -Werror -c ...
gcc -m64 -nostdlib -static-pie -s -Wl,-z,noexecstack,-z,max-page-size=0x1000,--build-id=none \
    crt0.o libdimon.o app.o -o app.elf
```

- `user/crt0.S` defines `_start`: verifies 16-byte stack alignment (exiting with a distinctive failure code `-99` if violated), zeroes `%rbp`, loads `rdi = argc`, `rsi = argv`, `rdx = auxv` (skipping `argv` and `envp` NULL terminators), invokes `call main` (preserving `rsp % 16 == 8` on entry to `main`), and passes the return value of `main` to `DIMON_SYS_EXIT`.
- `user/libdimon.h` / `user/libdimon.c` provide inline/C syscall wrappers (`dimon_exit`, `dimon_debug_write`, `dimon_yield`, `dimon_get_pid`, `dimon_mem_map_anon`, `dimon_mem_unmap`, `dimon_spawn`) and tiny helpers (`dimon_strlen`, `dimon_puts`, `dimon_auxv_get`).

---

## 6. Error Codes

| Error Code | Value | Returned When |
|---|---:|---|
| `-DIMON_EPERM` | `-1` | `require_smep_smap=1` set while CPU lacks SMEP/SMAP, or non-user caller |
| `-DIMON_ENOENT` | `-2` | Executable path does not exist on the mounted filesystem, or no root disk mounted |
| `-DIMON_ENOEXEC` | `-8` | Invalid ELF magic/class/endian/machine/type/header/phdr bounds, `p_filesz > p_memsz`, congruence failure, overlapping `PT_LOAD`, `PT_INTERP`, `DT_NEEDED`, unsupported relocation type/symbol, bad entry point, file truncated or `> 256 KiB` |
| `-DIMON_ENOMEM` | `-12` | Out of physical frames, heap buffer allocation failure, image exceeds `ELF_MAX_IMAGE_PAGES` / `g_proc_max_pages`, or thread table full |
| `-DIMON_EACCES` | `-13` | W^X violation (`PF_W | PF_X`), missing `PF_R`, executable `PT_GNU_STACK`, `DT_TEXTREL`, relocation target outside a writable `PT_LOAD`, or target path is a directory |
| `-DIMON_EFAULT` | `-14` | Invalid, unmapped, or kernel-space `path` pointer passed to `DIMON_SYS_SPAWN` |
| `-DIMON_EINVAL` | `-22` | Empty/relative/malformed `path`, control characters or `..` in `path`, or `PT_LOAD` virtual address outside `[USER_VA_MIN, USER_IMAGE_MAX)` |
| `-DIMON_ENAMETOOLONG` | `-36` | `path` string in `DIMON_SYS_SPAWN` is not NUL-terminated within `DIMON_SPAWN_PATH_MAX` (`128`) bytes |

---

## 7. Spawn Policy, Concurrency & Known Phase 1C Scope Limits

- **Executable Directory Allowlist (First Step Toward Capabilities):** Ring 3 `DIMON_SYS_SPAWN` only allows direct binaries inside `/BIN/` so an untrusted process cannot execute files written to other directories. Future milestones will replace path allowlists with explicit capability handles.
- **Process & Memory Limits:** Each parent process may have at most `DIMON_PROC_MAX_CHILDREN = 4` concurrent live children, and the system enforces a global user process cap of `DIMON_MAX_USER_PROCS = 12` (returning `-DIMON_EAGAIN` when full). Per-process memory limits are passed to `spawn(path, max_pages)` (default `64 MiB`, hard max `256 MiB`, non-escalatable by children), and a global user page budget reserves at least `32 MiB` or `25%` of free physical RAM strictly for the kernel.
- **Interrupt-Enabled Spawn:** File reading (`fs_lock()` yield-mutex), ELF validation, PMM frame allocation, segment copying, relocation, and stack setup all run with hardware interrupts enabled (`IF=1`). Interrupts are masked (`irq_save()`) only around short critical sections (slot reservation/publication, `kmalloc`/`kfree`, PMM/VMM leaf updates, and global budget counters); Milestone 1E will replace these with SMP spinlocks.
- **`PT_GNU_RELRO` enforcement:** User programs are linked with `-Wl,-z,relro,-z,now`, and after applying `R_X86_64_RELATIVE` relocations the kernel downgrades all fully covered `PT_GNU_RELRO` pages from `RW-` to `R--` via `vmm_as_protect_user_page()`.
- **No `waitpid()` / argv passing beyond `argv[0]` yet:** `DIMON_SYS_SPAWN(path)` launches an independent process with `argc = 1, argv[0] = path` and returns its positive PID. IPC and richer process control are deferred to later milestones.
- **NAPP64 retention:** In-kernel NAPP64 v2 desktop apps remain intact until Milestone 1F migrates the window manager to user space.
