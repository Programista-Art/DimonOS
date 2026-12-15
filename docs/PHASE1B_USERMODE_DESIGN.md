# Phase 1B Design Note: User Mode (Ring 3), Syscalls, and SMEP/SMAP

## Scope

Milestone 1B introduces Ring 3 user-mode execution, fast system calls (`syscall`/`sysret`), strict user/kernel memory isolation (SMEP/SMAP + `copy_from_user`/`copy_to_user` with exception fixups), per-thread kernel stacks and `CR3` switching, and fault containment so a crashing user process is killed without crashing the kernel or other tasks.

Out of scope for 1B: ELF64 PIE loader (1C), FPU/SSE/AVX `XSAVE` state (1D), ACPI/APIC/SMP (1E), and user-space window manager (1F). Until 1C, user test programs are built as small flat position-independent binaries in the `Makefile` and embedded in the `DIMON_SELFTEST` kernel build.

---

## 1. Process and Thread Model

Phase 1B extends the existing preemptive round-robin `Thread` table (`MAX_THREADS = 8`, 1 kHz PIT with 10 ms quantum) so each slot can host either a kernel thread (`is_user = 0`) or a Ring 3 user process (`is_user = 1`):

- **Slot 0 (`pid = 0`, `"desktop"`):** Master kernel thread running on `kernel_stack_top` with `as = vmm_kernel_as()`.
- **Kernel worker slots (`is_user = 0`):** Use a 16 KiB guarded kernel stack (`vmm_alloc_thread_stack(slot)`), `as = vmm_kernel_as()`.
- **User process slots (`is_user = 1`):**
  - Own a private `VmmAddressSpace` stored inline in the `Thread` struct (no `kmalloc` inside IRQ/reap paths).
  - Own a dedicated 16 KiB guarded kernel stack (`KSTACK_VIRT_BASE + slot * 32 KiB + 4 KiB`) used whenever the CPU transitions from Ring 3 to Ring 0 via `syscall`, interrupt, or exception.
  - Maintain a monotonically increasing `mmap_next` hint cursor within `[USER_MMAP_BASE, USER_MMAP_END)` for anonymous memory allocations.
  - Track lifecycle state: `TH_FREE`, `TH_READY`, `TH_RUNNING`, `TH_ZOMBIE` (plus `exit_code` and `kill_reason`).
- **Context switch (`schedule_locked()`):** On every switch to `next`:
  1. Update `g_tss.rsp0 = next->kstack_top` (hardware Ring 3 -> Ring 0 interrupt/exception stack).
  2. Update `g_cpu0.kernel_rsp = next->kstack_top` (software `syscall` entry stack via `GS`).
  3. Switch `CR3` via `vmm_as_switch(next->as)` whenever `next->as->pml4_phys != vmm_current_cr3()`.
  4. Switch kernel stacks via `context_switch(&prev->rsp, next->rsp)`.
- **Zero-leak reaping (`reap_zombies_locked()`):** Once `schedule_locked()` has switched away from a `TH_ZOMBIE` user process (guaranteeing neither its `CR3` nor its kernel stack is active), reaping:
  1. Calls `vmm_as_destroy(&t->as_storage)` — frees all `PTE_OWNED` user leaf frames (code, data, stack, anonymous mmap), resets `mapped_pages = 0`, and frees all user `PT`/`PD`/`PDPT`/`PML4` frames while leaving shared kernel `PML4[256..511]` intact.
  2. Calls `vmm_free_thread_stack(slot)` — unmaps and frees the 4 physical frames backing the process's kernel stack.
  3. Resets the slot to `TH_FREE`.
- **Per-process memory limit:** `VmmAddressSpace.mapped_pages` tracks every mapped user leaf page (image + stack + anonymous `mem_map_anon` mappings, decremented by `mem_unmap` and reset on `vmm_as_destroy`). Both process creation and `DIMON_SYS_MEM_MAP_ANON` enforce a configurable limit (`DIMON_PROC_MAX_PAGES`, default `512` pages = `2 MiB`), returning `-DIMON_ENOMEM` when exceeded.
- **Deferred kill (`kill_pending`):** Calling `thread_kill(pid)` on a user process never reaps it immediately (the process may be suspended mid-syscall on its kernel stack). Instead, it sets `t->kill_pending = 1` and performs termination cleanly at the next return-to-user boundary: end of `syscall_c_dispatch()` or Ring 3 return in `IRQ_STUB` / `isr_common_stub` (explicitly skipped for NMI vector 2).

