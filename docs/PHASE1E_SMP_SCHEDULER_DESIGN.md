# Dimon OS Phase 1E-3 Design Note — Locking, Global State Audit, TLB Shootdown, and SMP Scheduler

- **Status:** Active design for Milestone 1E, Part 3 (split into **PR 1E-3a**: Step 0 fixes S0.1–S0.6, locking primitives, global state audit & locks, TLB shootdown; and **PR 1E-3b**: per-CPU idle/context switch, SMP scheduler, per-AP calibrated timers, user processes on all CPUs, and full SMP torture tests)
- **Depends on:**
  - Milestone 1A ([PHASE1A_MEMORY_DESIGN.md](PHASE1A_MEMORY_DESIGN.md))
  - Milestone 1B ([PHASE1B_USERMODE_DESIGN.md](PHASE1B_USERMODE_DESIGN.md))
  - Milestone 1C ([PHASE1C_ELF_LOADER_DESIGN.md](PHASE1C_ELF_LOADER_DESIGN.md))
  - Milestone 1D ([PHASE1D_FPU_DESIGN.md](PHASE1D_FPU_DESIGN.md))
  - Milestone 1E-1 ([PHASE1E_ACPI_APIC_DESIGN.md](PHASE1E_ACPI_APIC_DESIGN.md))
  - Milestone 1E-2 ([PHASE1E_SMP_BRINGUP_DESIGN.md](PHASE1E_SMP_BRINGUP_DESIGN.md))
- **Out of Scope (explicitly excluded from Milestone 1E-3):**
  - PCID (`CR4.PCIDE` remains `0`), NUMA, CPU hotplug, RCU, device IRQ balancing (IOAPIC device IRQs stay routed to BSP), MSI/MSI-X, real-time priorities, moving desktop/GUI out of the legacy subsystem lock, and Milestone 1F.

---

## 1. Step 0 — Milestone 1E-2 Review Hardening (S0.1–S0.6)

### 1.1 S0.1 — Safely Parking Failed and Rejected APs
An AP rejected in `ap_entry64` (attempt-token or APIC-ID mismatch) or halted in `ap_halt_failed()` (feature parity failure) previously stopped in `cli; hlt` while potentially still using the trampoline GDT with no valid IDT. Any later NMI (panic stop-CPU IPI, watchdog, platform NMI) would triple-fault that CPU and reset the platform.

**Fix:**
- After the BSP clears `attempt_token` and `expected_token` (on timeout, rejection, or `CPU_FAILED` from `ap_halt_failed()`), the BSP issues an **INIT IPI (assert)** (`apic_send_init_ipi(cpu->apic_id)`) followed by a calibrated `200 us` settle delay.
- Hardware INIT resets the failed/late AP cleanly back into the **wait-for-SIPI** state where it executes no instructions and cannot triple-fault on subsequent platform NMIs.

### 1.2 S0.2 — Elimination of Broadcast Shorthand IPIs
`apic_send_ipi_all_but_self()` previously used the `All Excluding Self` (`3 << 18`) ICR shorthand, which delivers IPIs even to `CPU_FAILED`, parked, or `CPU_ONLINE_CAPABLE` CPUs.

**Fix:**
- Remove `apic_send_ipi_all_but_self()` completely.
- Introduce explicit `uint64_t` CPU bitmask helpers (`CpuMask`, covering `0..63 = SMP_MAX_CPUS`):
  - `apic_send_ipi_mask(uint64_t cpu_mask, uint8_t vector)`
  - `apic_send_ipi_online_others(uint8_t vector)`
  - `apic_send_nmi_mask(uint64_t cpu_mask)`
- Every multi-CPU fixed IPI (`PING`, `TLB`, `RESCHED`) and every stop-CPU NMI IPI iterates exclusively over validated `CPU_ONLINE` bits in the target mask and transmits individual directed IPIs.

### 1.3 S0.3 — Exact MMIO Allocation Tracking & Shootdown on Unmap
`vmm_unmap_mmio(va, size)` previously validated only that the requested bitmap bits were set, allowing a caller passing a smaller size to free a prefix of a live mapping (including a fake guard bit) while leaving PTEs mapped.

