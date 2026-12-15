# Dimon OS Phase 1D Design Note — FPU, SSE, and AVX State Isolation

- **Status:** Active design for Milestone 1D (Phase 1 Core)
- **Depends on:** Milestone 1B (`docs/PHASE1B_USERMODE_DESIGN.md`), Milestone 1C (`docs/PHASE1C_ELF_LOADER_DESIGN.md`)
- **Scope:** Enable hardware x87, SSE, and AVX execution for Ring 3 user processes with full per-process state isolation via `XSAVE`/`XRSTOR` (with `FXSAVE`/`FXRSTOR` fallback), close the pre-1D cross-process x87/MMX register leak, keep the kernel strictly general-registers-only, and verify across XSAVE+AVX, baseline, and FXSAVE-only CPU profiles.

---

## 1. Security Goal — Closing the Cross-Process Register Leak

Prior to Milestone 1D, user processes ran with `-mgeneral-regs-only`, yet x87/MMX hardware registers were not saved, restored, or scrubbed on context switches — meaning any Ring 3 process executing raw x87/MMX instructions could observe register contents left behind by another process.

Milestone 1D closes this leak completely using **eager per-context-switch FPU state management**:
- Every Ring 3 process owns an isolated, kernel-only FPU/SSE/AVX save buffer initialized from a clean canonical template (all x87/MMX/XMM/YMM registers zeroed, `FCW = 0x037F`, `FSW = 0`, abridged `FTW = 0x00`, `MXCSR = 0x1F80`).
- On every context switch out of a live user process, its hardware FPU/SSE/AVX registers are saved into its private buffer.
- On every context switch into a user process, its private buffer is restored into hardware registers (completely overwriting all prior x87/MMX/SSE/AVX contents).
- On every context switch from a user process to a kernel thread (including when a user process exits or crashes as `TH_ZOMBIE`), hardware FPU registers are scrubbed by restoring the clean default template and `CR0.TS` is set to `1`.

---

## 2. CPU Detection & Control Register Configuration (`fpu_init`)

During early boot (`kernel_main`, immediately after `cpu_security_init()`):

1. **Mandatory x86_64 baseline checks (`CPUID.01H:EDX`):**
   - Require `FXSR` (bit 24), `SSE` (bit 25), and `SSE2` (bit 26). Panic with a clear COM1 diagnostic if any is absent.
2. **`CR0` configuration:**
   - Clear `CR0.EM` (bit 2, disable x87 emulation) and temporarily clear `CR0.TS` (bit 3) during initialization.
   - Set `CR0.MP` (bit 1, monitor coprocessor) and `CR0.NE` (bit 5, native x87 exception reporting so unmasked x87 errors deliver Vector 16 `#MF` instead of legacy PIC IRQ13).
3. **`CR4` configuration:**
   - Set `CR4.OSFXSR` (bit 9, enable `FXSAVE`/`FXRSTOR` and SSE/SSE2 instructions).
   - Set `CR4.OSXMMEXCPT` (bit 10, enable native Vector 19 `#XM` reporting for unmasked SIMD floating-point exceptions).
   - Check `CPUID.01H:ECX.XSAVE` (bit 26):
     - **If present:** set `CR4.OSXSAVE` (bit 18).
     - **If absent:** run in `FXSAVE`/`FXRSTOR` fallback mode (`save_size = 512`, `XCR0` unused, AVX disabled).
4. **`XCR0` policy & AVX-512 decision:**
   - When `CR4.OSXSAVE = 1`, query `CPUID` leaf `0xD`, subleaf `0` (`EAX` = supported low `XCR0` bits).
   - Enable `XCR0 = XCR0_X87 (bit 0) | XCR0_SSE (bit 1)` (`0x3`).
   - If both `CPUID.01H:ECX.AVX` (bit 28) and `CPUID.0DH.0:EAX` bit 2 are set, also enable `XCR0_AVX` (bit 2 -> `XCR0 = 0x7`).
   - Write `XCR0` via `xsetbv` (`ECX = 0`).
   - **AVX-512 decision (intentionally NOT enabled in Phase 1D):** We deliberately leave `XCR0[7:5]` (`OPMASK`, `ZMM_Hi256`, `Hi16_ZMM`) disabled for Phase 1D. Enabling AVX-512 expands the save area from 832 bytes to 2688 bytes, has no Phase 1 consumers, and introduces additional frequency/power side effects; because save size is queried dynamically from `CPUID.0DH.0:EBX`, AVX-512 can be opted in cleanly in a future milestone if needed.