---

## 2. GDT Layout, TSS, and `STAR` Ordering

`sysretq` (64-bit `SYSRET`) computes Ring 3 selectors from `IA32_STAR[63:48]` as:

```text
SS = (IA32_STAR[63:48] + 8)  | 3
CS = (IA32_STAR[63:48] + 16) | 3
```

Therefore **User Data must immediately precede 64-bit User Code** in `gdt64_high`:

| Selector | Index | Descriptor | Raw Value | Purpose |
|---|---:|---|---|---|
| `0x00` | 0 | Null | `0x0000000000000000` | Required null descriptor |
| `0x08` | 1 | Kernel Code 64 | `0x00AF9A000000FFFF` | Ring 0 code (`L=1, DPL=0`) |
| `0x10` | 2 | Kernel Data | `0x00CF92000000FFFF` | Ring 0 data/stack (`DPL=0`) |
| `0x18` (`0x1B`) | 3 | User Data | `0x00CFF2000000FFFF` | Ring 3 data/stack (`DPL=3`) |
| `0x20` (`0x23`) | 4 | User Code 64 | `0x00AFFA000000FFFF` | Ring 3 code (`L=1, DPL=3`) |
| `0x28` | 5–6 | 64-bit TSS | Filled by `tss_init()` | `RSP0` + `IST1=#DF`, `IST2=NMI`, `IST3=#DB`, `IST4=#MC` |

- `IA32_STAR` = `(0x0010ULL << 48) | (0x0008ULL << 32)`:
  - `syscall`: `CS = 0x08`, `SS = 0x10`.
  - `sysretq`: `SS = (0x10 + 8) | 3 = 0x1B`, `CS = (0x10 + 16) | 3 = 0x23`.
- `TR = 0x28` loaded via `ltr`.

---

## 3. Syscall Entry/Exit Path, `swapgs`, and CVE-2012-0217

### Per-CPU `GS` Invariant

A per-CPU `CpuLocal` structure (`g_cpus[cpu_index]`, defined in `arch/x86/percpu.h`) holds `self` at offset `0`, `kernel_rsp` at offset `8`, and `user_rsp` at offset `16`:

- **In Ring 0:** `IA32_GS_BASE == &g_cpus[cpu_index]` and `IA32_KERNEL_GS_BASE == user_gs (0)`.
- **In Ring 3:** `IA32_GS_BASE == user_gs (0)` and `IA32_KERNEL_GS_BASE == &g_cpus[cpu_index]`.

Every Ring 3 <-> Ring 0 boundary preserves this invariant:
- `enter_usermode_trampoline`: executes `swapgs` immediately before initial `iretq` to Ring 3.
- `syscall_entry`: executes `swapgs` on entry (with `IF=0` via `FMASK`), saves `%rsp` to `%gs:16` (`user_rsp`), switches `%rsp` to `%gs:8` (`kernel_rsp`), and executes `swapgs` immediately before returning to Ring 3.
- Standard `isr_common_stub` and all `irq*_stub` / `default_*_stub` / IPI stubs: inspect `CS & 3` on the hardware interrupt frame; if `== 3` (arrived from Ring 3), execute `swapgs` on entry and `swapgs` again right before `iretq` when returning to Ring 3.
- **Paranoid IST Entry (Milestone 1E-2):** IST-based vectors (`IST1=#DF` vector 8, `IST2=NMI` vector 2, `IST3=#DB` vector 1, `IST4=#MC` vector 18) can arrive on any CPU at any instruction, including inside the `syscall`/`sysret` `swapgs` window where `CS & 3 == 0` while `GS_BASE` still holds user `GS`. Those four vectors use `isr_paranoid_common_stub`, which reads `MSR_IA32_GS_BASE`, compares it against the expected `CpuLocal *` stored at the top of the CPU's IST stack (`176(%rsp)`), establishes kernel `GS` safely if needed, and restores the exact prior `GS` state on exit (see [PHASE1E_SMP_BRINGUP_DESIGN.md](PHASE1E_SMP_BRINGUP_DESIGN.md)).