**Fix:**
- Maintain a fixed tracking table `MmioAlloc g_mmio_allocs[MMIO_MAX_ALLOCS]` protected by `g_mmio_lock` recording `{ orig_va, orig_size, base_page, pages }` for every live `vmm_map_mmio()` allocation.
- `vmm_unmap_mmio(va, size)` rejects (returns `-1`) any call whose `va` or `size` does not match an active recorded allocation verbatim.
- Before releasing the MMIO bitmap range back for reuse, `vmm_unmap_mmio()` clears the PTEs and executes a cross-CPU kernel **TLB shootdown** (`vmm_tlb_shootdown(NULL, va_base, pages, 0)`) so no other CPU retains a stale TLB translation for the unmapped MMIO range.

### 1.4 S0.4 — Fresh-Clone `make regression` Prerequisites
All regression Makefile targets (`regression-artifacts`, `regression-*`) depend directly on `dimon-kernel.elf` (which transitively builds `dimon-mkiso`, `SNAKE.APP`, `dimon-disk.img`, and the release ELF), ensuring `make regression REG_BUILD=/tmp/dr` succeeds from a fresh clone without a prior `make all`.

### 1.5 S0.5 — Nested NMI Hazard Audit & Detection
NMI runs on per-CPU `IST2`. If code inside the NMI handler ever faults into an exception that executes `iretq` (such as an `.ex_table` fixup), hardware unmasks NMIs prematurely and a second NMI overwrites the live `IST2` stack frame.

**Audit & Invariants:**
- The NMI path (`isr2_stub` -> `isr_paranoid_common_stub` -> `exception_c_handler` vector `2`) never dereferences user addresses, never touches MMIO or UART, never acquires any spinlock or mutex, never calls `.ex_table`-protected helpers, and never executes `iretq` before returning to the stub epilogue.
- `CpuLocal` tracks `int32_t nmi_depth` and `uint64_t nmi_nest_violations`.
- Entry into vector `2` atomically increments `nmi_depth`; if the previous depth was non-zero, `nmi_nest_violations` is incremented (panicking immediately in `DIMON_SELFTEST` builds; recording a deferred `[ERROR]` in release builds). Exit atomically decrements `nmi_depth`.
- When `g_panic_stop_requested` is set, the NMI handler sets `cpu->stop_ack = 1`, decrements `nmi_depth`, and halts permanently in `cli; hlt` without executing `iretq` (so x86 hardware keeps NMIs latched/blocked on stopped CPUs; even if an emulator re-delivers an NMI, the stop-check runs first and halts safely).

### 1.6 S0.6 — SMP-Safe `panic()` and Stop-CPU Protocol
1. Disable local interrupts (`cli()`).
2. Compete atomically on `g_panic_claimed` (`__atomic_compare_exchange_n`, `0 -> 1`):
   - **Losers (secondary panicking CPUs):** set `cpu->stop_ack = 1` and halt forever in `cli; hlt` without printing.
   - **Winner (first panicking CPU):** records `g_panic_cpu_index`, publishes `g_panic_stop_requested = 1` (`__ATOMIC_RELEASE`), builds the online-other CPU mask, and delivers directed NMI IPIs via `apic_send_nmi_mask(other_mask)`.
3. Wait up to `200 ms` (calibrated via `apic_delay_us()`) for all targeted CPUs to report `stop_ack == 1`.
4. Force-unlock `g_serial_lock` (and mark framebuffer/legacy locks bypassed for panic).
5. Emit the panic report **once** over COM1 (panicking CPU index/APIC ID, held-lock stack if `DIMON_SELFTEST`, stopped CPU count, registers/fault info), draw the panic framebuffer screen **once**, print `System halted.`, and halt forever.

---

## 2. Locking Primitives & Rules (`lock.h`, `arch/x86/lock.c`)

### 2.1 Fair Ticket Spinlock (`SpinLock`)
- **Fields:** `uint32_t next_ticket`, `uint32_t now_serving`, `uint16_t rank`, `uint16_t sub_rank`, `const char *name`, plus debug fields under `#ifdef DIMON_SELFTEST` (`int32_t owner_cpu`, `uint64_t acquire_rip`, `uint64_t acquires`, `uint64_t contentions`).
- **API:**
  - `spin_lock(lk)` / `spin_unlock(lk)` (disables local preemption via `preempt_count++`; caller must guarantee lock is never acquired from an IRQ handler on the same CPU)
  - `spin_lock_irqsave(lk)` / `spin_unlock_irqrestore(lk, flags)` (saves/masks local IRQs + `preempt_count++`)
  - `spin_trylock(lk)` / `spin_trylock_irqsave(lk, &flags)` (non-blocking ticket CAS)
