# Dimon OS System Call ABI (x86_64)

- **ABI Version:** `4` (`DIMON_SYSCALL_ABI_VERSION = 4`)
- **Architecture:** `x86_64` (Ring 3 -> Ring 0 via `syscall` / `sysretq`)
- **Shared Header:** `arch/x86/syscall.h`
- **Compatibility:** ABI v4 is strictly additive over ABI v1–v3; syscall numbers `0..6` are unchanged (`7..9` add SMP affinity and CPU query syscalls).

---

## 1. Calling Convention

User code invokes kernel services using the x86_64 `syscall` instruction:

| Register | Direction | Role |
|---|---|---|
| `rax` | In / Out | Syscall number on entry; signed 64-bit result (`>= 0`) or negated errno (`< 0`) on exit |
| `rdi` | In | Argument 1 |
| `rsi` | In | Argument 2 |
| `rdx` | In | Argument 3 |
| `r10` | In | Argument 4 (replaces `rcx`, which `syscall` overwrites) |
| `r8` | In | Argument 5 |
| `r9` | In | Argument 6 |
| `rcx` | Clobbered | Saved user `RIP` (overwritten by hardware `syscall`) |
| `r11` | Clobbered | Saved user `RFLAGS` (overwritten by hardware `syscall`) |
| `rbx, rbp, rsp, r12–r15` | Preserved | Callee-saved registers preserved across every syscall |

All user-supplied arguments are treated as **hostile**: pointers are validated to lie strictly inside canonical user space `[0x0000000000001000, 0x0000800000000000)` without integer overflow, and all dereferences go through `copy_from_user` / `copy_to_user` with exception fixup recovery.

---

## 2. Error Codes

Errors are returned in `rax` as negative 64-bit integers (`-ERRNO`):

| Name | Value | Meaning |
|---|---:|---|
| `DIMON_EPERM` | `1` (`-1`) | Operation not permitted (e.g., `require_smep_smap=1` without hardware SMEP/SMAP) |
| `DIMON_ENOENT` | `2` (`-2`) | File or executable path does not exist |
| `DIMON_ENOEXEC` | `8` (`-8`) | Invalid, malformed, or unsupported ELF64 executable format |
| `DIMON_EAGAIN` | `11` (`-11`) | Process table full, global user process limit (`12`), or per-process live child limit (`4`) reached |
| `DIMON_ENOMEM` | `12` (`-12`) | Out of physical memory, per-process page limit, global user page budget, or user VA exhausted |
| `DIMON_EACCES` | `13` (`-13`) | Permission denied (W^X `PROT_WRITE | PROT_EXEC`, executable stack, non-writable relocation target, or path is a directory) |
| `DIMON_EFAULT` | `14` (`-14`) | Bad user pointer, out-of-range pointer, or page fault during user copy |
| `DIMON_EEXIST` | `17` (`-17`) | Requested fixed address range overlaps an existing mapping |
| `DIMON_EINVAL` | `22` (`-22`) | Invalid argument (alignment, zero/excessive size, overflow, invalid flags, unmapped range, bad path, out-of-range segment) |
| `DIMON_ENAMETOOLONG` | `36` (`-36`) | Path string exceeds `DIMON_SPAWN_PATH_MAX` (`128` bytes including NUL terminator) |
| `DIMON_ENOSYS` | `38` (`-38`) | Unknown or unimplemented syscall number |

---

## 3. Fixed Syscall Table (ABI v4)

