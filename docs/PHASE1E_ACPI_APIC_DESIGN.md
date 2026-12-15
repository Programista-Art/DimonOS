# Dimon OS Phase 1E-1 Design Note — ACPI Tables, MMIO Policy, LAPIC, and IOAPIC (Boot CPU)

- **Status:** Active design for Milestone 1E, Part 1 (`PR 1E-1`: BSP only, no AP bringup yet)
- **Depends on:** Milestone 1A (`docs/PHASE1A_MEMORY_DESIGN.md`), Milestone 1B (`docs/PHASE1B_USERMODE_DESIGN.md`), Milestone 1C (`docs/PHASE1C_ELF_LOADER_DESIGN.md`), Milestone 1D (`docs/PHASE1D_FPU_DESIGN.md`)
- **Scope:**
  - **Step 0 (1D review fixes):** Move `fs_lock` into the `dimonfs` layer so every filesystem and ATA flush operation from every thread is serialized; harden `arch_random_u64()` to reject `0` and `0xFFFFFFFFFFFFFFFF` from `RDSEED`/`RDRAND` (AMD erratum) with automatic fallback to the logged weak PRNG.
  - **MMIO policy & PAT:** Restrict HHDM strictly to RAM (usable, ACPI reclaimable, ACPI NVS), program `IA32_PAT` explicitly, introduce `vmm_map_mmio(phys, size, cache_type)` in a dedicated kernel MMIO window (`UC` and `WC`, `NX`, never `USER`), and map the LFB as `WC` through it.
  - **ACPI discovery & validation:** Parse Multiboot2 tags 15 (ACPI 2.0+ RSDP, preferred) and 14 (ACPI 1.0 RSDP), XSDT/RSDT, MADT, and optional HPET with strict hostile bounds/checksum/overlap validation and zero AML interpretation.
  - **LAPIC + IOAPIC + calibrated LAPIC timer (BSP only):** Initialize LAPIC (xAPIC MMIO `UC`, or x2APIC MSR when CPUID reports it), route ISA IRQs through IOAPIC honoring MADT overrides, mask both 8259 PICs completely (retaining PIC only as fallback when no MADT exists), and switch the 1000 Hz scheduler tick to a calibrated LAPIC timer (calibrated against HPET or PIT channel 2).
- **Out of scope for PR 1E-1:** Application processor bringup, per-CPU `GS_BASE` structs, paranoid IST `swapgs` (`PR 1E-2`), SMP spinlocks, multi-core scheduling, and TLB shootdown (`PR 1E-3`).

---

## 1. Step 0 — Milestone 1D Review Fixes

### 1.1 Filesystem Serialization in `dimonfs` (`dimonfs_lock` / `dimonfs_unlock`)

Previously, `fs_lock()` lived in `arch/x86/kernel.c` and only wrapped `process_spawn_elf_fs_internal()`. Desktop operations (`desktop.c` note saves, terminal `mkdir`/`rm`/`cat`, file explorer listings, NAPP64 loads) and `dimonfs_sync()` ATA write-backs bypassed it, creating a race against both the shared in-memory FAT16 image and the global `g_dirty[]` bitmap (which `mount_fs()` cleared on entry).

**Design:**
- Every public entry point in `dimonfs.c` (`dimonfs_stat`, `dimonfs_list`, `dimonfs_read`, `dimonfs_write`, `dimonfs_mkdir`, `dimonfs_remove`, `dimonfs_rename`, `dimonfs_copy`, `dimonfs_sync`) becomes a thin locked wrapper calling internal `*_locked()` helpers.
- Internal cross-calls (`dimonfs_write_locked` → `dimonfs_sync_locked`, `dimonfs_copy_locked` → `dimonfs_read_locked` + `dimonfs_write_locked`, etc.) never re-acquire the lock, eliminating self-deadlock.
- Under `-DBAREMETAL`, `dimonfs_lock()` / `dimonfs_unlock()` are provided by `arch/x86/kernel.c` using the interrupt-enabled yield-mutex `g_fs_lock` (to be upgraded to an SMP sleeping mutex in `PR 1E-3`). Under host builds (`dimon-mkiso`), they compile to no-ops.
- All `dimonfs_*` callers run with interrupts enabled (`IF=1`); `selftest_elf` Phase 3 no longer holds `irq_save()` around `dimonfs_stat`/`dimonfs_read`.
- Lock acquisition and contention counters are exposed for verification in the concurrent desktop-write + Ring 3 ELF-spawn regression test (`test=step0` / `tests/qemu_apic_test.py`).