- **Debug Diagnostics (`DIMON_SELFTEST`):**
  - **Recursion detection:** asserts `lk->owner_cpu != current_cpu` before taking a ticket.
  - **Non-owner unlock detection:** asserts `lk->owner_cpu == current_cpu` on unlock.
  - **Bounded spin watchdog:** monitors calibrated elapsed time (`> 5 s` via HPET/TSC) while spinning, printing lock name, `owner_cpu`, `acquire_rip`, and panicking in `DIMON_SELFTEST`.
  - **Per-CPU held-lock stack (`held_locks[16]`):** enforces strictly increasing static rank on every acquisition and prints all held locks on panic.

### 2.2 Static Lock Rank Hierarchy (Strictly Increasing)

| Rank | Constant | Type | Protects |
|---:|---|---|---|
| `10` | `LOCK_RANK_LEGACY` | Sleeping `Mutex` | Legacy subsystem: `dimonfs`, ATA I/O, desktop file/sync ops |
| `15` | `LOCK_RANK_TEST_MUTEX` | Sleeping `Mutex` | Selftest sleeping mutexes |
| `20` | `LOCK_RANK_PROC` | `SpinLock` | Thread/process table `g_threads[]`, spawn limits, generation counters |
| `25` | `LOCK_RANK_WAITQ` | `SpinLock` | Sleeping `Mutex` internal FIFO waitqueue |
| `30` | `LOCK_RANK_RUNQ` | `SpinLock` | Per-CPU runqueues (`sub_rank = cpu_index`; double-locked strictly `a < b`) |
| `40` | `LOCK_RANK_HEAP` | `SpinLock` | Kernel heap (`kmalloc`/`kfree` block list & expansion) |
| `45` | `LOCK_RANK_MMIO` | `SpinLock` | MMIO virtual window bitmap & exact allocation table |
| `50` | `LOCK_RANK_VMM_AS` | `SpinLock` | Per-`VmmAddressSpace` user page tables (`PML4[0..255]`) |
| `55` | `LOCK_RANK_VMM_KERNEL` | `SpinLock` | Master kernel page tables (`PML4[256..511]`), thread/AP stack slots, NAPP region |
| `60` | `LOCK_RANK_PMM` | `SpinLock` | Physical frame bitmap, `g_pmm_total_free`, `g_pmm_next_hint` |
| `65` | `LOCK_RANK_BUDGET` | `SpinLock` | Global user physical page budget (`g_user_global_pages`) |
| `70` | `LOCK_RANK_TLB` | `SpinLock` | Cross-CPU TLB shootdown coordinator (acquired via trylock+poll) |
| `75` | `LOCK_RANK_RNG` | `SpinLock` | Software PRNG fallback state (`g_prng_state`) & warning flag |
| `80` | `LOCK_RANK_INPUT` | `SpinLock` | PS/2 keyboard & mouse ring buffers and decoder state |
| `85` | `LOCK_RANK_SPEAKER` | `SpinLock` | PC speaker state (`g_speaker_on`, `g_speaker_end_ms`, PIT2/port `0x61`) |
| `90` | `LOCK_RANK_SERIAL` | `SpinLock` | COM1 UART port (`0x3F8`) — strict leaf lock |

- **Equal-rank exception:** `LOCK_RANK_RUNQ` permits nesting two runqueue locks **only** when `new_lock->sub_rank > top_held->sub_rank` (ascending `cpu_index` order for migration/pull balancing).
- **No sleeping under spinlocks:** Every `Mutex` rank (`10..19`) is strictly below every `SpinLock` rank (`20..90`), and `assert_can_sleep()` additionally enforces `preempt_count == 0`, `irq_depth == 0`, and `IF == 1`.

### 2.3 Per-CPU `preempt_count` and `irq_depth`
- `CpuLocal.preempt_count` is incremented on every `spin_lock*` / `preempt_disable` and decremented on `spin_unlock*` / `preempt_enable`.
- `CpuLocal.irq_depth` is incremented on entry to every hardware IRQ / IPI handler and decremented before return.
- `assert_can_sleep(const char *where)` is enforced on `mutex_lock()`, `thread_yield()`, and blocking waits: sleeping with `preempt_count > 0`, `irq_depth > 0`, or `IF == 0` panics in `DIMON_SELFTEST` and logs `[ERROR]` in release.

