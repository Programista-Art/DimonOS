# Booting Dimon OS (x86_64)

Dimon OS is an `x86_64` long-mode higher-half kernel booted via GRUB and Multiboot2. It requires a 64-bit x86 virtual machine with NX/XD (`CPUID 0x80000001` EDX bit 20) enabled.

Build the bootable ISO first:

```bash
make all
```

This produces `dimon-baremetal.iso` (GRUB Multiboot2 ISO) and `dimon-disk.img` (1 MiB FAT16 disk image with `SNAKE.APP`). Note that `make clean` removes `dimon-disk.img`; back it up before cleaning if you have saved files on it.

---

## 1. QEMU (Legacy BIOS) — Supported and Verified

Required packages on Debian / Ubuntu / Linux Mint:

```bash
sudo apt install gcc qemu-system-x86 grub-pc-bin xorriso mtools
```

### Live ISO (read-only embedded volume)

```bash
qemu-system-x86_64 -cdrom dimon-baremetal.iso -boot d -m 256M -serial stdio -vga std
```

Or via Make:

```bash
make qemu
```

### ISO + Persistent Writable FAT16 Disk

```bash
qemu-system-x86_64 -cdrom dimon-baremetal.iso \
  -drive file=dimon-disk.img,format=raw,index=0,media=disk,file.locking=off \
  -boot d -m 256M -serial stdio -vga std
```

Or via Make:

```bash
make run-qemu-persistent
```

### Headless Serial-Only Smoke Check

```bash
qemu-system-x86_64 -cdrom dimon-baremetal.iso -boot d -m 256M -vga std \
  -display none -monitor none -serial stdio -no-reboot
```

### Expected COM1 Serial Output (BIOS)

On a successful BIOS boot, COM1 prints the long-mode verification, Multiboot2 memory map and LFB detection, PMM/VMM initialization, hardware PTE mapping permissions summary, and reaches the desktop:

```text
=======================================================
  DimonOS-64 Native Bare-Metal Kernel (x86_64 Higher-Half)
=======================================================
Starting DimonOS-64 native desktop...
[DimonOS] kernel_main VMA=0xFFFFFFFF8010E510
[DimonOS] Long mode trampoline verified: EFER=0xD00 (LMA=1, NXE=1)
[DimonOS] Multiboot2 info at 0x101188 (total_size=1984 B)
[DimonOS] Bootloader: GRUB 2.12-1ubuntu7.3
[DimonOS] Multiboot2 mmap: 2 usable RAM regions (~255 MB)
[DimonOS] Basic memory: lower=639 KB, upper=260992 KB (total ~255 MB)
[DimonOS] Detected LFB via Multiboot2 FB: base=0xFD000000 pitch=3200 res=800x600 bpp=32 type=1
[PMM] Kernel phys [0x100000..0x92B000) verified in usable RAM (8364 KB).
[PMM] Frame allocator online: 63157 / 65407 frames free (~246 MB available).
[VMM] 4-level paging + W^X active (CR3=0x92B000, PML4[0] unmapped, 3 guard pages unmapped).
...
[DimonOS] Starting native C desktop (no vm_step)...
```

---

## 2. QEMU (UEFI with OVMF) — Currently Unsupported (Observed Failure)

Required packages on Debian / Ubuntu / Linux Mint to build a hybrid UEFI ISO and test with OVMF:

```bash
sudo apt install ovmf grub-efi-amd64-bin
```

When `grub-efi-amd64-bin` is installed, `grub-mkrescue` produces a hybrid BIOS + UEFI ISO containing both El Torito boot images:

- Image 1 (BIOS): `/boot/grub/i386-pc/eltorito.img`
- Image 2 (UEFI): `/efi.img`

### Tested OVMF Command

```bash
cp /usr/share/OVMF/OVMF_VARS_4M.fd /tmp/ovmf_vars.fd
qemu-system-x86_64 \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=/tmp/ovmf_vars.fd \
  -cdrom dimon-baremetal.iso -boot d -m 256M -vga std -serial stdio -no-reboot
```

### Exact Observed Result

