# Phase 1A Design Note: Memory Foundation

## Scope

Milestone 1A builds the physical and virtual memory foundation required for Phase 1 (multi-core user-mode processes with fault isolation):

1. **Multiboot2 relocatable kernel loading** — GRUB may place the kernel image at any valid physical address without relying on a hardcoded `0x100000` load base.
2. **PMM and HHDM above 4 GiB** — dynamic frame allocator and higher-half direct physical map covering all detected physical RAM (verified with QEMU `-m 6G`).
3. **Per-process address spaces** — creation, user-half page mapping/unmapping, `CR3` switching, and leak-free destruction with a shared kernel half (`PML4[256..511]`) and private user half (`PML4[0..255]`).

Out of scope for 1A: ring 3 / `syscall` (1B), ELF64 user loader (1C), FPU/XSAVE (1D), ACPI/APIC/SMP (1E), and user-space window manager (1F). Existing Phase 0 invariants (W^X, NX, non-writable HHDM alias of kernel `.text`/`.rodata`, guard pages, release ELF free of selftest symbols, zero warnings with `-Werror`, BIOS + OVMF boot) remain strictly enforced.

---

## 1. Multiboot2 Relocatable Kernel Loading

### Header & Linker Alignment

- `arch/x86/linker.ld` sets `KERNEL_LMA = 0x00200000` (2 MiB aligned) while keeping `KERNEL_VMA = 0xFFFFFFFF80000000`. All higher-half symbols live at `0xFFFFFFFF80200000..` (`-mcmodel=kernel`, within the top 2 GiB).
- `arch/x86/boot.S` adds Multiboot2 Header Tag 10 (`MULTIBOOT_HEADER_TAG_RELOCATABLE`, 24 bytes, 8-byte aligned, mandatory `flags = 0`):
  - `min_addr = 0x00200000` (2 MiB)
  - `max_addr = 0x7F000000` (~2 GiB − 16 MiB, guaranteed below 32-bit PCI MMIO and inside the 4 GiB boot identity map)
  - `align = 0x00200000` (2 MiB, matching 2 MiB boot page-table granularity)
  - `preference = 2` (`MULTIBOOT_LOAD_PREFERENCE_HIGH`, configurable via `MB2_RELOC_PREF`): GRUB places the kernel near the top of usable RAM `<= max_addr`. This both avoids low-memory UEFI/OVMF firmware reservations (`0x800000..0x900000`) automatically and exercises non-zero physical relocation on every BIOS, OVMF, and `-m 6G` boot.

Because both `KERNEL_LMA` and `align` are `2 MiB`, the runtime physical relocation offset:

```text
phys_delta = actual_load_base - KERNEL_LMA
```

is always non-negative and 2 MiB aligned.

### Position-Independent 32-bit Boot Trampoline (`arch/x86/boot.S`)

Multiboot2 enters `_start` in 32-bit flat protected mode with `EAX = 0x36D76289`, `EBX = mb2_info_phys`, and **`ESP` undefined**:

1. **Stack-free relocation discovery & validation:** Before touching `%esp`, `_start` walks the Multiboot2 info structure at `%ebx` using registers only, validating every `tag->size` against the end of the Multiboot2 structure (`tag->size >= 8 && tag->size <= remaining`, guarding against 32-bit address wraparound) to locate Tag 21 (`MULTIBOOT_TAG_TYPE_LOAD_BASE_ADDR`, `type = 21`, `size >= 12`).
2. **Relocated boot stack & EIP delta verification:** `%esp = boot_stack_top + tag21_delta` (bounded below 2 GiB before probing), then `call .Lget_eip; pop; sub $.Lget_eip` computes the exact hardware `EIP` delta. `_start` explicitly compares the Tag 21 delta against the runtime `EIP` delta: if the kernel was relocated (`eip_delta != 0`) and Tag 21 is absent, or if Tag 21 disagrees with `eip_delta`, the trampoline prints a fatal message directly to COM1 (`0x3F8`) and halts immediately.
3. **Relocated boot page tables:** All references to `boot_pml4`, `boot_pdpt_lo`, `boot_pd_lo`, `boot_pdpt_hi`, and `boot_pd_hi` add `phys_delta`:
   - `PML4[0]` identity-maps `0..4 GiB` via `2048 x 2 MiB` pages (`boot_pd_lo`) covering the relocated trampoline, boot page tables, boot stack, and Multiboot2 info.
   - `PML4[511]` / `PDPT_hi[510]` maps higher-half `0xFFFFFFFF80000000..0xFFFFFFFFBFFFFFFF` via `512 x 2 MiB` pages starting at physical `phys_delta` (with 64-bit carry into the upper 32 bits of each PDE). Thus higher-half VMA `0xFFFFFFFF80200000` maps to `phys_delta + 0x00200000 = actual_load_base`.