### MSR Configuration (`syscall_init()`)

- `IA32_EFER` |= `EFER_SCE` (bit 0).
- `IA32_STAR` = `(0x0010ULL << 48) | (0x0008ULL << 32)`.
- `IA32_LSTAR` = `(uint64_t)&syscall_entry`.
- `IA32_FMASK` = `IF (bit 9) | DF (bit 10) | TF (bit 8) | AC (bit 18)` = `0x40700ULL`, guaranteeing interrupts, direction flag, single-step trap, and SMAP user-access override are all cleared atomically before `syscall_entry` executes its first instruction.

### CVE-2012-0217 Canonical Return RIP Protection

On Intel x86_64 CPUs, `sysretq` with a non-canonical `%rcx` (for example, a user placing a 2-byte `syscall` instruction at `0x00007FFFFFFFFFFE`, producing `%rcx = 0x0000800000000000`) faults with `#GP` **while still in CPL=0 on the already-restored user `%rsp`**.

Before every syscall exit (`cli` held):
1. Sanitize saved user `RFLAGS` (`%r11`): keep only user arithmetic/status flags + `IF (bit 9) | bit 1`, stripping `IOPL`, `NT`, `RF`, `VM`, `AC`, `VIF`, `VIP`, and `TF`.
2. Check that the return `RIP` (`%rcx`) is canonical **and** strictly in the lower user half (`(rcx >> 47) == 0`, i.e., `rcx < 0x0000800000000000`), and that no `iretq` fallback was requested.
3. **Fast path (`sysretq`):** Restore GPRs, load user `%rsp`, `swapgs`, `sysretq`.
4. **Fallback path (`iretq`):** Push a 5-qword Ring 3 `iretq` frame (`SS=0x1B`, `RSP=user_rsp`, `RFLAGS=sanitized`, `CS=0x23`, `RIP=rcx`) onto the **kernel stack**, restore GPRs, `swapgs`, and execute `.Lsyscall_iretq: iretq`.
5. `.Lsyscall_iretq` is registered in the kernel `.ex_table` fixup table. If `iretq` itself raises `#GP` in Ring 0 (because `RIP` was non-canonical), the exception handler redirects to `.Lsyscall_iretq_fault`, which executes `swapgs` to restore kernel `GS` and calls `user_kill_current()` — terminating only the offending user process with zero kernel corruption.

---

## 4. SMEP, SMAP, Boot-Time NOP Patching, and User Copies

### Detection and Boot-Time Patching

Right after `idt_init()` and **before** `vmm_init()` locks kernel `.text` to `R-X` and `HHDM(ktext)` to `R--`:

1. Query `CPUID` leaf `0` (`max_leaf >= 7`), then leaf `7`, subleaf `0`:
   - **SMEP** (`EBX` bit 7): if present, set `CR4.SMEP` (bit 20); otherwise log a clear COM1 `[WARN]` that SMEP is disabled.
   - **SMAP** (`EBX` bit 20): if present, set `CR4.SMAP` (bit 21); otherwise log a clear COM1 `[WARN]` that SMAP is missing and patch all `stac`/`clac` instructions to NOPs.
2. **Single boot-patched path (no scattered runtime checks):** All `stac` (`0F 01 CB`) and `clac` (`0F 01 CA`) instructions exist only via `STAC_SITE` / `CLAC_SITE` macros in `arch/x86/boot.S`, which emit their code addresses into the `.smap_patch` section (placed in `.rodata`). When SMAP is absent, `cpu_security_init()` walks `[_smap_patch_start, _smap_patch_end)` once before `vmm_init()` and overwrites each 3-byte site with `0x90 0x90 0x90` (NOPs), followed by a serializing `cpuid`. Once `vmm_init()` activates W^X, `.text` and `.smap_patch` are permanently non-writable.
3. On interrupt/exception entry (`isr_common_stub` and `irq*_stub`), `CLAC_SITE` ensures C handlers always execute with `AC=0` even if an interrupt or page fault fires while `copy_from_user`/`copy_to_user` has `AC=1`.
4. **Opt-in strict SMEP/SMAP enforcement (off by default):** Passing `require_smep_smap=1` on the Multiboot2 kernel command line (or compiling with `-DDIMON_REQUIRE_SMEP_SMAP`) refuses to start any Ring 3 user process when either SMEP or SMAP is unavailable, logging `[SEC] Refusing to start user process ...` and returning `-DIMON_EPERM` while allowing the kernel/desktop itself to remain operational.