### 2.4 Sleeping Mutex (`Mutex`)
- **Fields:** `SpinLock waitq_lock` (`LOCK_RANK_WAITQ`), `void *owner` (`Thread *`), `void *wait_head`, `void *wait_tail` (FIFO linked list via `Thread.wait_next`), `uint16_t rank`, `const char *name`, `uint64_t acquires`, `uint64_t contentions`.
- **Acquire (`mutex_lock`):** validates `assert_can_sleep()`, checks recursion (`owner == current`), acquires `waitq_lock`; if unowned takes ownership immediately; otherwise increments `contentions`, appends current thread to FIFO tail, marks thread `TH_SLEEPING`, releases `waitq_lock`, and invokes scheduler (`sched_sleep_current()`).
- **Release (`mutex_unlock`):** validates `owner == current`, acquires `waitq_lock`; if FIFO queue non-empty, pops `next`, hands off ownership directly (`m->owner = next`, `m->acquires++`), releases `waitq_lock`, and wakes `next` via `sched_wakeup_thread(next)` (which sends `APIC_VEC_IPI_RESCHED` if `next` belongs to a remote CPU).
- `dimonfs_lock()` / `dimonfs_unlock()` wrap `g_legacy_mutex` (`LOCK_RANK_LEGACY`) directly, preserving `acquires` and `contentions` counters for `test=step0`.

### 2.5 Atomic Operations & Zero Volatile Locks
- All lock-free counters and state flags use GCC `__atomic_*` builtins with explicit memory ordering (`__ATOMIC_RELAXED`, `__ATOMIC_ACQUIRE`, `__ATOMIC_RELEASE`, `__ATOMIC_ACQ_REL`).
- Hardware MMIO pointers (`g_lapic_mmio`, `g_hpet_mmio`, `ioapic->mmio`) retain `volatile` for memory-mapped hardware I/O semantics only. Zero `volatile` flags are used as synchronization locks anywhere in the kernel.

---

## 3. Global State Audit Inventory

Every mutable file-scope global in the kernel is categorized below:

| File | Symbols | Protection Strategy |
|---|---|---|
| `arch/x86/mm.c` | `g_pmm_bmp_*`, `g_pmm_total_free`, `g_pmm_next_hint` | `g_pmm_lock` (`LOCK_RANK_PMM`, fine-grained) |
| `arch/x86/mm.c` | `g_pmm_max_*`, `g_pmm_total_ram`, `g_pmm_usable[]`, `g_mm_regions[]`, `g_ap_trampoline_phys`, `g_phys_map_offset`, `g_pml4_phys`, `g_hhdm_*`, `g_pat_*`, `g_guard_saved[]`, `g_lfb_virt_saved` | Init-once read-only after `vmm_init()` (BSP boot) |
| `arch/x86/mm.c` | `g_mmio_bmp[]`, `g_mmio_allocs[]` | `g_mmio_lock` (`LOCK_RANK_MMIO`, fine-grained) |
| `arch/x86/mm.c` | `g_user_global_pages`, `g_user_global_max_pages` | `g_budget_lock` (`LOCK_RANK_BUDGET`, fine-grained) |
| `arch/x86/mm.c` | `g_heap_mapped`, `g_slot_stacks[]`, `g_slot_stack_pages[]`, `g_ap_stack_next`, `g_napp_frames[]`, `g_napp_mapped_pages`, kernel page table edits (`vmm_map_page`/`unmap_page`) | `g_vmm_kernel_lock` (`LOCK_RANK_VMM_KERNEL`, fine-grained) |
| `arch/x86/mm.c` | Per-process `VmmAddressSpace` page tables & `mapped_pages` | Per-AS `as->lock` (`LOCK_RANK_VMM_AS`) + atomic `as->active_cpus` |
| `arch/x86/mm.c` | TLB shootdown coordinator & per-CPU mailboxes | `g_tlb_lock` (`LOCK_RANK_TLB`) + `__atomic` mailbox seq/ack |
| `kernel_runtime.c` | `g_heap_start`, `g_heap_len`, `g_heap_head`, `g_heap_tail` | `g_heap_lock` (`LOCK_RANK_HEAP`, fine-grained; UP `kmalloc_irqsafe` removed) |
| `arch/x86/kernel.c` | `g_serial_lock`, `g_serial_init` | `g_serial_lock` (`LOCK_RANK_SERIAL`, fine-grained leaf lock) |
| `arch/x86/kernel.c` | `g_prng_state`, `g_hw_rng_fallback_warned` | `g_rng_lock` (`LOCK_RANK_RNG`, fine-grained) |
| `arch/x86/kernel.c` | `g_speaker_on`, `g_speaker_end_ms` | `g_speaker_lock` (`LOCK_RANK_SPEAKER`, fine-grained) |
| `arch/x86/kernel.c` | `g_kbd_queue[]`, `g_kbd_mod_queue[]`, `g_kbd_head/tail`, `g_shift/ctrl/alt_down`, `g_extended_prefix`, `g_mouse_*` | `g_input_lock` (`LOCK_RANK_INPUT`, fine-grained; IRQ1/12 routed to BSP) |
| `arch/x86/kernel.c` | `g_threads[]`, `g_next_proc_gen`, `g_user_proc_count`, `g_proc_max_pages` | `g_proc_lock` (`LOCK_RANK_PROC`, fine-grained) |
| `arch/x86/kernel.c` | `g_current`, `g_slice` | **Removed** in 1E-3b -> moved to per-CPU `CpuLocal` (`this_cpu()`) |
| `arch/x86/kernel.c` | `g_ticks_ms`, `g_uptime_secs`, `g_lapic_timer_ticks`, `g_pit_irq0_ticks`, `g_kbd/mouse/ata/spurious_irq_count`, `g_nmi_count`, `g_syscall_iretq_fallbacks` | `__atomic_*` counters (`g_ticks_ms` incremented strictly by BSP) |
| `arch/x86/kernel.c` | `g_nmi_logged`, `g_nmi_last_rip/cs` | BSP-only diagnostic flush (`nmi_flush_log()`) + per-CPU `CpuLocal.nmi_*` |
| `arch/x86/kernel.c` | `g_lfb_*`, `g_cmdline`, `g_mb2_*`, `g_require_smep_smap`, `g_cpu_smep/smap/rdseed/rdrand`, `g_root_disk`, `g_data_disk`, `g_idt[]` | Init-once read-only after boot (BSP) |
| `arch/x86/kernel.c` | `g_legacy_mutex` (replaces `g_fs_lock`/`g_fs_lock_owner`) | `LOCK_RANK_LEGACY` (coarse legacy subsystem sleeping mutex) |
| `dimonfs.c` | FAT16 disk state, `g_dirty[]`, `g_dimonfs_write_yield_hook` | `g_legacy_mutex` via `dimonfs_lock()`/`dimonfs_unlock()` (coarse) |
| `arch/x86/ata.c` | PIO ATA I/O ports (`0x1F0..0x1F7`, `0x3F6`) | `g_legacy_mutex` via `dimonfs_lock()` (coarse; IRQ14/15 routed to BSP) |
| `desktop.c` | `g_vm`, window manager, apps (`calc_*`, `note_*`, `fm_*`, `paint_*`, `snake_*`, `term_*`, `dlg_*`, `g_app_*`), framebuffer flush | **BSP-only** (desktop thread pinned to CPU 0) + `g_legacy_mutex` for FS calls (coarse) |
| `arch/x86/acpi.c` | `g_acpi_info` | Init-once read-only after `acpi_init()` (BSP boot) |
| `arch/x86/apic.c` | `g_apic_active`, `g_lapic_x2apic`, `g_lapic_mmio`, `g_bsp_lapic_id`, `g_ioapics[]`, `g_hpet_*`, `g_tsc_per_10ms` | Init-once read-only after `apic_init()` (BSP boot; per-CPU LAPIC HW private per CPU) |
| `arch/x86/fpu.c` | `g_fpu_use_xsave`, `g_fpu_has_avx`, `g_fpu_save_size`, `g_fpu_xcr0`, `g_fpu_mxcsr_mask`, `g_fpu_clean_template[]` | Init-once read-only after `fpu_init()` (BSP boot) |
| `arch/x86/elf.c` | `g_elf_loads_with_if_enabled` | `__atomic_fetch_add` counter |
| `arch/x86/smp.c` | `g_bsp_base`, `g_smp_acpi`, `g_tramp_*`, `g_bsp_apic_id`, `g_smp_off_cmd`, `g_maxcpus_cmd`, `g_online_cap_cnt`, `g_enum_scratch[]` | Init-once read-only after `smp_init()` (BSP boot); `g_ipi_pong_en` via `__atomic` |

**Coarse subsystems remaining in Milestone 1E-3:** `desktop.c` (pinned to BSP), `dimonfs.c`, and `arch/x86/ata.c` share `g_legacy_mutex` (`LOCK_RANK_LEGACY`) and will be decomposed in a later milestone.

---