### 1.2 Hardware RNG Erratum Mitigation (`arch_random_u64`)

Known AMD errata can cause `RDRAND`/`RDSEED` to return `0` or `0xFFFFFFFFFFFFFFFF` with `CF=1`.

**Design:**
- Extract the core retry/validation/fallback logic into `arch_random_u64_with_ops(rdseed_fn, rdrand_fn)`.
- Every hardware read requires BOTH `CF=1` AND `val != 0ULL && val != ~0ULL`.
- Up to 16 attempts are made on `RDSEED` (if present), then up to 16 attempts on `RDRAND` (if present).
- If hardware sources fail all retries, log a rate-limited one-time warning (`[WARN] Hardware RNG (RDSEED/RDRAND) failed or returned invalid value; falling back to weak TSC-mixed PRNG`) and fall back to the SplitMix64 TSC-mixed weak PRNG.
- Under `DIMON_SELFTEST`, a dedicated selftest injects fake `RDSEED`/`RDRAND` providers returning `0`, `0xFFFFFFFFFFFFFFFF`, transient failures followed by a valid value, and total failure, asserting exact rejection and fallback behavior.

---

## 2. MMIO Policy, PAT MSR, and RAM-Only HHDM

Full details are also documented in `docs/PHASE1A_MEMORY_DESIGN.md`.

### 2.1 Explicit `IA32_PAT` MSR (`0x277`)

During `vmm_init()` (before loading the new `CR3`), check `CPUID.01H:EDX[16]` (`PAT`) and explicitly program `MSR_IA32_PAT = 0x0000010100070406ULL`:

| PAT Index | `PAT` (bit 7) | `PCD` (bit 4) | `PWT` (bit 3) | Memory Type | Usage |
|---|---|---|---|---|---|
| 0 | 0 | 0 | 0 | `WB` (`0x06`) | Normal RAM (kernel, HHDM, heap, stacks, user) |
| 1 | 0 | 0 | 1 | `WT` (`0x04`) | Legacy write-through |
| 2 | 0 | 1 | 0 | `UC-` (`0x07`) | Overridable uncached |
| 3 | 0 | 1 | 1 | `UC` (`0x00`) | Strongly Uncacheable MMIO (LAPIC, IOAPIC, HPET) |
| 4 | 1 | 0 | 0 | `WC` (`0x01`) | Write-Combining MMIO (Linear Framebuffer LFB) |
| 5 | 1 | 0 | 1 | `WC` (`0x01`) | Write-Combining |
| 6 | 1 | 1 | 0 | `UC` (`0x00`) | Strongly Uncacheable |
| 7 | 1 | 1 | 1 | `UC` (`0x00`) | Strongly Uncacheable |

If `CPUID` lacks `PAT`, `VMM_CACHE_WC` safely degrades to `PTE_PCD | PTE_PWT` (`UC`).

### 2.2 RAM-Only HHDM

`vmm_init()` no longer maps a blind contiguous `[0, hhdm_end)` span. Instead:
- Collect all Multiboot2 memory map entries of types **1 (Usable RAM)**, **3 (ACPI Reclaimable)**, and **4 (ACPI NVS)**.
- Page-align, sort, merge overlapping/adjacent spans, and subtract any whole 4 KiB pages explicitly marked **type 2 (Reserved)** or **type 5 (Bad RAM)** (preserving kernel frames).
- Map ONLY these verified RAM spans into `HHDM_VIRT_BASE` (`0xFFFF880000000000`) using 2 MiB `RW+NX` pages for aligned interior spans and 4 KiB pages at unaligned edges or overlapping kernel `.text`/`.rodata` (still mapped `R--` `P=1 W=0 NX=1`).
- Non-RAM holes (VGA `0xA0000..0xFFFFF`, 32-bit PCI MMIO hole `0xC0000000..0xFFFFFFFF`, LFB `0xFD000000`, IOAPIC `0xFEC00000`, HPET `0xFED00000`, LAPIC `0xFEE00000`) remain **unmapped in HHDM** (`vmm_phys_to_hhdm()` returns `NULL` for any address outside mapped HHDM RAM spans), eliminating WB/UC memory-type aliasing.