| # | ABI | Constant | Signature | Summary |
|---:|---:|---|---|---|
| `0` | v1 | `DIMON_SYS_EXIT` | `void exit(int64_t code)` | Terminate the calling user process |
| `1` | v1 | `DIMON_SYS_DEBUG_WRITE` | `int64_t debug_write(const char *buf, size_t len)` | Write UTF-8/ASCII debug text to COM1 |
| `2` | v1 | `DIMON_SYS_YIELD` | `int64_t yield(void)` | Voluntarily yield the remainder of the time slice |
| `3` | v1 | `DIMON_SYS_GET_PID` | `int64_t get_pid(void)` | Return the calling process's PID |
| `4` | v1 | `DIMON_SYS_MEM_MAP_ANON` | `int64_t mem_map_anon(uint64_t addr_hint, size_t len, uint64_t prot)` | Map zero-filled anonymous pages |
| `5` | v1 | `DIMON_SYS_MEM_UNMAP` | `int64_t mem_unmap(uint64_t addr, size_t len)` | Unmap and free anonymous pages |
| `6` | v2/v3 | `DIMON_SYS_SPAWN` | `int64_t spawn(const char *path, uint64_t max_pages)` | Load and start a static PIE / static ELF64 program from `/BIN/` with bounded page quota |
| `7` | v4 | `DIMON_SYS_SET_AFFINITY` | `int64_t set_affinity(uint64_t cpu_mask)` | Narrow the calling process's allowed CPU affinity mask (validated; cannot widen) |
| `8` | v4 | `DIMON_SYS_GET_AFFINITY` | `int64_t get_affinity(uint64_t *out_mask)` | Write the calling process's current 64-bit effective CPU affinity mask to `*out_mask` |
| `9` | v4 | `DIMON_SYS_GET_CPU` | `int64_t get_cpu(void)` | Query the logical CPU index currently executing the calling process |

Any syscall number `>= 10` returns `-DIMON_ENOSYS` (`-38`).

---

## 4. Per-Syscall Specification & Validation Rules

### `0` — `DIMON_SYS_EXIT(int64_t code)`
- Marks the calling user process `TH_ZOMBIE` with exit status `code`, logs `[USER] Process pid=<id> (<name>) exited (code=<code>)` on COM1, switches away to another runnable thread, and never returns.
- All `PTE_OWNED` user pages, user page tables, and the process's kernel stack are freed when the zombie is reaped.

### `1` — `DIMON_SYS_DEBUG_WRITE(const char *buf, size_t len)`
- Writes up to `DIMON_DEBUG_WRITE_MAX = 256` bytes from user buffer `buf` to the kernel debug serial console (COM1).
- **Validation:**
  - `len == 0`: returns `0` without reading `buf`.
  - `len > 256`: returns `-DIMON_EINVAL`.
  - `buf` range check (`buf >= 0x1000`, `buf < 0x0000800000000000`, `len <= 0x0000800000000000 - buf`) and `copy_from_user()`: returns `-DIMON_EFAULT` on invalid/unmapped/kernel/non-canonical pointer.
- **Output sanitization:** Non-printable control bytes (other than `\n`, `\r`, `\t`) are replaced with `.` before emission to COM1.
- **Return:** Number of bytes written (`(int64_t)len`) on success, or negative errno.

### `2` — `DIMON_SYS_YIELD(void)`
- Voluntarily triggers the scheduler (`thread_yield()`) so other ready threads/processes can run.
- **Return:** `0`.

### `3` — `DIMON_SYS_GET_PID(void)`
- **Return:** Positive process identifier (`pid >= 1`) of the calling user process.

### `4` — `DIMON_SYS_MEM_MAP_ANON(uint64_t addr_hint, size_t len, uint64_t prot)`
- Allocates zero-filled physical frames and maps them into the calling process's private anonymous mmap arena `[USER_MMAP_BASE, USER_MMAP_END)` (`[0x0000001000000000, 0x0000002000000000)`), marked `PTE_OWNED | PTE_USER`.
- **Protection flags (`prot`):**
  - `DIMON_PROT_READ  = 1 << 0` (`0x1`)
  - `DIMON_PROT_WRITE = 1 << 1` (`0x2`)
  - `DIMON_PROT_EXEC  = 1 << 2` (`0x4`)
