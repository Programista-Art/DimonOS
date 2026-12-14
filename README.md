# DimonOS-64 — Native Bare-Metal x86_64 Multitasking OS

<p align="center">
  <img src="img/1.jpg" width="48%" />
  <img src="img/2.jpg" width="48%" />
</p>

DimonOS-64 has evolved from a virtual machine concept into a **fully native 64-bit bare-metal operating system**. It features a higher-half `x86_64` long-mode preemptive multitasking kernel, 4-level paging, a graphical window manager, position-independent `NAPP64` applications, and a persistent FAT16 filesystem.

### Key Features
- **Native x86_64 Higher-Half Kernel**: Boots via GRUB (**Multiboot2**) through a 32-bit-to-64-bit long-mode trampoline into higher-half `x86_64` long mode at `0xFFFFFFFF80000000` on bare-metal hardware or emulators (QEMU, VirtualBox).
- **Memory Management**: 4-level paging (`PML4` -> `PDPT` -> `PD` -> `PT`), physical frame allocator (PMM) built from the Multiboot2 memory map, unmapped 4 KiB guard pages below the kernel stack, IST stacks, and every thread stack, and a paged dynamic kernel heap (`kmalloc`/`kfree`).
- **64-bit Interrupts & Fault Handling**: 64-bit IDT (256 gates) with a 64-bit TSS and dedicated IST stacks for Double Fault (`#DF`, IST1) and NMI (IST2), plus COM1 and framebuffer panic register dumps for CPU exceptions (`0..31`).
- **TrueColor GUI**: 800x600 @ 32bpp Linear Framebuffer (LFB) mapped in higher-half MMIO space with double-buffering for tear-free rendering.
- **Preemptive Multitasking**: Hardware timer-driven (PIT 1000Hz) round-robin scheduler with SysV `x86_64` ABI context switching and clean thread exit/reaping.
- **Hardware Drivers**: PS/2 Keyboard & Mouse, CMOS RTC (Real Time Clock), PC Speaker audio, COM1 serial, and ATA PIO disk controller.
- **FAT16 Filesystem & 64-bit PIC Apps**: Full read/write support to persistent ATA disk images, plus loadable 64-bit position-independent `NAPP64` applications (such as `SNAKE.APP`).
- **Integrated Apps**: A retained desktop featuring 7 native C applications: Calculator, Notepad (UTF-8), File Explorer, Modern Paint, System Info, Snake, and Terminal CLI.

---

## Build & Run

### Dependencies (Debian / Linux Mint)

Install the required build and emulation packages:

```bash
sudo apt install gcc qemu-system-x86 grub-pc-bin xorriso mtools
```

> The kernel and `NAPP64` apps are built natively as 64-bit `x86_64` binaries (`gcc -m64`); `gcc-multilib` is no longer required.

### Compilation (Linux)

To build the native `x86_64` kernel, FAT16 disk image, and bootable GRUB Multiboot2 ISO:

```bash
make clean
make all
```

> **Warning:** `make clean` also deletes `dimon-disk.img`. Back up `dimon-disk.img` first if you have saved files on it that you want to keep.

This generates the main build artifacts:

* `dimon-mkiso` (Host FAT16 disk image builder)
* `dimon-kernel.elf` (Compiled 64-bit higher-half `x86_64` kernel)
* `dimon-disk.img` (Raw FAT16 data disk with 64-bit PIC `SNAKE.APP` and sample files)
* `dimon-baremetal.iso` (Bootable CD-ROM image with GRUB Multiboot2)

## Running in QEMU & VirtualBox

To boot the ISO in QEMU (read-only embedded FAT16 volume):

```bash
qemu-system-x86_64 -cdrom dimon-baremetal.iso -boot d -m 256M -serial stdio -vga std
```

To boot with persistent writable FAT16 storage attached (`dimon-disk.img`):

```bash
qemu-system-x86_64 -cdrom dimon-baremetal.iso -drive file=dimon-disk.img,format=raw,index=0,media=disk,file.locking=off -boot d -m 256M -serial stdio -vga std
```

Alternatively, you can use the Makefile aliases:

```bash
make qemu                  # Boot ISO in qemu-system-x86_64
make run-qemu-persistent   # Boot ISO + persistent dimon-disk.img in qemu-system-x86_64
```