### 2.3 Dedicated MMIO Window (`vmm_map_mmio`)

```c
typedef enum {
    VMM_CACHE_UC = 0, /* PAT[3]: PTE_PCD | PTE_PWT */
    VMM_CACHE_WC = 1  /* PAT[4]: PTE_PAT           */
} VmmCacheType;

void *vmm_map_mmio(uint64_t phys, size_t size, VmmCacheType cache_type);
```

- Allocates virtual ranges inside `MMIO_VIRT_BASE = 0xFFFF900000000000` (`PML4[288]`, pre-allocated in `vmm_init()` per the Frozen Kernel PML4 Slots invariant), bounded to `MMIO_VIRT_SIZE = 512 MiB`.
- Every mapping uses 4 KiB pages with `PTE_PRESENT | PTE_WRITABLE | PTE_NX` plus the chosen cache bits — **never `PTE_USER`**, **never executable** — and leaves an unmapped 4 KiB guard page after each mapping.
- Validates `size > 0`, `size <= 64 MiB`, no `phys + size` overflow, canonical physical address (`<= PTE_ADDR_MASK`), and valid `cache_type`.
- `vmm_init()` maps the Linear Framebuffer through `vmm_map_mmio(lfb_phys, lfb_size, VMM_CACHE_WC)`.

---

## 3. ACPI Discovery & Hostile Table Validation (`arch/x86/acpi.c`)

- **No AML interpreter** (only static SDT tables: RSDP, XSDT/RSDT, MADT, optional HPET).
- **RSDP discovery:** `parse_multiboot()` copies Multiboot2 Tag 15 (ACPI 2.0+ new RSDP) and Tag 14 (ACPI 1.0 old RSDP). `acpi_init()` validates Tag 15 first and falls back to Tag 14 if Tag 15 is absent or invalid.
- **RSDP validation (`acpi_validate_rsdp`):**
  - Check signature `"RSD PTR "`, available buffer `>= 20`, 20-byte checksum `== 0`.
  - Revision `0`: require non-zero 32-bit `rsdt_addr`.
  - Revision `>= 2`: require available buffer `>= 36`, `36 <= length <= min(avail, 4096)`, extended checksum over `length` bytes `== 0`, and non-zero `xsdt_addr` (preferred) or `rsdt_addr`.
  - Revision `1`: rejected as invalid.
- **Bounded table mapping:** Every physical table pointer is checked for non-zero/canonical bounds (`<= PTE_ADDR_MASK`), mapped first for its 36-byte `AcpiSdtHeader` (via HHDM if inside mapped RAM, else via `vmm_map_mmio(UC)`), checked for `36 <= hdr.length <= 256 KiB` and no `phys + length` wraparound, then mapped for its full bounded `[phys, phys + hdr.length)` window and verified for 8-bit checksum `== 0`.
- **XSDT / RSDT validation (`acpi_parse_root_sdt`):**
  - Validate signature (`"XSDT"` / `"RSDT"`), length bounds, checksum, exact multiple of entry size (`8` or `4` bytes), cap at `128` entries, and reject overlapping physical ranges among referenced child tables.
- **MADT (`"APIC"`) validation (`acpi_parse_madt`):**
  - Validate signature `"APIC"`, `length >= 44`, `length <= buf_len`, checksum `== 0`.
  - Parse variable-length records starting at offset 44: require `rec_len >= 2` and `rec_len <= remaining` (rejects zero-length loops and truncated records).
  - Strictly validate exact record lengths for Type 0 (LAPIC, `8 B`), Type 1 (IOAPIC, `12 B`, non-zero MMIO base, no duplicate MMIO / overlapping GSI base), Type 2 (ISO, `10 B`, bus == 0 ISA, source `0..15`, non-reserved polarity/trigger, no conflicting duplicate overrides), Type 3 (IOAPIC NMI, `8 B`), Type 4 (LAPIC NMI, `6 B`, `lint <= 1`), Type 5 (LAPIC 64-bit address override, `12 B`, 4 KiB aligned), Type 9 (x2APIC, `16 B`), and Type 10 (x2APIC NMI, `12 B`, `lint <= 1`). Unknown future record types are skipped safely by `rec_len`.