- **Validation:**
  - `len == 0`, `(len & 0xFFF) != 0`, or `len > DIMON_MMAP_MAX_BYTES` (`4 MiB` per call): returns `-DIMON_EINVAL`.
  - Unknown bits (`(prot & ~7ULL) != 0`) or missing `DIMON_PROT_READ`: returns `-DIMON_EINVAL`.
  - Strict W^X violation (`(prot & DIMON_PROT_WRITE) && (prot & DIMON_PROT_EXEC)`): returns `-DIMON_EACCES`.
  - If `addr_hint != 0`:
    - Must be 4 KiB aligned (`(addr_hint & 0xFFF) == 0`).
    - Must not overflow and must satisfy `USER_MMAP_BASE <= addr_hint` and `addr_hint + len <= USER_MMAP_END`; otherwise returns `-DIMON_EINVAL`.
    - Every page in `[addr_hint, addr_hint + len)` must currently be unmapped; otherwise returns `-DIMON_EEXIST`.
  - If `addr_hint == 0`: kernel selects the next free aligned region inside `[USER_MMAP_BASE, USER_MMAP_END)`. If none fits or physical memory is exhausted, any partial mappings are rolled back and `-DIMON_ENOMEM` is returned with zero leaked frames.
- **Return:** Starting user virtual address (`>= USER_MMAP_BASE`) on success, or negative errno.

### `5` — `DIMON_SYS_MEM_UNMAP(uint64_t addr, size_t len)`
- Unmaps and frees owned anonymous pages previously mapped inside `[USER_MMAP_BASE, USER_MMAP_END)`.
- **Validation:**
  - `len == 0`, `(addr & 0xFFF) != 0`, `(len & 0xFFF) != 0`, `len > DIMON_MMAP_MAX_BYTES`, or overflow: returns `-DIMON_EINVAL`.
  - Range must lie strictly inside `[USER_MMAP_BASE, USER_MMAP_END)` (preventing a process from unmapping kernel addresses or reserved code/stack ranges through this syscall): returns `-DIMON_EINVAL`.
  - Every page in `[addr, addr + len)` must currently be mapped and `PTE_OWNED`; if any page in the range is unmapped or non-owned, no page is modified and `-DIMON_EINVAL` is returned.
- **Return:** `0` on success, or negative errno.

### `6` — `DIMON_SYS_SPAWN(const char *path, uint64_t max_pages)` *(ABI v2/v3)*
- Loads a static PIE (`ET_DYN`) or static (`ET_EXEC`) x86_64 ELF64 program from an allowlisted directory on the mounted FAT16 filesystem into a new isolated user address space with W^X segment permissions, a guarded 16 KiB SysV stack (`argc=1`, `argv[0]=path`, `auxv`), and schedules it as a new Ring 3 process.
- **Directory Allowlist (First Step Toward Capabilities):**
  - Ring 3 `DIMON_SYS_SPAWN` restricts execution strictly to direct files inside `/BIN/` (e.g., `/BIN/WORKERA.ELF`). Any path outside `/BIN/` (including writable directories, `/DOCS/`, `/BAD/`, root files, or nested subdirectories under `/BIN/`) is rejected with `-DIMON_EACCES`. Future capability milestones will replace path allowlists with explicit executable handles.