## 4. TLB Shootdown Protocol (Vector `0xF1`, `APIC_VEC_IPI_TLB`)

### 4.1 Per-Address-Space Active CPU Mask
- `VmmAddressSpace` stores `uint64_t active_cpus` (updated atomically).
- On `vmm_as_switch(as)` (and initial process entry), bit `(1ULL << this_cpu()->cpu_index)` is set in `as->active_cpus` (`__ATOMIC_ACQ_REL`) before loading `%cr3`.
- Bits are cleared lazily when a shootdown discovers that a target CPU is no longer running `as->pml4_phys` (or on `vmm_as_destroy()`).
- Kernel-half shootdowns (`as == NULL || as->is_kernel`) target `smp_online_mask() & ~(1ULL << self)`.

### 4.2 Flush Strategy & Threshold
- **`TLB_SHOOTDOWN_FULL_THRESHOLD = 16` pages:**
  - `1..16` pages: execute `invlpg` per page.
  - `> 16` pages or `pages == 0` (full flush): reload `%cr3` (for non-global mappings).
  - Global pages (`is_global != 0`): always flush via `invlpg` per page (or toggle `CR4.PGE` off/on for full global flush), never relying solely on a `%cr3` reload.
  - `CR4.PCIDE` stays `0` on all CPUs in Milestone 1E-3.

### 4.3 Deadlock-Free Protocol
Two CPUs calling `vmm_tlb_shootdown()` concurrently with interrupts disabled would deadlock if one held a global spinlock while waiting for an IPI ack from the second.

**Protocol:**
1. Caller updates PTEs first under `as->lock` or `g_vmm_kernel_lock`.
2. Initiator calls `vmm_tlb_shootdown(as, start_va, pages, is_global)`:
   - Saves IRQs (`irq_save()`) and acquires `g_tlb_lock` using a **`spin_trylock()` loop that calls `tlb_poll_local()` on every failed iteration**. Thus any CPU waiting to become the initiator still services incoming shootdowns from the current holder.
   - Computes `targets = target_mask & smp_online_mask() & ~(1ULL << self)`.
   - If `targets != 0`:
     - Allocates monotonic `seq = ++g_tlb_seq`.
     - Populates each target CPU's `TlbMailbox` (`pml4_phys`, `start_va`, `pages`, `is_global`, then `__atomic_store_n(&mb->req_seq, seq, __ATOMIC_RELEASE)`).
     - Sends directed IPIs via `apic_send_ipi_mask(targets, APIC_VEC_IPI_TLB)` (never a shorthand).
   - Flushes local TLB (`tlb_flush_local()`).
   - If `targets != 0`: polls each target's `mb->ack_seq == seq` (`__ATOMIC_ACQUIRE`) while continuing to call `tlb_poll_local()` and `pause`.
   - Bounded timeout (`2 s` calibrated via HPET/TSC): logs any unacknowledged CPU IDs and panics in `DIMON_SELFTEST`.
   - Releases `g_tlb_lock` and restores IRQs.
3. Target CPUs run `ipi_tlb_c_handler()` -> `tlb_poll_local()` -> checks `req_seq != ack_seq`, executes local flush if `pml4_phys == 0` (kernel) or `vmm_current_cr3() == pml4_phys` (else lazily clears its bit in `as->active_cpus`), stores `ack_seq = req_seq` (`__ATOMIC_RELEASE`), sends `lapic_eoi()`.
4. **Physical Frame Reclamation Ordering:** Every unmap (`SYS_MEM_UNMAP`, `vmm_as_destroy`, ELF error paths, `vmm_free_thread_stack`, `vmm_unmap_mmio`, `vmm_napp_unload`) completes the TLB shootdown and waits for **all target acks** BEFORE returning any physical frame or virtual slot to PMM/MMIO allocators.
5. **Permission Changes:** Downgrades (`RW -> RO`, `X -> NX`, `U -> S`, e.g. `PT_GNU_RELRO` and NAPP W^X `vmm_napp_finish_load`) trigger `vmm_tlb_shootdown()`; pure permission upgrades do not.

---

## 5. Per-CPU Kernel State, Context Switch, and SMP Scheduler (PR 1E-3b)

### 5.1 Per-CPU State & Idle Threads
- `CpuLocal.current_thread` replaces the single global `g_current`.
- Every online CPU owns a permanent idle `Thread` (`g_idle_threads[cpu_idx]`) running on that CPU's dedicated boot/AP kernel stack. Idle threads are never placed on any runqueue; when a CPU's runqueue is empty, it switches to its idle thread, which runs `sti; hlt` (servicing IRQs, IPIs, and periodic load balancing).