- **HPET (`"HPET"`) validation (`acpi_parse_hpet`):** Optional; verifies signature `"HPET"`, `length >= 56`, checksum `== 0`, System Memory GAS (`space_id == 0`), and non-zero 64-bit base address. Malformed/absent HPET cleanly falls back to PIT calibration.

---

## 4. LAPIC, IOAPIC, PIC Masking, and Calibrated Timer (`arch/x86/apic.c`)

### 4.1 Interrupt Vector Layout

| Vector | Source | Handler / EOI |
|---|---|---|
| `0x00..0x1F` | CPU Exceptions | `exception_c_handler` (no EOI) |
| `0x20` | ISA IRQ 0 (PIT) | PIC fallback only (`outb(0x20, 0x20)`); masked in IOAPIC |
| `0x21` | ISA IRQ 1 (PS/2 Keyboard) | `irq1_c_handler` -> `irq_eoi(1)` |
| `0x2C` | ISA IRQ 12 (PS/2 Mouse) | `irq12_c_handler` -> `irq_eoi(12)` |
| `0x2E` | ISA IRQ 14 (Primary ATA IDE) | `irq14_c_handler` -> `irq_eoi(14)` |
| `0x2F` | ISA IRQ 15 (Secondary ATA IDE) | `irq15_c_handler` -> `irq_eoi(15)` |
| `0x30` | LAPIC Periodic Timer (1000 Hz) | `lapic_timer_c_handler` -> `lapic_eoi()` + `thread_tick()` |
| `0xFF` | LAPIC Spurious Interrupt | `lapic_spurious_c_handler` (**never sends EOI**) |

### 4.2 8259 PIC Masking & Fallback

- `pic_remap()` always remaps Master/Slave 8259 to `0x20..0x2F` first.
- When ACPI MADT is valid and LAPIC+IOAPIC initialize: both 8259 PICs are completely masked (`outb(0x21, 0xFF); outb(0xA1, 0xFF);`).
- Only if no valid MADT exists (or CPU lacks APIC) does the kernel fall back to the legacy 8259 PIC + PIT 1000 Hz tick path.

### 4.3 LAPIC (xAPIC MMIO & x2APIC MSR)

- Check `CPUID.01H:EDX[9]` (`APIC`) and `CPUID.01H:ECX[21]` (`x2APIC`).
- Ensure `IA32_APIC_BASE` (`0x1B`) has Global Enable (`bit 11`).
- If `x2APIC` is reported by CPUID: set `IA32_APIC_BASE[10]` (`EXTD`) after `EN=1` and access LAPIC registers via `rdmsr`/`wrmsr` (`0x800 + (reg >> 4)`), avoiding `DFR`/`LDR` writes and reading full 32-bit ID from MSR `0x802` and writing `0` to MSR `0x80B` for EOI.
- Otherwise (xAPIC MMIO): map `acpi.lapic_phys` via `vmm_map_mmio(lapic_phys, PAGE_SIZE, VMM_CACHE_UC)`.
- Program Spurious Vector Register (`0x0F0`) = `0x1FF` (software enable + vector `0xFF`), clear `ESR`, set `TPR = 0`, mask `LVT_LINT0`/`LVT_LINT1` (and any Perf/Thermal/Error LVTs within `max_lvt`), then unmask and configure any LINT0/LINT1 NMI entries matching the BSP from MADT Type 4 / Type 10.

### 4.4 IOAPIC ISA Routing

- Map each MADT IOAPIC base via `vmm_map_mmio(mmio_addr, PAGE_SIZE, VMM_CACHE_UC)`, query `max_redir = ((IOAPICVER >> 16) & 0xFF) + 1`, and mask all pins initially.
- Route ISA IRQs **1 (Keyboard)**, **12 (Mouse)**, **14 (Primary ATA)**, and **15 (Secondary ATA)** to vectors `0x21`, `0x2C`, `0x2E`, `0x2F` targeting the BSP APIC ID, applying MADT Interrupt Source Override GSI, polarity, and trigger mode flags.
- After `ata_detect()` detects a primary IDE drive in APIC mode, clear `ATA_CTL_nIEN` so ATA commands deliver IRQ 14 through the IOAPIC to `irq14_c_handler` (which acknowledges the status register, increments `g_ata_irq_count`, and issues `lapic_eoi()`).