- **Process & Memory Quota Control:**
  - `max_pages` (`rsi`): per-process page cap covering ELF image, stack, anonymous mappings, and FPU save area. `0` selects the default (`DIMON_PROC_DEFAULT_PAGES = 16384` pages = `64 MiB`, clamped to the caller's own `max_pages`). Values `> DIMON_PROC_HARD_MAX_PAGES` (`65536` = `256 MiB`) return `-DIMON_EINVAL`; requesting a higher limit than the calling process's own `max_pages` returns `-DIMON_EPERM`.
  - Global physical memory budget: all user allocations are bounded by `g_user_global_max_pages`, which reserves at least `32 MiB` (`8192` frames) or `25%` of free physical RAM strictly for kernel use (`-DIMON_ENOMEM` on exhaustion).
  - Live child limit (`DIMON_PROC_MAX_CHILDREN = 4` per parent) and global concurrent user process limit (`DIMON_MAX_USER_PROCS = 12`): exceeding either returns `-DIMON_EAGAIN`.
- **Hostile Path Validation:**
  - `path` is copied safely into a kernel buffer up to `DIMON_SPAWN_PATH_MAX = 128` bytes using page-bounded `copy_from_user()` chunks so a short string near an unmapped page boundary never spuriously faults, while an invalid/unmapped/kernel pointer returns `-DIMON_EFAULT`.
  - Missing NUL terminator within `128` bytes: returns `-DIMON_ENAMETOOLONG`.
  - Empty string, relative path (not starting with `'/'`), non-printable ASCII characters (`< 0x20` or `>= 0x7F`), or `".."` path components: returns `-DIMON_EINVAL`.
- **Filesystem & ELF64 Validation:**
  - Missing path or unmounted filesystem: returns `-DIMON_ENOENT`.
  - Path refers to a directory or disallowed prefix: returns `-DIMON_EACCES`.
  - Full hostile ELF64 validation runs with hardware interrupts enabled (`IF=1`), holding interrupts disabled only around short metadata critical sections; failures return `-DIMON_ENOEXEC`, `-DIMON_EACCES`, `-DIMON_EINVAL`, `-DIMON_EAGAIN`, or `-DIMON_ENOMEM` with zero leaked physical frames.
  - When `require_smep_smap=1` (or `-DDIMON_REQUIRE_SMEP_SMAP`) is active on a CPU lacking SMEP or SMAP: returns `-DIMON_EPERM`.
- **Return:** Positive child process identifier (`pid >= 1`) on success, or negative errno.

### `7` — `DIMON_SYS_SET_AFFINITY(uint64_t cpu_mask)` *(ABI v4)*
- Narrows the calling process's allowed logical CPU affinity bitmask to `cpu_mask` (up to `SMP_MAX_CPUS = 64`, bits `0..63`).
- **Validation:**
  - `cpu_mask == 0`: returns `-DIMON_EINVAL`.
  - Widening attempt (`(cpu_mask & ~current_mask) != 0`): returns `-DIMON_EPERM` (a user process may only narrow its own affinity mask, never widen it).
  - No online CPUs selected (`(cpu_mask & online_mask) == 0`): returns `-DIMON_EINVAL`.
- If the calling process is currently executing on a CPU excluded by `cpu_mask`, the kernel yields and migrates it onto an allowed online CPU before returning.
- **Return:** `0` on success, or negative errno.

### `8` — `DIMON_SYS_GET_AFFINITY(uint64_t *out_mask)` *(ABI v4)*
- Writes the calling process's current effective 64-bit online CPU affinity bitmask (`uint64_t`, covering all `SMP_MAX_CPUS = 64` logical CPUs `0..63`) to user memory at `out_mask`.
- **ABI Design Choice (64-bit Mask vs. Signed `rax` Return):**
  - Because Dimon OS supports `SMP_MAX_CPUS = 64`, returning the affinity bitmask directly in `rax` as `int64_t` makes bit 63 (`CPU 63`) indistinguishable from a negative `-ERRNO` error code.
  - Rather than capping `SMP_MAX_CPUS` at 63, `DIMON_SYS_GET_AFFINITY` takes a user output pointer `uint64_t *out_mask` in `rdi`, writes the full 64-bit mask through `copy_to_user()`, and returns `0` on success or a negative errno on error.
- **Validation:**
  - `out_mask` is validated via `copy_to_user()` (`out_mask >= 0x1000`, `out_mask + 8 <= 0x0000800000000000` without overflow, writable mapped user memory with exception fixup recovery).
  - `NULL`, kernel, non-canonical, unmapped, boundary-straddling, or read-only user pointers return `-DIMON_EFAULT` without modifying memory.
- **Return:** `0` on success, or negative errno (`-DIMON_EFAULT`, `-DIMON_EPERM`).

### `9` — `DIMON_SYS_GET_CPU(void)` *(ABI v4)*
- Returns the logical CPU index (`0..SMP_MAX_CPUS-1`) currently executing the calling process.
- **Return:** Non-negative CPU index (`0..63`).