### 5.2 SMP Context Switch Race Prevention (`on_cpu` Handoff)
A thread `prev` being switched out on CPU X must never start executing on CPU Y before X has saved `prev`'s FPU state, pushed `prev`'s callee-saved registers, stored `prev->rsp`, and switched `%rsp` off `prev`'s kernel stack.

**Protocol:**
1. CPU X disables IRQs, acquires `rq->lock`, selects `next` (removing `next` from runqueue; if `prev` is still `TH_RUNNING` and not idle, sets `prev->state = TH_READY` and re-enqueues `prev` — `prev->on_cpu` is **still 1**!).
2. CPU X releases `rq->lock` (IRQs still disabled).
3. If `prev != next`:
   - **Save `prev` FPU eagerly** (`fpu_enable(); fpu_save(prev->fpu_state);`) while `prev->on_cpu == 1`.
   - **Wait for `next->on_cpu == 0`** (`while (__atomic_load_n(&next->on_cpu, __ATOMIC_ACQUIRE) != 0) pause;`), then claim `__atomic_store_n(&next->on_cpu, 1, __ATOMIC_RELEASE)`.
   - Update `cpu->current_thread = next`, `cpu->tss->rsp0 = next->kstack_top`, `cpu->kernel_rsp = next->kstack_top`.
   - Switch `CR3` if `next->as->pml4_phys != vmm_current_cr3()`, setting `this_cpu` bit in `next->as->active_cpus` before `mov %cr3`.
   - **Restore `next` FPU** (if user: `fpu_enable(); fpu_restore(next->fpu_state);`; if kernel: scrub clean if `prev` was user, then `fpu_disable_for_kernel()` keeping `CR0.TS = 1` on every CPU).
   - Call `context_switch_smp(&prev->rsp, next->rsp, &prev->on_cpu)` in `arch/x86/boot.S`, which switches `%rsp` to `next->rsp` **before** executing `movl $0, (%rdx)` (`prev->on_cpu = 0`, x86 TSO release).
4. Reaping of `TH_ZOMBIE` threads checks `__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) == 0` before tearing down `t->as` (which shoots down `t->as->active_cpus`), freeing `t->stack` (with kernel shootdown), and freeing `t->fpu_phys`.