### 4.5 LAPIC Timer Calibration

- **Preferred (HPET present):** Map HPET MMIO as `UC`, validate `period_fs` (`0 < period_fs <= 10^8` fs), enable `HPET_GCFG.ENABLE_CNF` (keeping `LEG_RT_CNF = 0`), verify main counter advances, and measure LAPIC timer countdown (divider `/16`) over a 10 ms HPET window.
- **Fallback (PIT Channel 2):** If HPET is absent or non-advancing, measure LAPIC timer countdown (divider `/16`) over a 10 ms PIT Channel 2 (`0x42`/`0x43`/`0x61`, count `11932`, speaker data bit clear) one-shot window with interrupts disabled.
- Arm periodic 1000 Hz LAPIC timer (`LVT_TIMER = 0x30 | (1 << 17)`, `DCR = 0x3`, `ICR = ticks_per_ms`). PIT IRQ 0 remains masked; PIT Channel 2 stays available for PC speaker tones.

---

## 5. Verification Plan (`tests/qemu_apic_test.py`)

1. **Step 0 selftest (`test=step0` with writable ATA disk):**
   - `arch_random_u64` fake hardware RNG test: rejects `0` and `0xFFFFFFFFFFFFFFFF`, retries, and falls back to logged weak PRNG.
   - Concurrent `dimonfs` race stress test: desktop thread performs repeated `mkdir`/`write`/`stat`/`list`/`read`/`remove`/`sync` (including ATA write-back) while Ring 3 user processes repeatedly spawn `/BIN/WORKERA.ELF` — verifies zero data corruption, `dimonfs_lock` acquisitions, and zero frame/budget leaks.
2. **Hostile ACPI parser & MMIO/PAT selftest (`test=acpi_apic`):**
   - Verifies PAT MSR value, LFB `WC` PTE (`PAT=1`), MMIO hole (`0xFEE00000`) unmapped in HHDM (`vmm_phys_to_hhdm(0xFEE00000) == NULL`), `vmm_map_mmio` rejects `size=0`, `>64 MiB`, overflow, bad cache type, and leaves guard page unmapped.
   - Feeds crafted hostile tables directly into `acpi_validate_rsdp`, `acpi_parse_root_sdt`, `acpi_parse_madt`, and `acpi_parse_hpet`: bad RSDP signature, bad RSDP checksum, bad ACPI 2.0 extended checksum, invalid revision `1`, truncated RSDP length, XSDT trailing bytes, XSDT overlapping child tables, MADT bad checksum, MADT length overflow (`hdr.length > buf_len`), MADT zero-length entry, MADT truncated entry, MADT bad IOAPIC addr `0`, MADT invalid ISO bus/flags, MADT invalid LINT `>= 2`, MADT valid x2APIC Type 9/10 parsing, and truncated HPET.
   - Verifies x2APIC MSR offset mapping and live LAPIC timer tick progression (`g_lapic_timer_ticks > 0`) with 8259 PICs masked (`0xFF`/`0xFF`).
3. **Multi-machine & firmware matrix (`tests/qemu_apic_test.py`):**
   - `-machine pc` (BIOS) without `+x2apic` and with `+x2apic`, verifying keyboard (`sendkey`), mouse (`mouse_move` + `mouse_button`), ATA persistence (write/reboot/readback + IOAPIC IRQ 14 delivered), and LAPIC timer scheduler ticks.
   - `-machine q35` (BIOS) with `-device isa-ide` (ATA persistence + keyboard + mouse + LAPIC timer + IOAPIC) without `+x2apic` and with `+x2apic`.
   - `-machine pc` (OVMF UEFI) and `-machine q35` (OVMF UEFI), verifying ACPI 2.0 XSDT/MADT/HPET, LAPIC timer, IOAPIC keyboard/mouse, and clean ACPI shutdown.
   - `-machine pc,hpet=off` (BIOS), verifying PIT Channel 2 LAPIC timer calibration fallback.
   - Note on `+x2apic` under QEMU TCG: QEMU 8.2 TCG does not emulate `CPUID.01H:ECX.x2apic` and strips the flag with a warning; the test runs `-cpu qemu64,+smep,+smap,+x2apic` and verifies x2APIC activation when exposed by the CPU/emulator, or clean xAPIC MMIO operation when TCG strips the bit.