4. **Relocated GDT & long-mode jump:** A 6-byte GDTR pointing to `gdt64_low + phys_delta` is constructed on the boot stack and loaded with `lgdt (%esp)`. Entering 64-bit `long_mode_low` uses `pushl $0x08; pushl $(long_mode_low + phys_delta); lret` (avoiding link-time immediate far jumps).
5. **Higher-half handoff:** `long_mode_low` jumps to `long_mode_high` (higher-half VMA), reloads `gdt64_high_ptr(%rip)` and `kernel_stack_top(%rip)`, and stores `phys_delta` in higher-half global `g_kernel_phys_delta` (`uint64_t`) before calling `kernel_main()`.

### Kernel VA <-> PA Conversion

All kernel physical address calculations in `arch/x86/mm.c` use:

```c
kernel_va_to_pa(va) = ((uint64_t)(va) - KERNEL_VMA_BASE) + g_kernel_phys_delta
```

and physical kernel bounds:

```c
kstart = (uint64_t)(uintptr_t)_kernel_phys_start + g_kernel_phys_delta;
kend   = (uint64_t)(uintptr_t)_kernel_phys_end   + g_kernel_phys_delta;
```

This keeps PMM reservation, VMM higher-half `.text`/`.rodata`/`.data`/`.bss` mapping, HHDM non-writable code-alias splitting, and the COM1 permission summary accurate at any physical load address.

---

## 2. Dynamic PMM and HHDM Above 4 GiB

### Virtual Memory Layout

The existing higher-half layout already reserves an 8 TiB virtual window for HHDM (`PML4[272..287]`):

| Region | Base Virtual Address | Notes |
|---|---|---|
| User space | `0x0000000000001000` .. `0x00007FFFFFFFFFFF` | Private per process (`PML4[0..255]`, page 0 unmapped guard) |
| HHDM | `0xFFFF880000000000` .. `0xFFFF8FFFFFFFFFFF` | RAM-only direct map (types 1/3/4 only; 8 TiB capacity, WB, all NX, kernel `.text`/`.rodata` `R--`, non-RAM MMIO holes unmapped) |
| MMIO / LFB | `0xFFFF900000000000` .. `0xFFFF90001FFFFFFF` | Dedicated 512 MiB MMIO window via `vmm_map_mmio` (`PML4[288]`, UC or PAT WC, NX, never user, guard page per allocation; LFB mapped WC) |
| Thread stacks | `0xFFFFA00000000000` | Guarded 16 KiB stacks (`PML4[320]`) |
| Kernel heap | `0xFFFFB00000000000` | Up to 64 MiB paged RW+NX (`PML4[352]`) |
| NAPP64 | `0xFFFFC00000000000` | Dedicated W^X app region (`PML4[384]`) |
| Kernel image | `0xFFFFFFFF80200000`.. | Higher-half kernel (`PML4[511]`) |

### Dynamic PMM Bitmap Placement

- Replace the fixed 128 KiB `.bss` bitmap (which capped RAM at 4 GiB) with a dynamically placed bitmap supporting up to `PMM_MAX_SUPPORTED_PHYS = 64 GiB` (16,777,216 frames, max bitmap 2 MiB; for `-m 6G` with top physical address ~7 GiB, the bitmap is 224 KiB; for `-m 256M`, 8 KiB).
- During `pmm_init()`:
  1. Sort and merge adjacent/overlapping usable (`type == 1`) Multiboot2 regions, clamping to `PMM_MAX_SUPPORTED_PHYS`.
  2. Verify `[kstart..kend)` lies fully inside a merged usable range and conflicts with zero non-usable regions; otherwise panic with conflicting region type/range details.
  3. Compute `g_pmm_max_frame = align_down_4k(max_usable_end) / PAGE_SIZE` and `bmp_alloc_bytes = align_up_4k((g_pmm_max_frame + 7) / 8)`.
  4. Scan merged usable ranges below 4 GiB (skipping `[0..1 MiB)`, `[kstart..kend)`, `[mb_phys..mb_end)`, and any non-usable regions) to reserve a contiguous 4 KiB-aligned `g_pmm_bmp_phys`.
  5. Access the bitmap through `phys_to_virt(g_pmm_bmp_phys)`, which transparently transitions from the boot identity map (`offset = 0`) to HHDM (`offset = HHDM_VIRT_BASE`) when `vmm_init()` activates the final `CR3`.
  6. Mark merged usable ranges free, re-mark all non-usable regions used, and mark low 1 MiB, kernel image, Multiboot2 info, and the PMM bitmap itself used.