### 5.3 Per-CPU Runqueues, Load Balancing, Affinity, and Timers
- **Per-CPU runqueues:** Each `CpuLocal` holds a FIFO circular/linked ready queue protected by `rq.lock` (`LOCK_RANK_RUNQ`, `sub_rank = cpu_index`). Migration locks two runqueues strictly in ascending `cpu_index` order (`min(a,b)` then `max(a,b)`).
- **Placement:** `thread_create()` and `process_spawn_elf_fs()` pick the online CPU allowed by `affinity_mask` with the smallest `nr_running`.
- **Periodic Pull Balancing:** Every 20 ticks (`20 ms`) on the LAPIC timer tick (or when going idle), a CPU scans online peers for the busiest runqueue; if `busiest_nr >= my_nr + 2` (hysteresis preventing oscillation), it double-locks `(min, max)` and pulls one `TH_READY` thread whose `affinity_mask` permits the local CPU.
- **Affinity API:**
  - Kernel: `thread_set_affinity(int pid, uint64_t mask)`, `thread_get_affinity(int pid)`.
  - User syscalls: `DIMON_SYS_SET_AFFINITY(uint64_t cpu_mask)` (can only **narrow** caller's current mask: `(new_mask & ~cur_mask) == 0` and `(new_mask & online_mask) != 0`), `DIMON_SYS_GET_AFFINITY(uint64_t *out_mask)` (writes the full 64-bit mask via `copy_to_user()` so bit 63 never collides with negative error codes), `DIMON_SYS_GET_CPU()`.
  - Desktop thread (`pid = 0`) is pinned to BSP (`affinity_mask = 1ULL << 0`).
- **Per-CPU Calibrated 1000 Hz LAPIC Timers & Timekeeping:**
  - Each AP calibrates its own LAPIC timer ticks/ms against HPET (or serialized PIT channel 2 fallback) during bringup and logs `[SMP] AP cpu=%u LAPIC timer calibrated via %s: %u ticks/ms`.
  - All online CPUs run periodic 1000 Hz LAPIC timers on `APIC_VEC_LAPIC_TIMER (0x30)` driving local preemption (`cpu->slice >= TH_TICK_SLICE`).
  - `g_ticks_ms` is advanced **only by the BSP** (monotonic 1 kHz system clock; HPET remains the high-resolution calibrated delay clock).
- **Remote Wakeup & Cross-CPU Deferred Kill:**
  - Enqueuing a newly runnable thread on a remote CPU `dst != self` (when `dst` is idle or preemption is requested) sends `APIC_VEC_IPI_RESCHED (0xF2)` to `dst`.
  - `thread_kill(pid)` on a user process sets `kill_pending = 1` (`__ATOMIC_RELEASE`) and sends `APIC_VEC_IPI_RESCHED` to `t->last_cpu` if running remotely so termination executes promptly on return to Ring 3.
- **IOAPIC Device IRQ Routing:** Keyboard (IRQ 1), PS/2 Mouse (IRQ 12), and ATA (IRQ 14/15) remain routed exclusively to the BSP in Milestone 1E-3.

---

## 6. Test Matrix (`DIMON_SELFTEST` Only; Zero Symbols in Release)

### 6.1 PR 1E-3a Verification
1. **S0.1 AP Parity Failure + NMI:** `smp_fail_ap=1` forces AP 1 parity failure -> BSP parks AP 1 via INIT -> HMP `nmi` to all CPUs -> system survives cleanly without triple fault.
2. **S0.3 Exact MMIO Unmap + Shootdown:** `vmm_unmap_mmio()` rejects partial size, oversized, and unaligned/wrong-base unmaps; valid unmap performs kernel TLB shootdown across online CPUs and frees VA slot cleanly.
3. **S0.4 Fresh Clone:** `make clean && make regression-apic REG_BUILD=/tmp/dr` succeeds without prior `make all`.
4. **S0.5 NMI Nesting Check:** Per-CPU `nmi_depth` verified `0` outside NMI, `0` nesting violations across all NMI tests.
5. **S0.6 `test=panic_smp`:** AP 1 triggers `kernel_panic()` while BSP and other APs are active -> exactly 1 panic dump, panicking CPU reported as `index=1`, all other online CPUs stopped via directed NMI IPIs.
6. **Lockdep & Locking Primitives:** Ticket spinlock + `irqsave` + sleeping mutex functional & contention checks + deliberate lock-rank violation caught by lockdep.
7. **TLB Shootdown (Kernel & Cross-CPU):** Directed `APIC_VEC_IPI_TLB` shootdown verified across all online APs with exact ack counts and concurrent shootdown safety.

### 6.2 PR 1E-3b Verification
1. **Lock Torture (`test=smp_locks`):** Kernel threads on every online CPU increment shared counters under `SpinLock`, `spin_lock_irqsave`, and `Mutex`; exact totals + contention stats + lock rank violation detection.
2. **SMP Scheduler (`test=smp_sched`):** Spread across all online CPUs (`run_count > 0` on every CPU), forced migration, affinity narrowing/enforcement, cross-CPU sleep/wakeup, cross-CPU exit/reap, `0` leaks.
3. **Multi-CPU Usermode/ELF/FPU/Step0 Suites:** Existing `usermode`, `elf`, `fpu`, and `step0` suites pass on **both `-smp 1` and `-smp 4`**, asserting on `-smp 4` that user processes genuinely executed on `> 1` CPU (and `step0` shows `contentions > 0`, `0` corruption, responsive desktop).
4. **FPU Isolation Under Migration (`test=smp_fpu`):** User thread verifies x87/SSE/AVX register integrity across many forced cross-CPU migrations.
5. **TLB Shootdown Torture (`test=smp_tlb`):**
   - User thread on CPU 1 reads a mapped page in a tight loop while CPU 0 unmaps it -> faults and is killed within bounded time.
   - `munmap` + immediate frame reuse proves stale translation is gone on every CPU.
   - `RW -> RO` permission downgrade causes write fault on remote CPU.
   - Concurrent shootdowns from 2 CPUs complete with zero deadlock.
   - Kernel `vmm_unmap_mmio()` shootdown verified.
6. **NMI Storm (`test=smp_storm`):** Repeated HMP `nmi` during lock torture + shootdown tests with `0` nesting violations.
7. **Full Platform Matrix:** `-smp 1, 2, 4, 8` on `-machine pc` and `-machine q35`, BIOS and OVMF, plus mandatory `mode=x2APIC` on QEMU >= 9.0 (`ubuntu-latest` CI).
