# Dimon OS Phase 1E-2 Design Note — Application Processor (AP) Bringup

- **Status:** Active design for Milestone 1E, Part 2 (`PR 1E-2`: APs online, parity-verified, answering IPIs/NMIs, and idling; uniprocessor subsystems remain BSP-only)
- **Depends on:**
  - Milestone 1A ([PHASE1A_MEMORY_DESIGN.md](PHASE1A_MEMORY_DESIGN.md))
  - Milestone 1B ([PHASE1B_USERMODE_DESIGN.md](PHASE1B_USERMODE_DESIGN.md))
  - Milestone 1C ([PHASE1C_ELF_LOADER_DESIGN.md](PHASE1C_ELF_LOADER_DESIGN.md))
  - Milestone 1D ([PHASE1D_FPU_DESIGN.md](PHASE1D_FPU_DESIGN.md))
  - Milestone 1E-1 ([PHASE1E_ACPI_APIC_DESIGN.md](PHASE1E_ACPI_APIC_DESIGN.md))
- **Scope:**
  - Enumerate logical CPUs from MADT Type 0 (Local APIC) and Type 9 (Local x2APIC) entries with `smp=off` and `maxcpus=N` release command-line controls.
  - Reserve a permanent 4 KiB low-memory (< 1 MiB) real-mode trampoline page and boot APs through a temporary trampoline PML4 (keeping kernel `PML4[0]` permanently unmapped).
  - Execute the Intel MP `INIT-SIPI-SIPI` protocol using calibrated HPET / PIT-TSC delays (never raw loop counts) across both xAPIC and x2APIC modes, with per-attempt token/APIC-ID guards against late APs.
  - Convert the BSP and every AP to a unified per-CPU `CpuLocal` structure addressed via `IA32_GS_BASE`, with dedicated per-CPU GDT, TSS, guarded kernel stack, guarded IST1–IST4 stacks, shared IDT, full security/control-register/PAT parity, and MTRR comparison.
  - Upgrade NMI, `#DB`, `#DF`, and `#MC` IST handlers to a **paranoid entry/exit** sequence that never trusts `CS` or current `GS_BASE` across `swapgs` windows.
  - Initialize each AP's LAPIC, add IPI delivery (`apic_send_ipi`, `apic_send_ipi_all_but_self`) and IPI vectors (`0xF0` ping, `0xF1` reserved TLB shootdown, `0xF2` reserved reschedule), protect COM1 serial output with a minimal spinlock, and park online APs in an `sti; hlt` idle loop.
- **Explicitly Out of Scope (reserved for Milestone 1E-3):**
  - SMP thread scheduling / per-CPU runqueues / load balancing.
  - Making `kmalloc`, `dimonfs`, `vmm_as_*`, or `thread_*` SMP-safe with full-kernel spinlocks or sleeping mutexes.
  - Cross-CPU TLB shootdown IPI execution (vector `0xF1` is reserved and counts+EOIs only).
  - Routing IOAPIC external IRQs to APs or running the LAPIC timer on APs.

---

## 1. CPU Enumeration Rules (`arch/x86/smp.c`)

Enumeration consumes the validated `AcpiInfo` produced by `acpi_init()` (MADT Type 0 `Local APIC` and Type 9 `Local x2APIC` records) together with the BSP's live hardware `lapic_id()` and release command-line overrides.

### 1.1 Candidate Classification (ACPI 6.3+ MADT Flags)

| MADT `flags` | Classification | Action |
|---|---|---|
| Bit 0 (`0x1`, Enabled) = 1 | `CPU_OFFLINE` (startup candidate) | Recorded; BSP assigned slot 0; non-BSP candidates started up to `maxcpus` |
| Bit 0 = 0, Bit 1 (`0x2`, Online Capable) = 1 | `CPU_ONLINE_CAPABLE` | Recorded in CPU table for visibility, **never started** in 1E-2 |
| Bit 0 = 0, Bit 1 = 0 | Disabled | Logged and ignored (not added to startup candidates) |

### 1.2 Deduplication and BSP Identification