- Provide `pmm_alloc_frame_range(uint64_t min_phys, uint64_t max_phys)`:
  - `vmm_init()` uses `min_phys = 0x100000, max_phys = 0x100000000` for page tables allocated before `CR3` switches (ensuring every early table is accessible through the 4 GiB boot identity map).
  - `pmm_alloc_frame()` searches the full range `[0x100000, pmm_max_phys)` including RAM above 4 GiB, and tests can explicitly request frames `>= 4 GiB`.

### RAM-Only HHDM, PAT MSR, and Dedicated MMIO Policy (Finalized in Milestone 1E-1)

- **No non-RAM holes in HHDM:** `vmm_init()` maps only physical spans marked by the Multiboot2 memory map as **Usable RAM (`type == 1`)**, **ACPI Reclaimable (`type == 3`)**, or **ACPI NVS (`type == 4`)** (minus whole pages marked `type == 2` Reserved or `type == 5` Bad RAM). Aligned 2 MiB interior chunks use 2 MiB `RW+NX` WB pages; unaligned edges and kernel `.text`/`.rodata` frames use 4 KiB pages (with kernel `.text`/`.rodata` mapped `R--`, never writable). All non-RAM MMIO holes (VGA, PCI MMIO, LFB, LAPIC `0xFEE00000`, IOAPIC `0xFEC00000`, HPET `0xFED00000`) are left **unmapped** in HHDM, and `vmm_phys_to_hhdm()` returns `NULL` for unmapped physical addresses. This prevents WB/UC cache-attribute aliasing before APIC/HPET MMIO accesses.
- **Explicit `IA32_PAT` MSR (`0x277`) programming:** Before loading the final `CR3`, `vmm_init()` checks `CPUID.01H:EDX[16]` (`PAT`) and writes `MSR_IA32_PAT = 0x0000010100070406ULL`:
  - `PAT[0]` (`PAT=0, PCD=0, PWT=0`) = `0x06` (**WB** — all normal RAM)
  - `PAT[3]` (`PAT=0, PCD=1, PWT=1`) = `0x00` (**UC** — strongly uncacheable MMIO: LAPIC, IOAPIC, HPET)
  - `PAT[4]` (`PAT=1, PCD=0, PWT=0`) = `0x01` (**WC** — write-combining MMIO: Linear Framebuffer)
- **Dedicated MMIO window (`vmm_map_mmio`):** All MMIO mappings go through `vmm_map_mmio(uint64_t phys, size_t size, VmmCacheType cache_type)` inside `MMIO_VIRT_BASE = 0xFFFF900000000000` (`PML4[288]`, 512 MiB window, pre-allocated in `vmm_init()`). Every mapping is strictly `RW+NX` (never `PTE_USER`, never executable), applies `UC` (`PTE_PCD | PTE_PWT`) or `WC` (`PTE_PAT`, falling back to `UC` if `PAT` is unsupported), validates alignment/bounds/overflow (`size <= 64 MiB`), and places an unmapped 4 KiB guard page after each mapping. The Linear Framebuffer is mapped `WC` through `vmm_map_mmio()`.

---

## 3. Per-Process Address Spaces (`VmmAddressSpace`)

### Shared Kernel Half Invariant

Before any user address space is created, `vmm_init()` pre-allocates top-level PDPT entries in the master kernel PML4 for all kernel dynamic regions (`LFB_VIRT_BASE` `PML4[288]`, `KSTACK_VIRT_BASE` `PML4[320]`, `KHEAP_VIRT_BASE` `PML4[352]`, `NAPP_VIRT_BASE` `PML4[384]`), in addition to HHDM (`PML4[272..]`) and the higher-half kernel (`PML4[511]`).

Every call to `vmm_as_create()` copies `kernel_pml4[256..511]` into the new process PML4 and zeroes `pml4[0..255]`. Because top-level kernel PML4 slots are pre-populated, all future `KHEAP` growth, thread stack allocations, and `NAPP` mappings remain automatically visible in every process address space without PML4 synchronization.

> **Invariant — Frozen Kernel PML4 Slots:** No new kernel PML4 slot (`PML4[256..511]`) may be added after `vmm_init()` completes. Any new higher-half kernel virtual region introduced in later milestones (e.g., dedicated MMIO window in 1E) must either reside inside an already pre-allocated slot or have its top-level PDPT pre-allocated in `vmm_init()` before the first `vmm_as_create()` call.

### API & Validation Rules

```c
typedef struct {
    uint64_t pml4_phys;
    int      is_kernel;
} VmmAddressSpace;

VmmAddressSpace *vmm_kernel_as(void);
int      vmm_as_create(VmmAddressSpace *out_as);
int      vmm_as_destroy(VmmAddressSpace *as);
int      vmm_as_switch(const VmmAddressSpace *as);
uint64_t vmm_current_cr3(void);
int      vmm_as_map_user_page(VmmAddressSpace *as, uintptr_t virt, uint64_t phys, uint64_t flags);
int      vmm_as_unmap_user_page(VmmAddressSpace *as, uintptr_t virt, uint64_t *out_phys);
uint64_t vmm_as_query_pte(const VmmAddressSpace *as, uintptr_t virt);
```