UEFI boot **fails during PMM initialization**. OVMF boots GRUB EFI from `/efi.img`, GRUB loads `/boot/dimon-kernel.elf` via Multiboot2, sets up the GOP framebuffer (`800x600x32` at `0x80000000`), enters 64-bit long mode with `EFER.NXE=1`, and reaches `kernel_main`, where `pmm_init()` halts the kernel:

```text
BdsDxe: loading Boot0001 "UEFI QEMU DVD-ROM QM00003 " from PciRoot(0x0)/Pci(0x1,0x1)/Ata(Secondary,Master,0x0)
BdsDxe: starting Boot0001 "UEFI QEMU DVD-ROM QM00003 " from PciRoot(0x0)/Pci(0x1,0x1)/Ata(Secondary,Master,0x0)
error: file `/boot/grub/x86_64-efi/vbe.mod' not found.
error: file `/boot/grub/x86_64-efi/vga.mod' not found.

=======================================================
  DimonOS-64 Native Bare-Metal Kernel (x86_64 Higher-Half)
=======================================================
Starting DimonOS-64 native desktop...
[DimonOS] kernel_main VMA=0xFFFFFFFF8010E510
[DimonOS] Long mode trampoline verified: EFER=0xD00 (LMA=1, NXE=1)
[DimonOS] Multiboot2 info at 0x7000 (total_size=7920 B)
[DimonOS] Bootloader: GRUB 2.12-1ubuntu7.3
[DimonOS] Multiboot2 mmap: 7 usable RAM regions (~249 MB)
[DimonOS] Basic memory: lower=640 KB, upper=7168 KB (total ~8 MB)
[DimonOS] Detected LFB via Multiboot2 FB: base=0x80000000 pitch=3200 res=800x600 bpp=32 type=1
[PMM] FATAL: kernel physical [0x100000..0x92B000) not inside usable Multiboot2 RAM!
```

### Failure Breakdown

1. **Non-fatal GRUB EFI warnings:** `arch/x86/grub.cfg` runs `insmod vbe` and `insmod vga`, which are BIOS-only modules not present in `/boot/grub/x86_64-efi/` (GRUB still continues using `all_video` / GOP).
2. **Fatal PMM check:** Under OVMF, the UEFI memory map reports a reserved/non-available region inside low memory near `0x800000` (notice `upper=7168 KB`), splitting the low-RAM Multiboot2 `AVAILABLE` region below `0x92B000`. Because the kernel's static physical span `[0x100000..0x92B000)` (~8.2 MiB, including the embedded 1 MiB disk image and static kernel BSS) crosses that boundary, `pmm_init()` rejects the memory map and halts.

Use **Legacy BIOS** mode until UEFI memory-map / kernel placement support is added in a future phase.

---

## 3. VirtualBox (Legacy BIOS, 64-bit Machine Type)

Dimon OS requires a **64-bit** VirtualBox guest profile with Legacy BIOS (do **not** enable EFI).

### Recommended VM Configuration

1. **Name and Operating System:**
   - **Type:** `Other`
   - **Version:** `Other/Unknown (64-bit)` (required — a 32-bit machine type will fail the long-mode CPUID check).
2. **System -> Motherboard:**
   - **Base Memory:** `256 MB` (or higher).
   - **Boot Order:** `Optical` enabled (first).
   - **Extended Features:** Leave **Enable EFI (special OSes only)** **unchecked** (Legacy BIOS).
   - **Pointing Device:** `PS/2 Mouse`.
3. **System -> Processor:**
   - **Processors:** `1`
   - **Extended Features:** Enable **PAE/NX** (required for `EFER.NXE`).
4. **Display -> Screen:**
   - **Video Memory:** `16 MB` (or higher).
   - **Graphics Controller:** `VBoxVGA` or `VMSVGA` (with VBE 800x600x32 support).
5. **Storage:**
   - Under **Controller: IDE**, attach `dimon-baremetal.iso` as the optical drive.
   - *(Optional, for persistent storage)* Convert `dimon-disk.img` to a VirtualBox disk image and attach it as **IDE Primary Master**:
     ```bash
     VBoxManage convertfromraw dimon-disk.img dimon-disk.vdi --format VDI
     ```
6. **Serial Ports (optional, for kernel logs):**
   - Enable **Port 1** (`COM1`, IRQ 4, I/O `0x3F8`) as **Raw File** to capture the kernel's COM1 boot and mapping log.