### `copy_from_user` and `copy_to_user` + Exception Fixup Table (`.ex_table`)

Every kernel access to user-supplied memory goes exclusively through `copy_from_user()` and `copy_to_user()`:

1. **Range & overflow validation (always enforced, even when SMAP is absent):**
   - `len == 0` returns `0` immediately.
   - Rejects `uaddr < USER_VA_MIN (0x1000)`, `uaddr >= USER_VA_MAX (0x0000800000000000)`, or `len > USER_VA_MAX - uaddr` with `-EFAULT`.
2. **Fault-tolerant assembly copy (`copy_from_user_asm` / `copy_to_user_asm`):**
   - Runs `STAC_SITE`, performs `rep movsb`, runs `CLAC_SITE`, returns `0`.
   - The `rep movsb` instruction address is recorded in `.ex_table` paired with a fixup label (`.Lcfu_fault` / `.Lctu_fault`).
   - If a `#PF` or `#GP` occurs in Ring 0 at an instruction listed in `.ex_table`, `exception_c_handler()` clears `AC` in `f->rflags`, redirects `f->rip` to the fixup label, and returns instead of panicking.
   - On fault, `.Lcfu_fault` executes `CLAC_SITE`, zeroes any remaining uncopied bytes of the kernel destination buffer, and returns `-EFAULT`.

---

## 5. User Virtual Memory Layout

| Region | Virtual Address Range | Permissions | Notes |
|---|---|---|---|
| NULL guard | `0x0000000000000000 .. 0x0000000000000FFF` | `---` | Always unmapped |
| User image (1B flat PIC) | `0x0000000000400000 ..` | Code `R-X`, Data `RW-` (`PTE_OWNED`) | Replaced by ELF64 PIE loader in 1C |
| Anonymous mmap arena | `0x0000001000000000 .. 0x0000002000000000` | `R--` / `RW-` / `R-X` (`PTE_OWNED`, W^X) | Managed by `SYS_MEM_MAP_ANON` / `SYS_MEM_UNMAP` |
| User stack guard | `0x00007FFFFFFFA000 .. 0x00007FFFFFFFAFFF` | `---` | Unmapped 4 KiB stack overflow guard |
| User stack (16 KiB) | `0x00007FFFFFFFB000 .. 0x00007FFFFFFFEFFF` | `RW-` (`PTE_OWNED`) | Initial `RSP = 0x00007FFFFFFFEFF0` |
| Top canonical guard | `0x00007FFFFFFFF000 .. 0x00007FFFFFFFFFFF` | `---` | Unmapped canonical boundary guard |

All newly allocated user physical frames are zero-filled through HHDM before mapping into Ring 3 so kernel or prior-process memory is never exposed.

---

## 6. User Fault Containment & Exception Vector Filtering

In `exception_c_handler(struct isr_frame *f)`:

1. **NMI (`vector == 2`, `IST2`):** Asynchronous kernel event — never triggers `.ex_table`, never kills a user process, never touches UART/locks, and never panics. Records `(RIP, CS)` snapshot, atomically increments `g_nmi_count`, and returns immediately via `iretq`; COM1 logging (`[NMI] Received NMI ...; deferred log (resumed).`) is deferred to normal kernel context (`nmi_flush_log()`).
2. **Fatal kernel-only vectors (`#DF = 8` on `IST1`, `#MC = 18` on `IST4`):** Always bypass `.ex_table` and user-kill, proceeding directly to kernel panic. `#DB = 1` runs on its own guarded `IST3` stack, and `#BP = 3` / `#OF = 4` use `DPL=3` interrupt gates (`0xEE`) so user-mode `int3` and overflow (`int $4`) traps deliver their native vectors while all other gates stay `DPL=0` (`0x8E`).
3. **Ring 0 fixup check (`(f->cs & 3) == 0` and vector in `{#PF=14, #GP=13, #SS=12}`):** If `f->rip` is in `[_ex_table_start, _ex_table_end)`, clear `AC` in `f->rflags`, redirect `f->rip` to the fixup handler, and return.
4. **Ring 3 catch-all fault containment (`(f->cs & 3) == 3`, every vector except NMI, `#DF`, and `#MC`):** Never panic the kernel for any user-originated exception (including `#DB`, `#BP`, `#OF`, `#NM`, `#MF`, `#DE`, `#UD`, `#SS`, `#GP`, `#PF`, `#AC`, `#XM`, and reserved vectors). Immediately switch off any IST stack (e.g., `IST3` on `#DB`) onto the thread's own private kernel stack (`user_kill_on_kstack()`), clear `DR6` on `#DB`, log:
   `[USER] Process pid=<id> (<name>) killed by exception <vec> (<name>) Err=0x<err> RIP=0x<rip> CR2=0x<cr2>`
   mark the process `TH_ZOMBIE`, switch `CR3` back to `vmm_kernel_as()`, and call `schedule_locked()` so the desktop and all other processes keep running uninterrupted. Reaping destroys the process's `VmmAddressSpace` and frees its kernel stack with zero frame leaks.
5. **Unrecoverable Ring 0 fault:** Print full COM1 + framebuffer panic dump and halt (unchanged from Phase 0; SMEP/SMAP violations triggered by kernel code still panic here as expected).

---

## 7. Flat PIC User Test Programs (1B Temporary Loader)

In Milestone 1B, user test binaries were temporarily loaded as flat images embedded via `.incbin`. In Milestone 1C, the flat loader was removed and replaced by the static PIE ELF64 loader from the FAT16 filesystem (`docs/PHASE1C_ELF_LOADER_DESIGN.md`).

---

## 8. Verification Plan

1. **Concurrent user execution (`-cpu qemu64,+smep,+smap`):** Two user processes run concurrently on one core, calling `get_pid`, `debug_write`, `yield`, `mem_map_anon`, and `mem_unmap`, interleaving output cleanly.
2. **Fault containment:** Crasher user processes performing NULL dereference (`#PF`), write to own `R-X` code (`#PF`), read of kernel address (`#PF`), privileged instruction `cli` (`#GP`), invalid opcode `ud2` (`#UD`), divide by zero (`#DE`), and `syscall` at `0x00007FFFFFFFFFFE` (CVE-2012-0217 non-canonical return RIP) are each killed cleanly with COM1 diagnostics while a sibling user process and the desktop keep running.
3. **Hostile syscall argument negative suite:** A user process invokes every syscall with invalid/hostile arguments (NULL, kernel, non-canonical, unmapped, overflow pointers; huge/zero/unaligned lengths; W^X `RWX` prot; invalid prot bits; overlapping map; unmapping code/stack/unmapped pages; unknown syscall numbers) and verifies every call returns the documented negative errno without crashing.
4. **Zero frame leaks:** After all user processes exit or are killed and reaped, `pmm_free_frames()` equals the exact pre-spawn count.
5. **SMEP and SMAP enforcement (`-cpu qemu64,+smep,+smap`):** Dedicated `test=smep` (Ring 0 fetch from user `R-X` page -> `#PF` `ErrCode=0x11`) and `test=smap` (Ring 0 direct read from user `RW-` page with `AC=0` -> `#PF` `ErrCode=0x1`) selftests verify hardware protection panics on kernel violations.
6. **Fallback without SMEP/SMAP (`-cpu qemu64`):** Boots without SMEP/SMAP, verifies COM1 prints clear `[WARN]` messages for missing SMEP/SMAP and NOP patching, and runs the full user-mode suite (concurrent processes, crashers, hostile syscall checks, zero leaks, desktop boot and ACPI shutdown) cleanly.