Strict invariants enforced by every operation:

- **User VA range:** `USER_VA_MIN (0x1000) <= virt < USER_VA_MAX (0x0000800000000000)`. Page 0 (NULL guard), non-canonical addresses, and kernel addresses are rejected.
- **Alignment:** Both `virt` and `phys` must be 4 KiB aligned; `phys` must be non-zero and fit in `PTE_ADDR_MASK`.
- **Strict W^X:** `vmm_as_map_user_page()` **rejects** any mapping with `PTE_WRITABLE` set and `PTE_NX` clear (never silently coerces). Forbidden flags such as `PTE_PS` or unknown bits are rejected.
- **No silent overwrite:** Attempting to map an already-mapped user VA returns an error instead of leaking the old physical frame.
- **User bit:** Intermediate user tables (`PML4`/`PDPT`/`PD` entries in `[0..255]`) carry `PTE_PRESENT | PTE_WRITABLE | PTE_USER`; leaf PTEs carry `PTE_PRESENT | PTE_USER` plus validated permissions.
- **Frame ownership (`PTE_OWNED`, bit 9):** `vmm_as_map_user_page()` accepts `PTE_OWNED` (`1ULL << 9`, OS-available PTE bit 9) for private frames owned by the address space. Shared memory, framebuffer, or borrowed MMIO frames omit `PTE_OWNED`.
- **Safe destruction:** `vmm_as_destroy()` rejects `NULL`, the master kernel address space (`is_kernel == 1`), and any address space currently loaded in `CR3`. It recursively walks only `PML4[0..255]`, freeing only mapped user leaf frames with `PTE_OWNED` set (preventing double-free of shared/MMIO frames) and freeing every user `PT`/`PD`/`PDPT` frame plus the `PML4` frame itself — guaranteeing zero frame leaks and leaving `PML4[256..511]` untouched.

---

## 4. Test & Verification Plan

All tests are gated behind `DIMON_SELFTEST` in the kernel (keeping release `dimon-kernel.elf` free of selftest symbols) and wired into `make regression` and GitHub Actions CI:

1. **Relocatable kernel verification (BIOS + OVMF):**
   - Assert COM1 reports `load_base_addr` from Multiboot2 Tag 21 with non-zero `phys_delta` (`actual_load_base != KERNEL_LMA`), `PMM` verifies `[kstart..kend)`, and `HHDM(ktext)` / `HHDM(krodata)` at the relocated physical address are mapped `R--`.
2. **Above-4 GiB PMM + HHDM test (`qemu-system-x86_64 -m 6G`):**
   - Dedicated regression test booting with `-m 6G` and `test=highmem`.
   - Verifies PMM detects total usable RAM `> 5 GiB` (`pmm_max_phys() > 4 GiB`) and `vmm_hhdm_size() > 4 GiB`.
   - Allocates multiple physical frames strictly `>= 0x100000000` (4 GiB), verifies their HHDM PTEs are `RW-` (`P=1 W=1 NX=1`), writes and verifies distinct 64-bit patterns via `HHDM_VIRT_BASE + pa`, frees all frames, and asserts exact free-frame restoration.
3. **Per-process address space positive & negative tests (`test=vmm_as`):**
   - **Positive:** Create `asA` and `asB`; map the same user VA (`0x0000000040000000`) to distinct physical frames (`RW+NX`) and a second user VA (`0x0000000040001000`) as `R-X`; switch `CR3` between `asA`, `asB`, and kernel; verify isolated reads/writes at `0x40000000` (writing in `asA` does not affect `asB`), shared kernel half remains active, unmapping works, and destroying both `asA` and `asB` restores `pmm_free_frames()` to the exact pre-test count (0 leaked frames).
   - **Negative:** Verify `vmm_as_map_user_page()` rejects: (a) NULL page `va = 0`, (b) kernel VA `0xFFFFFFFF80200000`, (c) non-canonical VA `0x0000800000000000`, (d) unaligned VA `0x40000001`, (e) RWX flags (`PTE_WRITABLE` without `PTE_NX`), (f) double-mapping an already-mapped VA, (g) mapping into the master kernel AS; and verify `vmm_as_destroy()` rejects destroying the kernel AS and destroying the currently active `CR3`!
4. **Regression non-weakening:** All existing Phase 0 checks (`fs_unit_test`, `mknapp_test` + `BIGCODE.APP`, `qemu_regression`, `qemu_selftest` including release `nm`/cmdline check, `div0`/`pf`/`wx_write`/`wx_exec`/`thread_exit`/`napp`, `qemu_persistent_regression`, and `qemu_uefi_test`) continue to pass unchanged.