1. **BSP identity is hardware-authoritative:** The BSP is always placed at slot `0` (`cpu_index = 0`, `state = CPU_ONLINE`, `apic_id = lapic_id()`), regardless of MADT ordering. If a MADT entry matches `lapic_id()`, its `acpi_uid` and `is_x2apic` metadata are attached to slot 0.
2. **Missing BSP in MADT:** If no enabled MADT entry matches `lapic_id()`, the kernel logs a `[WARN]` and continues with slot 0 representing the live BSP (`acpi_uid = 0xFFFFFFFFu`), still starting valid enabled AP entries.
3. **Duplicate APIC IDs:** Any subsequent MADT entry whose `apic_id` already appeared in an earlier accepted entry (including the BSP's APIC ID) is logged with a `[WARN]` and ignored.
4. **xAPIC addressability cap:** When the system operates in legacy xAPIC mode (not x2APIC), ICR destination fields are 8 bits wide (`0..255`). Any enabled AP entry with `apic_id > 255` cannot be addressed without x2APIC; it is logged as `[WARN]` and marked `CPU_FAILED` rather than truncating its APIC ID. In x2APIC mode, full 32-bit APIC IDs (`0..0xFFFFFFFE`) are addressed directly via MSR `0x830`.
5. **CPU table cap (`SMP_MAX_CPUS = 64`):** Matches `ACPI_MAX_CPUS = 64`. Extra entries beyond 64 are already counted and warned in `acpi_parse_madt()`.

### 1.3 Release Command-Line Options

Both options are always compiled and honored in **both release and selftest builds**:
- `smp=off`: Do not send INIT/SIPI to any AP; only the BSP (slot 0) runs (`online = 1`).
- `maxcpus=N` (base-10 integer, `N >= 1`): Cap the maximum number of online CPUs (including the BSP) to `N`. `maxcpus=1` starts zero APs; values `< 1` or non-numeric strings log a `[WARN]` and are ignored; values `> SMP_MAX_CPUS` clamp to `SMP_MAX_CPUS`.

---

## 2. Real-Mode Trampoline Layout & Temporary Page Tables

### 2.1 Permanent Low-Memory Page Reservation

- During `pmm_init()` — after marking non-usable Multiboot2 regions, kernel image, Multiboot2 info, and the PMM bitmap as used, and **immediately before** marking `[0, 1 MiB)` permanently reserved — the PMM selects one verified usable 4 KiB page below `0xA0000` (preferring `0x00008000`, otherwise scanning `[0x8000, 0x9F000)` then `[0x1000, 0x8000)` for a free frame).
- Page 0 (`0x0000..0x0FFF`, IVT/BDA), EBDA (`0x9F000..0x9FFFF`), and VGA/BIOS ROM (`0xA0000..0xFFFFF`) are avoided.
- The chosen physical address is exported via `pmm_ap_trampoline_phys()`, stays permanently marked used in the PMM bitmap for the lifetime of the OS (never handed out by `pmm_alloc_frame()`), and is guaranteed to lie inside a Multiboot2 Type 1 usable span so `vmm_phys_to_hhdm(tramp_phys)` maps it `RW+NX` for BSP writes.
- The SIPI vector byte is `vector = (uint8_t)(tramp_phys >> 12)` (`0x01..0x9E`).

### 2.2 Trampoline Page Memory Map (`4096` bytes at `tramp_phys`)

The trampoline binary (`arch/x86/ap_trampoline.S`, placed in `.rodata`) is copied once to `vmm_phys_to_hhdm(tramp_phys)` and patched at runtime for `tramp_phys`:

```text
Offset 0x000 .. ~0x17F : Relocatable boot code (16-bit -> 32-bit -> 64-bit)
  - 16-bit real mode (.code16):
      cli; cld; xor ax, ax; mov ds/es/ss, ax
      lgdt [tramp_phys + gdt32_ptr_off]
      CR0 |= PE (bit 0)
      far jmp 0x08:(tramp_phys + pm32_off)
  - 32-bit protected mode (.code32):
      load DS=ES=FS=GS=SS = 0x10
      CR4 = PAE (bit 5)
      CR3 = [tramp_phys + DATA_OFF + temp_cr3]
      IA32_EFER = LME (bit 8) | NXE (bit 11)   <-- NXE set BEFORE CR0.PG=1!
      CR0 = PE | MP | ET | NE | WP | PG        <-- clean known CR0, WP=1, PG=1
      far jmp 0x18:(tramp_phys + lm64_off)
  - 64-bit compatibility->long mode (.code64, still at low identity VA):
      load DS=ES=FS=GS=SS = 0x20 (64-bit data)
      read tramp_phys + DATA_OFF fields (kernel_cr3, entry_vma, hhdm_data_va, attempt_token)
      jmp *rax  --> jumps to higher-half kernel `.text` symbol `ap_entry64`

Offset 0x200 .. 0x27F  : Trampoline GDT (pre-marked Accessed=1!) & GDTR
  - 0x00: Null
  - 0x08: 32-bit Code (0x00CF9B000000FFFF, Accessed=1)
  - 0x10: 32-bit Data (0x00CF93000000FFFF, Accessed=1)
  - 0x18: 64-bit Code (0x00AF9B000000FFFF, Accessed=1)
  - 0x20: 64-bit Data (0x00CF93000000FFFF, Accessed=1)

Offset 0x300 .. 0x3FF  : Trampoline Control Block (`ApTrampolineData`, 64-bit aligned)
  +0x00: uint64_t temp_cr3       (physical address of temporary trampoline PML4)
  +0x08: uint64_t kernel_cr3     (physical address of master kernel PML4)
  +0x10: uint64_t stack_top      (per-AP 16-byte aligned kernel stack top VA)
  +0x18: uint64_t cpu_ptr        (per-AP `CpuLocal *` VA)
  +0x20: uint64_t entry_vma      (VA of higher-half `ap_entry64`)
  +0x28: uint64_t attempt_token  (monotonic non-zero attempt token; 0 when inactive)
  +0x30: uint64_t hhdm_data_va   (HHDM VA of this control block for post-CR3 access)
  +0x38: uint32_t target_apic_id (expected APIC ID for the active startup attempt)
  +0x3C: uint32_t use_x2apic     (1 if BSP uses CPUID.0B/x2APIC IDs, 0 for CPUID.01)
```

### 2.3 Separate Temporary Trampoline Page Tables (`vmm_create_trampoline_pml4`)

- **Real kernel `PML4[0]` is NEVER modified** and remains `0` (unmapped) at all times.
- `vmm_create_trampoline_pml4(tramp_phys)` allocates 4 zeroed 4 KiB frames (`temp_pml4`, `temp_pdpt0`, `temp_pd0`, `temp_pt0`):
  - Copies `PML4[256..511]` verbatim from `vmm_kernel_as()->pml4_phys` so the higher-half kernel `.text`, `.rodata`, `.data`, HHDM, and stacks are immediately reachable after `CR0.PG = 1`.
  - Links `temp_pml4[0] -> temp_pdpt0 -> temp_pd0 -> temp_pt0`, mapping **only** the single 4 KiB page `[tramp_phys, tramp_phys + 4096)` at virtual address `tramp_phys` with `PTE_PRESENT` (`R-X`, read-only executable, `W=0`, `U=0`, `NX=0`).
  - Because every trampoline GDT descriptor has its Accessed bit pre-set (`0x9B`/`0x93`) and the trampoline code never writes to its own page after `CR0.PG = 1`, strict W^X holds even inside `temp_pml4`.
  - `temp_pml4` is allocated below 4 GiB (`pmm_alloc_frame_range(0x100000, 4 GiB)`) because 32-bit protected mode loads `%cr3` from a 32-bit register!
  - `temp_pml4` and its 3 lower-level tables remain allocated permanently alongside the reserved trampoline page so a rogue/late AP can never fault on freed page-table frames.

### 2.4 Higher-Half Handover (`ap_entry64`)

1. Immediately switches `%cr3` from `temp_cr3` to `kernel_cr3` (dropping the low identity mapping completely).
2. Reads its hardware initial APIC ID via `CPUID` (leaf `0x0B` EDX when `use_x2apic != 0`, else leaf `0x01` EBX[31:24]) and compares it against `hhdm_data_va->target_apic_id`. On mismatch, halts forever (`cli; hlt`) without touching any stack or shared state.
3. Atomically claims `hhdm_data_va->attempt_token` using `lock cmpxchgq` (replacing `token -> 0` only if equal to the non-zero `token` loaded before the jump). If the token was already cleared (timeout) or already claimed (duplicate SIPI), halts forever without touching `stack_top`.
4. Switches `%rsp` to `stack_top` (verified 16-byte aligned; `xor %rbp, %rbp`), sets `rdi = cpu_ptr`, `rsi = token`, `cld`, and executes `call ap_main_c` (which pushes the 8-byte return address so `ap_main_c` enters with `RSP % 16 == 8` per SysV x86_64 ABI).
5. Note on SSE/x87 safety: all kernel C translation units are compiled with `-mgeneral-regs-only -mno-mmx -mno-sse -mno-sse2 -mno-avx -mno-80387`, guaranteeing no SSE/x87 instruction can be emitted before `ap_main_c()` configures `CR0`/`CR4`/`XCR0`.

---

## 3. Intel MP `INIT-SIPI-SIPI` Startup Sequence & Calibrated Timing

### 3.1 Calibrated Delay Primitives (`apic_delay_us`)

Raw spin-loop counts are forbidden. `apic_delay_us(uint64_t us)` uses:
1. **HPET main counter (preferred):** Already permanently mapped in `g_hpet_mmio` during `apic_init()` with `g_hpet_period_fs`. Computes target ticks `ticks = (us * 1_000_000_000ULL) / g_hpet_period_fs` (handling both 64-bit and 32-bit wraparound counters) and polls the MMIO counter with `pause` (MMIO reads also prevent TCG BQL starvation).
2. **PIT-calibrated TSC fallback:** When HPET is absent, `apic_init()` calibrates TSC frequency (`g_tsc_per_us`) over a 10 ms PIT channel 2 gate window (the same gate used for LAPIC timer calibration). `apic_delay_us()` reads `rdtsc` with `lfence` and yields gently via `pause` + `inb(0x80)` every 64 iterations so single-threaded/RR TCG schedules AP vCPUs without stalling.

### 3.2 ICR Delivery (`xAPIC` vs `x2APIC`)

- **xAPIC MMIO mode:**
  - Wait up to 50 ms (calibrated) for `LAPIC_ICR_LO` bit 12 (Delivery Status) to clear before writing.
  - Write `LAPIC_ICR_HI (0x310) = (apic_id << 24)`.
  - Write `LAPIC_ICR_LO (0x300) = icr_lo`.
  - Wait up to 50 ms (calibrated) for bit 12 to clear; return `-1` on timeout (never hang).
- **x2APIC MSR mode:**
  - Execute `mfence; lfence` (Intel SDM Vol. 3A §10.12.9 ordering requirement before non-serializing `IA32_X2APIC_ICR` `wrmsr`).
  - Single 64-bit `wrmsr(0x830, ((uint64_t)apic_id << 32) | icr_lo)`.

### 3.3 Exact Per-AP Sequence

For each enabled non-BSP candidate (serialized one AP at a time by the BSP):
1. BSP pre-allocates the AP's guarded kernel stack, guarded IST1–IST4 stacks, initializes `g_cpus[idx]` (`self`, `gdt[7]`, `tss_storage`, IST top `CpuLocal *` pointers), and sets `cpu->state = CPU_STARTING` and `cpu->expected_token = ++g_attempt_seq`.
2. BSP populates `ApTrampolineData` (storing `attempt_token` last with `__ATOMIC_RELEASE` + `mfence`).
3. **INIT IPI (assert):** `delivery_mode = INIT (5)`, `level = Assert (1)`, `trigger = Level (1)` (`0x0000C500`).
4. **Wait 10 ms** (`apic_delay_us(10000)`).
5. **1st SIPI:** `delivery_mode = StartUp (6)`, `vector = tramp_phys >> 12` (`0x00004600 | vector`).
6. **Wait up to 200 us** polling `__atomic_load_n(&cpu->entered, __ATOMIC_ACQUIRE)`, `cpu->state`, and `tramp_data->attempt_token` so an already-booting AP is never restarted by a 2nd SIPI.
7. **Conditional 2nd SIPI:** Send the 2nd SIPI **only if** `cpu->entered == 0`, `cpu->state == CPU_STARTING`, and `tramp_data->attempt_token != 0`.
8. **Overall timeout (500 ms after last SIPI):** Poll `__atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE)` in 100 us calibrated steps until `CPU_ONLINE`, `CPU_FAILED`, or 500 ms elapses (generous headroom for multi-vCPU TCG runners while still bounding dead APs to 0.5 s).
9. **Cleanup & Late-AP Fence:**
    - Store `0` into `tramp_data->attempt_token` (`__ATOMIC_RELEASE`) and `cpu->expected_token` (`__ATOMIC_RELEASE`).
    - If `cpu->state != CPU_ONLINE`, transition `cpu->state` to `CPU_FAILED`, issue an **INIT IPI (assert)** (`apic_send_init_ipi(cpu->apic_id)`) followed by a calibrated `200 us` settle delay so any late-waking or feature-rejected AP is parked cleanly back in hardware **wait-for-SIPI** state (preventing a future NMI from triple-faulting a CPU that lacks a valid IDT), log `[SMP] AP cpu=%u apic_id=%u timed out or failed bringup (parked via INIT; marked FAILED)`, and continue bringing up remaining APs (never panic).

---

## 4. Per-CPU Data Layout (`CpuLocal`) & `GS` Usage (`arch/x86/percpu.h`)

All CPUs (BSP at index 0, APs at `1..N-1`) use the identical `CpuLocal` structure stored in a 64-byte cache-line-aligned static array `CpuLocal g_cpus[SMP_MAX_CPUS]`:

| Offset | Field | Type | Purpose |
|---:|---|---|---|
| `0` | `self` | `CpuLocal *` | Self pointer; enables single-instruction `this_cpu()` via `movq %gs:0, %rax` |
| `8` | `kernel_rsp` | `uint64_t` | Current thread Ring 0 stack top (`syscall_entry` reads `%gs:8`) |
| `16` | `user_rsp` | `uint64_t` | Scratch save slot for user `%rsp` (`syscall_entry` writes `%gs:16`) |
| `24` | `cpu_index` | `uint32_t` | Logical index `0..SMP_MAX_CPUS-1` (`0` = BSP) |
| `28` | `apic_id` | `uint32_t` | Hardware LAPIC / x2APIC ID |
| `32` | `acpi_uid` | `uint32_t` | ACPI Processor UID from MADT (used to match MADT LINT1 NMI entries) |
| `36` | `state` | `int32_t` | Atomic `CpuState` (`OFFLINE`, `ONLINE_CAPABLE`, `STARTING`, `ONLINE`, `FAILED`) |
| `40` | `entered` | `int32_t` | Atomic flag set as first action in `ap_main_c` (suppresses 2nd SIPI) |
| `44` | `is_bsp` | `uint8_t` | `1` on BSP, `0` on APs |
| `45` | `is_x2apic` | `uint8_t` | MADT source flag (`1` = Type 9, `0` = Type 0) |
| `46` | `nmi_gs_ok` | `uint8_t` | Set atomically in NMI handler when `this_cpu() == this_cpu()->self` |
| `48` | `expected_token` | `uint64_t` | Active bringup attempt token (cleared after startup completes/times out) |
| `56` | `current_thread` | `void *` | Pointer to active `Thread` (`&g_threads[cur]` on BSP, `NULL` on APs in 1E-2) |
| `64` | `kstack_top` | `uint64_t` | Base kernel stack top VA (16-byte aligned) |
| `72` | `kstack_guard` | `uint64_t` | Unmapped 4 KiB guard page VA below kernel stack |
| `80` | `ist_tops[4]` | `uint64_t[4]` | Top VAs of IST1 (`#DF`), IST2 (`NMI`), IST3 (`#DB`), IST4 (`#MC`) |
| `112` | `ist_guards[4]` | `uint64_t[4]` | Unmapped 4 KiB guard page VAs below each IST stack |
| `144` | `tss` | `struct tss64 *` | Pointer to this CPU's `tss_storage` |
| ... | `idle_halts` | `uint64_t` | Count of `hlt` wakeups in AP idle loop |
| ... | `ipi_ping_count` | `uint64_t` | Atomic count of `APIC_VEC_IPI_PING (0xF0)` received |
| ... | `ipi_tlb_count` | `uint64_t` | Atomic count of reserved `APIC_VEC_IPI_TLB (0xF1)` received |
| ... | `ipi_resched_count` | `uint64_t` | Atomic count of reserved `APIC_VEC_IPI_RESCHED (0xF2)` received |
| ... | `nmi_count` | `uint64_t` | Atomic count of NMIs received on this CPU |
| ... | `snap_*` | `uint64_t` | Captured `cr0`, `cr4`, `efer`, `xcr0`, `pat`, `star`, `lstar`, `fmask` for verification |
| ... | `mtrr_mismatches` | `uint32_t` | Count of MTRR differences vs BSP (logged, never reprogrammed) |
| ... | `gdt[7]` | `uint64_t[7]` | Per-CPU GDT (identical selectors `0x08..0x28`, unique TSS descriptor) |
| ... | `tss_storage` | `struct tss64` | Per-CPU 64-bit TSS (16-byte aligned) |

- `_Static_assert` verifies `offsetof(CpuLocal, self) == 0`, `offsetof(CpuLocal, kernel_rsp) == 8`, and `offsetof(CpuLocal, user_rsp) == 16`.
- Every CPU runs in Ring 0 with `MSR_IA32_GS_BASE = &g_cpus[i]` and `MSR_IA32_KERNEL_GS_BASE = 0` (user GS).
- Helpers:
  - `CpuLocal *this_cpu(void)` — reads `movq %gs:0, %rax`.
  - `CpuLocal *cpu_by_index(uint32_t idx)` — returns `&g_cpus[idx]` if `idx < cpu_count_total()`, else `NULL`.
- **Per-AP guarded stacks:** Allocated by the BSP before SIPI via `vmm_alloc_guarded_stack(16 KiB, &guard_va)` from a dedicated slice of `KSTACK_VIRT_BASE` (`KSTACK_AP_BASE = KSTACK_VIRT_BASE + 0x100000`, inside the pre-allocated `PML4[320]` slot, disjoint from thread slots `0..15`). Each stack has a 4 KiB unmapped guard page directly underneath its 16 KiB `RW+NX` mapping.

---

## 5. Paranoid IST Entry for NMI (`#2`), `#DB` (`#1`), `#DF` (`#8`), and `#MC` (`#18`)

### 5.1 Why Standard `CS & 3` Inspection Fails

Normal exceptions and maskable IRQs cannot preempt the 3-instruction `swapgs` window at `syscall_entry` (where `FMASK` cleared `IF=0` and `TF=0`) or `sysretq` (where `cli` cleared `IF=0`). However, **NMI**, **`#MC`**, **`#DF`**, and **`#DB`** (e.g. hardware watchpoint / single-step / ICEBP) can fire on **any** instruction — including inside the `swapgs` window where `CS == 0x08` (Ring 0) yet `MSR_IA32_GS_BASE` still holds User `GS` (`0`)!

### 5.2 Per-IST-Stack `CpuLocal *` Slot & Paranoid Stub (`arch/x86/boot.S`)

Every CPU's 4 IST stacks reserve the top 16 bytes for a read-only metadata slot initialized by the BSP before the CPU uses the stack:

```text
[ist_stack_end - 16] : (uint64_t)(uintptr_t)&g_cpus[cpu_index]   <-- expected kernel GS_BASE
[ist_stack_end -  8] : 0 (alignment padding)
TSS.ist[k]           = ist_stack_end - 16                        <-- 16-byte aligned initial IST RSP
```

When the CPU enters `isr1_stub` (`#DB`), `isr2_stub` (`NMI`), `isr8_stub` (`#DF`), or `isr18_stub` (`#MC`), the hardware loads `RSP = TSS.ist[k]` and pushes the 5-qword interrupt frame (40 bytes) plus error code (or stub dummy 0) and vector (16 bytes), followed by `PUSH_ALL_GPRS` (15 qwords = 120 bytes):
- Total frame size = `40 + 16 + 120 = 176` bytes.
- Therefore, **`176(%rsp)` ALWAYS holds the exact expected kernel `CpuLocal *` for the executing CPU!**

**Paranoid Entry (`isr_paranoid_common_stub`):**
1. Push dummy error code (vectors 1, 2, 18) and vector number; execute `PUSH_ALL_GPRS` (no `CS & 3` check, no `swapgs` yet).
2. Read `MSR_IA32_GS_BASE` (`movl $0xC0000101, %ecx; rdmsr; shlq $32, %rdx; orq %rdx, %rax`).
3. Compare `%rax` against `176(%rsp)` (this CPU's expected `CpuLocal *`):
   - **Equal:** kernel `GS` is already active -> set callee-saved `%rbx = 0`.
   - **Not equal** (arrived from Ring 3 OR from Ring 0 inside a `swapgs` window!):
     - Save original `%rax` (`saved_gs_base`) in callee-saved `%r12` and set `%rbx = 1` (or execute `swapgs` if `KERNEL_GS_BASE == 176(%rsp)`! Wait: what if we just check `KERNEL_GS_BASE` vs `GS_BASE`?).
     - **Subtlety check:** What if a user process ever had a non-zero user `GS` or an AP/BSP was in a `swapgs` window?
       - In ALL valid states (Ring 3, Ring 0 normal, Ring 0 inside `swapgs` window), **one** of `IA32_GS_BASE` or `IA32_KERNEL_GS_BASE` holds `expected_cpu` (`176(%rsp)`), and the other holds user GS!
       - Specifically: if `IA32_GS_BASE != expected_cpu`, executing `swapgs` installs `IA32_KERNEL_GS_BASE` into `IA32_GS_BASE`. If for any pathological reason `IA32_GS_BASE` STILL does not equal `expected_cpu` (e.g., nested corruption), fall back to `wrmsr(IA32_GS_BASE, expected_cpu)` and restore `saved_gs_base` via `wrmsr` on exit!
       - Using exact save/restore mode:
         - Case 0 (`%rbx = 0`): `GS_BASE == expected_cpu` -> do nothing on entry, do nothing on exit.
         - Case 1 (`%rbx = 1`): `GS_BASE != expected_cpu` -> execute `swapgs`; verify `rdmsr(GS_BASE) == expected_cpu`; on exit execute `swapgs` (fast, preserves both `GS_BASE` and `KERNEL_GS_BASE` exactly!).
         - Case 2 (`%rbx = 2`, defensive fallback): if after `swapgs` it still didn't match, `swapgs` back, save `old_gs` in `%r12`, `wrmsr(GS_BASE, expected_cpu)`, and on exit `wrmsr(GS_BASE, %r12)`.
4. Execute `cld; CLAC_SITE; movq %rsp, %rdi; call exception_c_handler`.
5. **Paranoid Exit:**
   - Never call `user_check_pending_kill_on_iret` on paranoid exit (NMI must resume transparently; `#DF`/`#MC` panic; Ring 3 `#DB` already switched off `IST3` via `user_kill_on_kstack` which never returns here!).
   - Wait — double-check Ring 3 `#DB` (`user_kill_on_kstack`)! When Ring 3 triggers `#DB` (`CTF`/`CICEBP`), `isr_paranoid_common_stub` swapped `GS_BASE` to `&g_cpus[0]` (`KERNEL_GS_BASE` = user GS = 0). `exception_c_handler()` calls `user_kill_on_kstack()`, which stays in Ring 0 and calls `schedule_locked()` — so `GS_BASE` MUST remain `&g_cpus[0]` (kernel GS), which is already true! No extra `swapgs` needed!
   - If `exception_c_handler` returns (e.g. NMI, or kernel `#DB`): restore exact prior `GS` state according to `%rbx` (`0` = none, `1` = `swapgs`, `2` = `wrmsr(GS_BASE, %r12)`), execute `POP_ALL_GPRS` (wait: in Case 2, `wrmsr` clobbers `eax/ecx/edx`, so do `wrmsr` BEFORE `POP_ALL_GPRS`; in Case 1, `swapgs` clobbers zero GPRs so we test `%rbx`, jump to two clean epilogues: `POP_ALL_GPRS; swapgs; addq $16, %rsp; iretq` vs `POP_ALL_GPRS; addq $16, %rsp; iretq`!).
   - Result: exact restoration of `GS_BASE`, `KERNEL_GS_BASE`, and all 15 GPRs across arbitrary instruction boundaries including inside `syscall_entry` / `sysretq`!

---

## 6. Per-AP Hardware Parity, LAPIC, IPIs, and Idle Loop

### 6.1 BSP Baseline Snapshot & AP Feature Parity

Before starting APs, the BSP records its active configuration in `BspCpuBaseline`:
- `cr0`, `cr4`, `efer`, `xcr0` (if `CR4.OSXSAVE`), `pat` (`IA32_PAT`), `star`, `lstar`, `fmask`, `has_smep`, `has_smap`, `has_xsave`, `has_pat`, `has_nx`, and MTRR registers (`IA32_MTRRCAP`, `IA32_MTRR_DEF_TYPE`, fixed MTRRs if enabled, variable MTRR base/mask pairs up to `VCNT`).

On entry to `ap_main_c(CpuLocal *cpu, uint64_t token)`:
1. Re-verify `token != 0 && token == __atomic_load_n(&cpu->expected_token, __ATOMIC_ACQUIRE)` and set `cpu->entered = 1` (`__ATOMIC_RELEASE`).
2. Load per-AP GDT (`lgdt`), reload segments (`0x08`/`0x10`), load per-AP TSS (`ltr 0x28`), load shared IDT (`lidt`).
3. Program `MSR_IA32_GS_BASE = cpu` and `MSR_IA32_KERNEL_GS_BASE = 0`.
4. **Mandatory CPUID feature verification:** Verify every feature enabled on the BSP:
   - NX (`CPUID 0x80000001 EDX[20]`)
   - PAT (`CPUID 0x01 EDX[16]`, if BSP enabled PAT)
   - FXSR (`CPUID 0x01 EDX[24]`) and SSE (`EDX[25]`)
   - SMEP (`CPUID 0x07.0 EBX[7]`, if BSP enabled SMEP)
   - SMAP (`CPUID 0x07.0 EBX[20]`, if BSP enabled SMAP)
   - XSAVE (`CPUID 0x01 ECX[26]`, if BSP enabled OSXSAVE) and matching supported `XCR0` mask (`(cpuid_0d_eax_edx & bsp_xcr0) == bsp_xcr0`).
   - If ANY BSP-enabled feature is absent on the AP: log `[SMP] AP cpu=%u apic_id=%u missing required feature (%s); refusing online`, store `CPU_FAILED` (`__ATOMIC_RELEASE`), and halt forever (`cli; hlt`).
5. **Apply identical control registers & MSRs:**
   - Program `IA32_PAT = bsp.pat` (with CR0 cache flush / TLB consistency before using memory).
   - Program `IA32_EFER = bsp.efer` (`LME | NXE | SCE`).
   - Program `CR0 = bsp.cr0` (`PE | MP | ET | NE | WP | PG`) and `CR4 = bsp.cr4` (`PAE | OSFXSR | OSXMMEXCPT | [OSXSAVE] | [SMEP] | [SMAP]`).
   - If `bsp.has_xsave`: program `XCR0 = bsp.xcr0` via `xsetbv`.
   - Program `IA32_STAR`, `IA32_LSTAR`, `IA32_FMASK` identically to BSP.
6. **MTRR comparison (read-only):** Read AP's `IA32_MTRRCAP`, `IA32_MTRR_DEF_TYPE`, and variable MTRR pairs; compare against BSP snapshot; log `[WARN]` on any mismatch and record `cpu->mtrr_mismatches`, **never reprogramming MTRRs**.
7. **AP LAPIC Initialization (`apic_init_ap`):**
   - Match BSP mode (enable `IA32_APIC_BASE` global enable + x2APIC bit 10 if `apic_is_x2apic()`, else xAPIC MMIO via shared `g_lapic_mmio`).
   - Set `TPR = 0`, clear `ESR` (write 0 twice), set `SVR = 0x100 | APIC_VEC_SPURIOUS (0xFF)`.
   - Mask LVT Timer, Error, Perf, Thermal, and **LINT0** (`LAPIC_LVT_MASKED`).
   - Configure **LINT1** as NMI matching any MADT Type 4 / Type 10 entry for this CPU's `acpi_uid` (or wildcard `0xFF`/`0xFFFFFFFF`).
   - Leave AP LAPIC timer masked and route zero IOAPIC pins to APs.
8. Snapshot live `CR0`, `CR4`, `EFER`, `XCR0`, `PAT`, `STAR`, `LSTAR`, `FMASK` into `cpu->snap_*`.
9. Publish `cpu->state = CPU_ONLINE` (`__ATOMIC_RELEASE`).
10. Enter idle loop:
    ```c
    for (;;) {
        __asm__ volatile("sti; hlt" ::: "memory");
        __atomic_fetch_add(&cpu->idle_halts, 1ULL, __ATOMIC_RELAXED);
    }
    ```

### 6.2 IPI Vectors & Delivery

| Vector | Constant | Handler | Behavior in 1E-2 |
|---|---|---|---|
| `0xF0` | `APIC_VEC_IPI_PING` | `ipi_ping_c_handler` | Increments `this_cpu()->ipi_ping_count`; if `g_ipi_pong_enabled` on an AP, replies with `APIC_VEC_IPI_PING` to BSP APIC ID; sends `lapic_eoi()`. |
| `0xF1` | `APIC_VEC_IPI_TLB` | `ipi_tlb_c_handler` | Reserved for 1E-3 TLB shootdown: increments `this_cpu()->ipi_tlb_count` and sends `lapic_eoi()`. |
| `0xF2` | `APIC_VEC_IPI_RESCHED` | `ipi_resched_c_handler` | Reserved for 1E-3 reschedule: increments `this_cpu()->ipi_resched_count` and sends `lapic_eoi()`. |

- `int apic_send_ipi(uint32_t apic_id, uint8_t vector)` — fixed delivery to target APIC ID (xAPIC or x2APIC).
- `int apic_send_ipi_all_but_self(uint8_t vector)` — fixed delivery with destination shorthand `All Excluding Self` (`0x3 << 18`) for both xAPIC and x2APIC.

### 6.3 Minimal Serial Spinlock

`serial_putc()`, `serial_puts()`, and `serial_printf()` acquire a minimal COM1-only `SpinLock g_serial_lock` (`arch/x86/spinlock.h`, implemented with `__atomic_compare_exchange_n` -> `lock cmpxchg` + `pause` + `irq_save`).
- Fatal kernel panic paths bypass/break `g_serial_lock` if needed so panic output is never suppressed.
- The NMI handler **never** acquires `g_serial_lock` (lock-free atomic counter increment + deferred logging on the BSP).

---

## 7. Strict Boundary: What APs May and May Not Call (1E-2)

| Allowed on APs | Forbidden on APs (BSP-only in 1E-2) |
|---|---|
| Reading/writing own `CpuLocal` (`this_cpu()`) | `kmalloc`, `kfree`, heap growth |
| Reading immutable boot/ACPI/BSP-baseline structs | `pmm_alloc_frame`, `pmm_free_frame`, `vmm_map_*`, `vmm_unmap_*`, `vmm_as_*` |
| Own LAPIC registers / `lapic_eoi()` / `apic_send_ipi()` | `thread_*`, `schedule_locked()`, `process_spawn_*` |
| Lock-free atomic increments on own counters | `dimonfs_*`, ATA I/O, desktop/GUI/PS2/framebuffer |
| Locked `serial_printf()` (only on error/mismatch) | Any uniprocessor global mutation (`g_threads`, `g_fs_lock`, `g_dirty`, etc.) |
| Paranoid NMI / `#DB` / `#DF` / `#MC` handlers + IPI handlers | Enabling AP LAPIC timer or unmasking IOAPIC IRQs |

---

## 8. Failure Handling Matrix

| Failure Condition | Handling |
|---|---|
| APIC inactive (`acpi=off`, bad MADT, PIC fallback) | `smp_init()` records BSP-only (1 CPU online) and returns cleanly. |
| No usable RAM page below 1 MiB for trampoline | Log `[WARN]`, skip AP bringup, stay uniprocessor on BSP. |
| `smp=off` or `maxcpus=1` | Skip AP bringup, log reason, stay uniprocessor on BSP. |
| Duplicate MADT APIC ID | Log `[WARN]`, ignore duplicate entry. |
| BSP missing from MADT | Log `[WARN]`, keep BSP at slot 0, continue enumerating APs. |
| AP entry has `apic_id > 255` in xAPIC mode | Log `[WARN]`, mark `CPU_FAILED`, do not truncate. |
| ICR delivery status timeout (xAPIC) | Abort attempt after 50 ms, mark `CPU_FAILED`, continue. |
| AP never reports online within 100 ms | Clear `attempt_token` & `expected_token`, mark `CPU_FAILED`, continue with next AP. |
| Late AP starts after timeout or duplicate SIPI | `ap_entry64` sees mismatched `target_apic_id` or `0`/already-claimed `attempt_token` and halts; BSP follows up with an INIT IPI so the rejected CPU returns cleanly to wait-for-SIPI state (immune to future NMIs). |
| AP lacks a BSP-enabled CPU feature (SMEP/SMAP/XSAVE/PAT/NX) | AP logs reason, stores `CPU_FAILED`, and halts; BSP observes `CPU_FAILED` and sends an INIT IPI to park the AP safely in wait-for-SIPI state before moving on. |
| AP MTRR differs from BSP | AP logs `[WARN]` mismatch count, does **not** reprogram MTRRs, continues bringup. |

---

## 9. Verification & Test Matrix (`DIMON_SELFTEST` + `tests/qemu_smp_test.py`)

All selftest hooks compile strictly under `#ifdef DIMON_SELFTEST`; release `dimon-kernel.elf` contains zero selftest symbols.

1. **`test=smp` (kernel selftest):**
   - Verifies every expected CPU is `CPU_ONLINE`, APIC IDs are pairwise distinct, `cpu->self == cpu` on every CPU, and `this_cpu() == &g_cpus[0]` on BSP.
   - Verifies `CR0`, `CR4`, `EFER`, `XCR0`, and `IA32_PAT` snapshots on every online AP are bit-for-bit identical to the BSP.
   - Verifies every AP kernel stack and IST1–IST4 stack is disjoint from all other stacks and has its guard page unmapped (`vmm_query_pte(guard) == 0`).
   - Runs multi-round bidirectional IPI ping-pong (`APIC_VEC_IPI_PING`) between BSP and every online AP, plus `apic_send_ipi_all_but_self()` broadcast on both `PING` and reserved `TLB`/`RESCHED` vectors, asserting exact counts on both sides.
   - Invokes selftest hook `smp_test_unresponsive_ap(0xFE)` targeting a non-existent APIC ID and verifies calibrated timeout completes cleanly without hanging and reports `CPU_FAILED`.
   - Unit-tests `smp_enumerate_madt()` with hostile synthetic MADTs: duplicate APIC IDs, BSP missing from MADT, disabled entries (`flags=0`), online-capable entries (`flags=2`), and x2APIC entries with IDs `> 255` (`0x105`).
2. **`test=smp_nmi` (multi-CPU paranoid NMI stress):**
   - Spawns active Ring 3 user processes (`NMISPIN.ELF` + `WORKERA.ELF`) on the BSP while QEMU HMP injects `nmi` (broadcast to all vCPUs).
   - Asserts every online CPU (`0..online-1`) observed `nmi_count > 0` with `nmi_gs_ok == 1`, user processes exit cleanly, and `0` physical frame or budget leaks occur.
3. **`tests/qemu_smp_test.py` (`make regression-smp`, included in `make regression` & CI):**
   - `-smp 1`, `-smp 2`, `-smp 4`, `-smp 8` on `-machine pc` and `-machine q35`, BIOS and OVMF.
   - `-smp 4,maxcpus=8` -> asserts exactly 4 CPUs online (4 online-capable entries not started).
   - `smp=off` with `-smp 4` -> asserts exactly 1 CPU online.
   - `maxcpus=2` with `-smp 4` -> asserts exactly 2 CPUs online.
   - `test=smp_nmi` with `-smp 4` -> HMP `nmi` across all 4 vCPUs while Ring 3 user processes run on BSP.
   - `-smp 4 -cpu qemu64,+smep,+smap,+x2apic` -> asserts real `mode=x2APIC` + 4 CPUs online + x2APIC IPI ping-pong on QEMU >= 9.0 / `DIMON_REQUIRE_X2APIC=1` (`ubuntu-latest` CI), printing explicit `SKIP` (never `PASS`) on QEMU < 9.0.
   - Every live case verifies desktop responsiveness (PS/2 keyboard/mouse) and clean ACPI S5 shutdown.
   - Release binary check verifies zero SMP selftest symbols in `dimon-kernel.elf` and validates release `smp=off` / `maxcpus=2`.
4. **Full regression preservation:** All 12 existing regression suites (`test`, `test-mknapp`, `regression-qemu`, `regression-selftest`, `regression-mm1a`, `regression-usermode`, `regression-elf`, `regression-fpu`, `regression-step0`, `regression-apic`, `regression-persistent`, `regression-uefi`) continue to pass unchanged.