*(If the mouse cursor is captured by the QEMU window after startup, release it using `Ctrl + Alt + G`.)*

> **VirtualBox note:** Because DimonOS-64 is a 64-bit `x86_64` long-mode kernel, you must configure a **64-bit** machine type in VirtualBox (for example, *Other / Other/Unknown (64-bit)*). A 32-bit VM configuration cannot boot the kernel.

### System Specifications

| Component | Specification |
| --- | --- |
| Platform | `x86_64` long mode, higher-half kernel (`0xFFFFFFFF80000000`), GRUB Multiboot2 |
| Memory | 4-level paging, Multiboot2 PMM, stack guard pages, dynamic paged kernel heap |
| Interrupts | 64-bit IDT (256 gates), 64-bit TSS with IST1 (`#DF`) and IST2 (`NMI`) |
| Video | Multiboot2 Linear Framebuffer 800x600 TrueColor @ 32bpp (ARGB8888) |
| Storage | FAT16 on ATA PIO (LBA28), 512B sectors |
| Input | PS/2 Keyboard (Set 1) and PS/2 Mouse |
| Audio | PC Speaker (PIT Channel 2) |
| Time | CMOS RTC + PIT (1000Hz Programmable Interval Timer) |
| Apps | 64-bit position-independent `NAPP64` binaries (`SNAKE.APP`) |

## Desktop Controls & Applications

* **Mouse & Keyboard**: Click `[ START ]`, top-bar shortcuts, and desktop icons. Drag title bars to move windows. Use `Alt+Tab` to switch windows.
* **Notepad**: Edits text files directly on the FAT16 disk. Supports `Ctrl+S` (Save), `F3` (Save As), `Ctrl+O` (Open), and `Ctrl+N` (New). Safe UTF-8 decoding and overwrite confirmation included.
* **File Explorer**: Browse the FAT16 disk, view file sizes, and open documents or run 64-bit `.APP` binaries.
* **Terminal CLI**: Run commands like `help`, `info`, `pwd`, `ls`, `ps`, `clear`, and `exit`.
* **System Info**: Real-time display of CPU, memory, threads, and hardware timer ticks.
* **Paint**: TrueColor canvas with multiple brush sizes, colors, and an eraser.
* **Snake**: Playable snake game with score tracking and collision detection.

## Testing & Verification

The system includes automated host-side FAT16 unit tests and headless `qemu-system-x86_64` regression tests (window manager, `#DE`/`#PF`/thread-exit/`NAPP64` kernel self-tests, and persistent ATA storage across reboot).

Because QEMU's Unix monitor socket has a path length limit, pass a short `REG_BUILD` path when running `make regression`:

```bash
make test                            # Runs host-side FAT16 unit tests
make regression REG_BUILD=/tmp/dr    # Runs unit tests + full QEMU regressions (WM, selftests, persistence)
make kill-qemu                       # Terminates any running qemu-system-x86_64 instances
```

## Dimon OS screenshots

<p align="center">
  <img src="img/1.jpg" width="49%" title="" />
  <img src="img/2.jpg" width="49%" title="" />
  <img src="img/3.jpg" width="49%" title="" />
  <img src="img/4.jpg" width="49%" title="" />
  <img src="img/5.jpg" width="49%" title="" />
  <img src="img/6.jpg" width="49%" title="" />

</p>

# ISO images can be downloaded from GitHub under "Releases" or from SourceForge.
## SourceForge https://sourceforge.net/projects/dimon-os/

## Community and Contact

The **Dimon OS** system is being actively and continuously developed by me! If you have any questions, ideas for new features, have found a bug, or simply want to talk about the project, I warmly invite you to join our community and follow my channels:

* 👾 **Discord:** [Join our server](https://discord.gg/aXuxvn7tzY)
* 📘 **Facebook:** [Visit the Fan Page](https://www.facebook.com/profile.php?id=61563368962907)
* 📺 **YouTube:** [Subscribe to the Channel](https://www.youtube.com/@programistaart)
* 💼 **LinkedIn:** [Let’s get in touch](https://www.linkedin.com/in/dymitr-wygowski-bb707216b/)

I am always happy to hear your feedback and suggestions regarding the further development of the system!

## License

This project is licensed under the MIT License. You are free to use, modify, and distribute the code.