5. **Dynamic save-area size & `MXCSR_MASK` probing:**
   - When `OSXSAVE = 1`, re-query `CPUID` leaf `0xD`, subleaf `0` after `xsetbv`; `EBX` yields the exact hardware save-area byte size for the enabled `XCR0` features (`576` B for x87+SSE, `832` B for x87+SSE+AVX). Validate `512 <= size <= PAGE_SIZE (4096)`.
   - Execute `fninit`, load `MXCSR = 0x1F80`, and execute `fxsave64` into the 64-byte-aligned `g_fpu_clean_template` buffer to extract hardware `MXCSR_MASK` (offset `28`, defaulting to `0x0000FFBF` if `0`, per Intel SDM Vol. 1 §11.6.6).
   - Build the canonical clean template in `g_fpu_clean_template` (zeroed 4096-byte buffer, `FCW = 0x037F`, `FTW = 0x00`, `MXCSR = 0x1F80`, `MXCSR_MASK = g_fpu_mxcsr_mask`; and when using XSAVE, header `xstate_bv = 0x3` with `xcomp_bv = 0` and zeroed reserved bytes so `XRSTOR` loads exact `FCW`/`MXCSR` + zeroes all x87/MMX/XMM registers and hardware-initializes upper YMM halves to zero).
   - Finally, load `g_fpu_clean_template` once and set `CR0.TS = 1` so kernel threads are hardware-guarded against accidental FPU/SSE execution.

---

## 3. Instruction Choice: `XSAVE`/`XRSTOR` vs `XSAVEOPT`/`XSAVES`

- **Selected primary instructions:** `XSAVE64` / `XRSTOR64` (with `EDX:EAX = g_fpu_xcr0`), falling back to `FXSAVE64` / `FXRSTOR64` when `CPUID.01H:ECX.XSAVE` is absent.
- **Why not `XSAVEOPT` in Phase 1D:** `XSAVEOPT` elides writes to unmodified components using per-CPU tracking tied to the last `XRSTOR` address. On freshly allocated or scrubbed buffers (and across future SMP migrations in Milestone 1E), standard `XSAVE64` avoids subtle stale-buffer hazards by always writing a complete, self-contained state image unconditionally while remaining fast (~576–832 B).
- **Why not `XSAVES`:** Dimon OS does not yet use any supervisor-only XSAVE state components (`IA32_XSS`, Intel PT, CET), so compacted supervisor `XSAVES`/`XRSTORS` adds complexity with no benefit in Phase 1D.

---

## 4. Per-Thread Save Area & Memory Accounting

- **Kernel threads (`!t->is_user`):** Allocate **no** FPU save area (`t->fpu_phys = 0`, `t->fpu_state = NULL`).
- **User processes (`t->is_user`):**
  - During `process_spawn_elf_buf()`, allocate **1 physical frame (`4096` bytes)** via `pmm_alloc_frame()` (4096-byte alignment strictly satisfies the 64-byte `XSAVE` and 16-byte `FXSAVE` alignment requirements).
  - Access exclusively in Ring 0 via the kernel HHDM (`t->fpu_state = vmm_phys_to_hhdm(t->fpu_phys)`), never mapped into user space.
  - Initialize via `fpu_init_buffer(t->fpu_state)` (`memcpy` from `g_fpu_clean_template` + zero remainder).
  - **Memory limit accounting:** The 1 save-area page is counted against **both** the process's `max_pages` limit (`t->budget_pages`) and the global user physical page budget (`g_user_global_max_pages`).
  - Freed deterministically in `reap_zombies_locked()` (and on spawn rollback), returning the frame to PMM and releasing the 1 page from the global user budget (zero leaks).

---

## 5. Context Switch Lifecycle (`schedule_locked`)

```text
Transition              Action in schedule_locked() (interrupts disabled)
---------------------------------------------------------------------------
User A -> User B        1. If A not TH_ZOMBIE: fpu_save(A->fpu_state)
                        2. fpu_restore(B->fpu_state)   (CR0.TS stays 0)
User A -> Kernel K      1. If A not TH_ZOMBIE: fpu_save(A->fpu_state)
                        2. fpu_restore_clean()         (scrubs hardware regs)
                        3. fpu_disable_for_kernel()    (sets CR0.TS = 1)
Kernel K -> User B      1. fpu_enable()                (clears CR0.TS = 0)
                        2. fpu_restore(B->fpu_state)
Kernel K1 -> Kernel K2  No FPU instructions executed   (CR0.TS stays 1)
```

---

## 6. Kernel General-Registers-Only Enforcement

- **Compiler enforcement:** `BM_CFLAGS` (all bare-metal kernel objects, including `arch/x86/fpu.c`) and `APP_CFLAGS` (in-kernel NAPP64 ring-0 apps) keep `-mgeneral-regs-only -mno-mmx -mno-sse -mno-sse2 -mno-avx -mno-80387`. `arch/x86/fpu.c` uses only inline assembly for control-register and `XSAVE`/`FXSAVE` operations.
- **Hardware enforcement:** `CR0.TS = 1` whenever a kernel thread is running causes any accidental FPU/SSE/AVX instruction executed by a kernel thread to immediately trap `#NM` (Vector 7) in Ring 0 and halt with a clear panic dump.
- **User code compilation (`USER_CFLAGS`):** Removes `-mgeneral-regs-only -mno-mmx -mno-sse -mno-sse2 -mno-avx -mno-80387` so Ring 3 programs freely use x87, SSE, and SSE2 (and runtime-CPUID-gated AVX instructions on AVX-capable CPUs).

---

## 7. Ring 3 `#MF`/`#XM` Handling & User State Validation

- **Exception containment:** Both `#MF` (Vector 16, x87 error via `CR0.NE = 1`) and `#XM` (Vector 19, SIMD FP error via `CR4.OSXMMEXCPT = 1`) arriving from Ring 3 are caught by `exception_c_handler()` and kill **only** the offending user process (`user_kill_on_kstack`), leaving the kernel, desktop, and sibling processes uninterrupted.
- **Hostile user state validation (future syscall / signal readiness):** `arch/x86/fpu.c` provides and self-tests:
  - `fpu_validate_mxcsr(uint32_t mxcsr)`: rejects any bit outside `g_fpu_mxcsr_mask` with `-DIMON_EINVAL`.
  - `fpu_validate_xsave_area(const void *buf, size_t len)`: verifies `len >= g_fpu_save_size`, validates embedded `MXCSR` (offset `24`), and when `OSXSAVE = 1` validates the 64-byte XSAVE header at offset `512`: `(xstate_bv & ~g_fpu_xcr0) == 0`, `xcomp_bv == 0`, and all 48 reserved header bytes equal `0`. Any reserved bit is rejected with `-DIMON_EINVAL` so `XRSTOR`/`FXRSTOR` can never `#GP` in Ring 0.

---

## 8. Verification Plan (`tests/qemu_fpu_test.py`)

Run across four distinct QEMU CPU profiles in `make regression` and CI:
1. **`-cpu qemu64,+smep,+smap`** (standard x86_64 baseline with SMEP+SMAP)
2. **`-cpu Haswell,+smap,-avx,-avx2,-fma,-f16c`** (`XSAVE`/`XRSTOR` without AVX: `XCR0=0x3`, 576 B save area, SMEP+SMAP)
3. **`-cpu Broadwell`** (hardware `XSAVE` + `AVX` `XCR0=0x7` 832 B save area + `SMEP` + `SMAP` + `RDSEED`/`RDRAND` ASLR)
4. **`-cpu qemu64,+smep,+smap,-xsave`** (explicit `FXSAVE`/`FXRSTOR` fallback, 512 B save area)

On every profile, `test=fpu` verifies:
- `CR0` (`MP=1, EM=0, TS=1, NE=1`), `CR4` (`OSFXSR=1, OSXMMEXCPT=1`), and IDT gates 16 (`#MF`) and 19 (`#XM`) are armed.
- `fpu_validate_mxcsr()` and `fpu_validate_xsave_area()` unit checks (valid accepted, all reserved-bit mutations rejected).
- Two concurrent user processes (`FPUA.ELF` and `FPUB.ELF`) fill all 8 x87 registers (`ST0..ST7`), all 16 SSE registers (`XMM0..XMM15`), and (when AVX is enabled) all 16 256-bit AVX registers (`YMM0..YMM15`, including distinct upper 128-bit lanes) with distinct patterns, yield repeatedly, and verify zero cross-process corruption.
- A freshly spawned process (`FPUCLEAN.ELF`) running immediately after dirty workers verifies zeroed x87/XMM/YMM registers, `FCW == 0x037F`, and `MXCSR == 0x1F80` (proving zero register inheritance/leak).
- Floating-point exception crashers (`CMF.ELF` unmasked x87 divide-by-zero `#MF` Vector 16; `CXM.ELF` unmasked SSE divide-by-zero `#XM` Vector 19, with an unaligned SSE `movaps` `#GP` fallback under QEMU TCG because QEMU TCG omits `#XM` delivery on SSE ops per QEMU issue #215) are killed cleanly while a healthy sibling FPU worker and the desktop keep running with exact zero frame leaks.
