# DimonOS native bare-metal build
CC      = gcc
CFLAGS  = -std=c11 -Wall -Wextra -Werror -O2
BM_CC   = gcc -m64
BM_CFLAGS = -std=c11 -Wall -Wextra -Werror -Wframe-larger-than=1024 -O2 -march=x86-64 -ffreestanding -nostdlib -fno-builtin -fno-tree-loop-distribute-patterns -DBAREMETAL -mno-red-zone -mcmodel=kernel -mgeneral-regs-only -mno-mmx -mno-sse -mno-sse2 -mno-avx -mno-80387 -fno-pic -fno-pie -fno-stack-protector -fno-stack-clash-protection -fcf-protection=none -I.
REG_CFLAGS = $(BM_CFLAGS) -DDIMON_SELFTEST
BM_LD   = ld -m elf_x86_64 -z noexecstack -z max-page-size=0x1000
APP_CC  = gcc -m64
APP_CFLAGS = -std=c11 -Wall -Wextra -Werror -march=x86-64 -ffreestanding -nostdlib -fno-builtin -fno-tree-loop-distribute-patterns -fpie -fvisibility=hidden -mno-red-zone -mgeneral-regs-only -mno-mmx -mno-sse -mno-sse2 -mno-avx -mno-80387 -fno-stack-protector -fno-stack-clash-protection -fcf-protection=none -O2
APP_LD  = ld -m elf_x86_64 -z noexecstack --emit-relocs
USER_CFLAGS = -std=c11 -Wall -Wextra -Werror -march=x86-64 -ffreestanding -nostdlib -fno-builtin -fno-tree-loop-distribute-patterns -fpie -mno-red-zone -fno-stack-protector -fno-stack-clash-protection -fcf-protection=none -fno-asynchronous-unwind-tables -O2
USER_LDFLAGS = -nostdlib -static-pie -s -Wl,-z,noexecstack,-z,max-page-size=0x1000,-z,relro,-z,now,--build-id=none

REG_BUILD ?= build/regression
REG_DISK  = $(REG_BUILD)/test-disk.img
REG_KERNEL= $(REG_BUILD)/dimon-kernel.elf
REG_ISO   = $(REG_BUILD)/dimon-regression.iso
DATA_DISK ?= dimon-data.img

ALL = dimon-mkiso dimon-disk.img dimon-kernel.elf dimon-baremetal.iso

all: $(ALL)

# ---- Host tool: FAT16 image builder (no VM dependency) ----
dimon-mkiso: mkiso.c dimonfs.c dimonfs.h dimon64.h
	$(CC) $(CFLAGS) -o dimon-mkiso mkiso.c dimonfs.c

# ---- Native kernel ----
kernel_runtime_baremetal.o: kernel_runtime.c kernel_runtime.h dimon64.h dimonfs.h font8x16.h lock.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ kernel_runtime.c

desktop_baremetal.o: desktop.c desktop.h kernel_runtime.h dimon64.h dimonfs.h napp.h arch/x86/mm.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ desktop.c

dimonfs_baremetal.o: dimonfs.c dimonfs.h dimon64.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ dimonfs.c

arch/x86/ata.o: arch/x86/ata.c arch/x86/ata.h arch/x86/io.h dimon64.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/ata.c

arch/x86/mm.o: arch/x86/mm.c arch/x86/mm.h arch/x86/io.h arch/x86/spinlock.h lock.h arch/x86/percpu.h arch/x86/apic.h arch/x86/smp.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/mm.c

arch/x86/elf.o: arch/x86/elf.c arch/x86/elf.h arch/x86/mm.h arch/x86/syscall.h dimon64.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/elf.c

arch/x86/fpu.o: arch/x86/fpu.c arch/x86/fpu.h arch/x86/io.h arch/x86/syscall.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/fpu.c

arch/x86/acpi.o: arch/x86/acpi.c arch/x86/acpi.h arch/x86/mm.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/acpi.c

arch/x86/apic.o: arch/x86/apic.c arch/x86/apic.h arch/x86/acpi.h arch/x86/mm.h arch/x86/io.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/apic.c

arch/x86/ap_trampoline.o: arch/x86/ap_trampoline.S
	$(BM_CC) -c -o $@ arch/x86/ap_trampoline.S

arch/x86/smp.o: arch/x86/smp.c arch/x86/smp.h arch/x86/percpu.h arch/x86/apic.h arch/x86/acpi.h arch/x86/mm.h arch/x86/io.h arch/x86/fpu.h lock.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/smp.c

arch/x86/lock.o: arch/x86/lock.c lock.h arch/x86/io.h arch/x86/percpu.h arch/x86/apic.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/lock.c

arch/x86/kernel.o: arch/x86/kernel.c arch/x86/io.h arch/x86/ata.h arch/x86/mm.h arch/x86/syscall.h arch/x86/elf.h arch/x86/fpu.h arch/x86/acpi.h arch/x86/apic.h arch/x86/spinlock.h lock.h arch/x86/percpu.h arch/x86/smp.h dimon64.h dimonfs.h desktop.h kernel_runtime.h
	$(BM_CC) $(BM_CFLAGS) -c -o $@ arch/x86/kernel.c

arch/x86/boot.o: arch/x86/boot.S dimon-disk.img
	$(BM_CC) -DDISK_IMAGE_PATH='"dimon-disk.img"' -c -o arch/x86/boot.o arch/x86/boot.S

dimon-kernel.elf: arch/x86/boot.o arch/x86/ap_trampoline.o arch/x86/kernel.o arch/x86/ata.o arch/x86/mm.o arch/x86/elf.o arch/x86/fpu.o arch/x86/acpi.o arch/x86/apic.o arch/x86/smp.o arch/x86/lock.o \
                  desktop_baremetal.o kernel_runtime_baremetal.o dimonfs_baremetal.o arch/x86/linker.ld
	$(BM_LD) -T arch/x86/linker.ld -nostdlib -o dimon-kernel.elf \
	  arch/x86/boot.o arch/x86/ap_trampoline.o arch/x86/kernel.o arch/x86/ata.o arch/x86/mm.o arch/x86/elf.o arch/x86/fpu.o arch/x86/acpi.o arch/x86/apic.o arch/x86/smp.o arch/x86/lock.o \
	  desktop_baremetal.o kernel_runtime_baremetal.o dimonfs_baremetal.o

# ---- Raw FAT16 disk image with native 64-bit PIC Snake app (not an ISO) ----
build/apps/SNAKE.APP: apps/snake.c apps/napp.ld napp.h tools/mknapp.py
	mkdir -p build/apps
	$(APP_CC) $(APP_CFLAGS) -c apps/snake.c -o build/snake_app.o
	$(APP_LD) -T apps/napp.ld -nostdlib -o build/snake_app.elf build/snake_app.o
	objcopy -O binary build/snake_app.elf build/snake_app.bin
	python3 tools/mknapp.py build/snake_app.elf build/snake_app.bin build/apps/SNAKE.APP SNAKE

apps: build/apps/SNAKE.APP

dimon-disk.img: | dimon-mkiso build/apps/SNAKE.APP
	@if [ ! -f dimon-disk.img ]; then \
		./dimon-mkiso -o dimon-disk.img build/apps/SNAKE.APP:SNAKE.APP; \
	fi

reset-disk: dimon-mkiso build/apps/SNAKE.APP
	./dimon-mkiso -o dimon-disk.img build/apps/SNAKE.APP:SNAKE.APP --force

# Backward-compatibility alias (historical name; this is a raw FAT16 image).
dimon.iso: dimon-disk.img
	@cp -f dimon-disk.img dimon.iso

disk-new: dimon-disk.img

# ---- Bootable ISO (GRUB + kernel) ----
dimon-baremetal.iso: dimon-kernel.elf arch/x86/grub.cfg
	mkdir -p build/iso/boot/grub
	cp dimon-kernel.elf build/iso/boot/dimon-kernel.elf
	cp arch/x86/grub.cfg build/iso/boot/grub/grub.cfg
	grub-mkrescue -o dimon-baremetal.iso build/iso

baremetal: dimon-kernel.elf
baremetal-iso: dimon-baremetal.iso

# ---- QEMU / VirtualBox ----
qemu: dimon-baremetal.iso
	qemu-system-x86_64 -cpu qemu64,+smep,+smap -cdrom dimon-baremetal.iso -boot d -m 256M -serial stdio -vga std

run-qemu-persistent: dimon-baremetal.iso dimon-disk.img
	qemu-system-x86_64 -cpu qemu64,+smep,+smap -cdrom dimon-baremetal.iso -drive file=dimon-disk.img,format=raw,index=0,media=disk,file.locking=off -boot d -m 256M -serial stdio -vga std

kill-qemu:
	pkill -9 -f qemu-system-x86_64 || true

data-disk-new: dimon-mkiso apps
	./dimon-mkiso -o $(DATA_DISK) build/apps/SNAKE.APP:SNAKE.APP

data-disk-new-force: dimon-mkiso apps
	./dimon-mkiso -o $(DATA_DISK) build/apps/SNAKE.APP:SNAKE.APP --force

data-disk-list: dimon-mkiso
	./dimon-mkiso --list $(DATA_DISK)

# ---- Tests ----
test: dimon-mkiso apps dimon-disk.img
	python3 tests/fs_unit_test.py
	@echo "=== FS unit tests passed ==="

regression: test test-mknapp regression-qemu regression-selftest regression-mm1a regression-usermode regression-elf regression-fpu regression-step0 regression-apic regression-smp regression-persistent regression-uefi

test-mknapp: apps $(REG_BUILD)/apps/BIGCODE.APP
	python3 tests/mknapp_test.py --build-dir $(REG_BUILD)

$(REG_BUILD):
	mkdir -p $(REG_BUILD)

$(REG_BUILD)/apps/BIGCODE.APP: apps/bigcode.c apps/napp.ld napp.h tools/mknapp.py | $(REG_BUILD)
	mkdir -p $(REG_BUILD)/apps
	$(APP_CC) $(APP_CFLAGS) -c apps/bigcode.c -o $(REG_BUILD)/apps/bigcode.o
	$(APP_LD) -T apps/napp.ld -nostdlib -o $(REG_BUILD)/apps/bigcode.elf $(REG_BUILD)/apps/bigcode.o
	objcopy -O binary $(REG_BUILD)/apps/bigcode.elf $(REG_BUILD)/apps/bigcode.bin
	python3 tools/mknapp.py $(REG_BUILD)/apps/bigcode.elf $(REG_BUILD)/apps/bigcode.bin $@ BIGCODE

REG_USER_ELFS = \
	$(REG_BUILD)/user/WORKERA.ELF \
	$(REG_BUILD)/user/WORKERB.ELF \
	$(REG_BUILD)/user/SYSNEG.ELF \
	$(REG_BUILD)/user/CNULL.ELF \
	$(REG_BUILD)/user/CCODEWR.ELF \
	$(REG_BUILD)/user/CKREAD.ELF \
	$(REG_BUILD)/user/CPRIV.ELF \
	$(REG_BUILD)/user/CUD2.ELF \
	$(REG_BUILD)/user/CDIV0.ELF \
	$(REG_BUILD)/user/CTF.ELF \
	$(REG_BUILD)/user/CICEBP.ELF \
	$(REG_BUILD)/user/CINT3.ELF \
	$(REG_BUILD)/user/COF.ELF \
	$(REG_BUILD)/user/CRELRO.ELF \
	$(REG_BUILD)/user/CXM.ELF \
	$(REG_BUILD)/user/CMF.ELF \
	$(REG_BUILD)/user/ASLRCHK.ELF \
	$(REG_BUILD)/user/NMISPIN.ELF \
	$(REG_BUILD)/user/MEMHOG.ELF \
	$(REG_BUILD)/user/KILLVIC.ELF \
	$(REG_BUILD)/user/SPAWNER.ELF \
	$(REG_BUILD)/user/SPWNCAP.ELF \
	$(REG_BUILD)/user/FPUA.ELF \
	$(REG_BUILD)/user/FPUB.ELF \
	$(REG_BUILD)/user/FPUCLEAN.ELF \
	$(REG_BUILD)/user/FSPAWNR.ELF \
	$(REG_BUILD)/user/SMPAFF.ELF \
	$(REG_BUILD)/user/FPUMIG.ELF \
	$(REG_BUILD)/user/TLBRD.ELF \
	$(REG_BUILD)/user/TLBWR.ELF \
	$(REG_BUILD)/user/TLBUNMAP.ELF

REG_BAD_ELFS = \
	TRUNC.ELF MAGIC.ELF CLASS32.ELF MACH.ELF OVERLAP.ELF WXSEG.ELF \
	FILESZ.ELF OFFOVF.ELF KERNVA.ELF BADREL.ELF INTERP.ELF XSTACK.ELF \
	RELROWR.ELF NEEDED.ELF

$(REG_BUILD)/user: | $(REG_BUILD)
	mkdir -p $(REG_BUILD)/user

$(REG_BUILD)/user/crt0.o: user/crt0.S | $(REG_BUILD)/user
	$(APP_CC) -c -o $@ user/crt0.S

$(REG_BUILD)/user/libdimon.o: user/libdimon.c user/libdimon.h arch/x86/syscall.h | $(REG_BUILD)/user
	$(APP_CC) $(USER_CFLAGS) -c -o $@ user/libdimon.c

USER_RUNTIME_OBJS = $(REG_BUILD)/user/crt0.o $(REG_BUILD)/user/libdimon.o

$(REG_BUILD)/user/WORKERA.ELF: user/worker.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DWORKER_TAG=\'A\' -c user/worker.c -o $(REG_BUILD)/user/worker_a.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/worker_a.o

$(REG_BUILD)/user/WORKERB.ELF: user/worker.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DWORKER_TAG=\'B\' -c user/worker.c -o $(REG_BUILD)/user/worker_b.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/worker_b.o

$(REG_BUILD)/user/SYSNEG.ELF: user/syscall_neg.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/syscall_neg.c -o $(REG_BUILD)/user/syscall_neg.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/syscall_neg.o

$(REG_BUILD)/user/CNULL.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=1 -c user/crasher.c -o $(REG_BUILD)/user/crash_null.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_null.o

$(REG_BUILD)/user/CCODEWR.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=2 -c user/crasher.c -o $(REG_BUILD)/user/crash_code_write.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_code_write.o

$(REG_BUILD)/user/CKREAD.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=3 -c user/crasher.c -o $(REG_BUILD)/user/crash_kern_read.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_kern_read.o

$(REG_BUILD)/user/CPRIV.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=4 -c user/crasher.c -o $(REG_BUILD)/user/crash_priv.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_priv.o

$(REG_BUILD)/user/CUD2.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=5 -c user/crasher.c -o $(REG_BUILD)/user/crash_ud2.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_ud2.o

$(REG_BUILD)/user/CDIV0.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=6 -c user/crasher.c -o $(REG_BUILD)/user/crash_div0.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_div0.o

$(REG_BUILD)/user/CTF.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=7 -c user/crasher.c -o $(REG_BUILD)/user/crash_tf.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_tf.o

$(REG_BUILD)/user/CICEBP.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=8 -c user/crasher.c -o $(REG_BUILD)/user/crash_icebp.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_icebp.o

$(REG_BUILD)/user/CINT3.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=9 -c user/crasher.c -o $(REG_BUILD)/user/crash_int3.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_int3.o

$(REG_BUILD)/user/COF.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=10 -c user/crasher.c -o $(REG_BUILD)/user/crash_of.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_of.o

$(REG_BUILD)/user/CRELRO.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=11 -c user/crasher.c -o $(REG_BUILD)/user/crash_relro.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_relro.o

$(REG_BUILD)/user/CXM.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=12 -c user/crasher.c -o $(REG_BUILD)/user/crash_xm.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_xm.o

$(REG_BUILD)/user/CMF.ELF: user/crasher.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DCRASH_MODE=13 -c user/crasher.c -o $(REG_BUILD)/user/crash_mf.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/crash_mf.o

$(REG_BUILD)/user/fpu_asm.o: user/fpu_asm.S | $(REG_BUILD)/user
	$(APP_CC) -c -o $@ user/fpu_asm.S

$(REG_BUILD)/user/FPUA.ELF: user/fpu_worker.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fpu_asm.o
	$(APP_CC) $(USER_CFLAGS) -DFPU_TAG=\'A\' -c user/fpu_worker.c -o $(REG_BUILD)/user/fpu_a.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fpu_asm.o $(REG_BUILD)/user/fpu_a.o

$(REG_BUILD)/user/FPUB.ELF: user/fpu_worker.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fpu_asm.o
	$(APP_CC) $(USER_CFLAGS) -DFPU_TAG=\'B\' -c user/fpu_worker.c -o $(REG_BUILD)/user/fpu_b.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fpu_asm.o $(REG_BUILD)/user/fpu_b.o

$(REG_BUILD)/user/FPUCLEAN.ELF: user/fpu_clean.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fpu_asm.o
	$(APP_CC) $(USER_CFLAGS) -c user/fpu_clean.c -o $(REG_BUILD)/user/fpu_clean.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fpu_asm.o $(REG_BUILD)/user/fpu_clean.o

$(REG_BUILD)/user/FSPAWNR.ELF: user/fs_spawner.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/fs_spawner.c -o $(REG_BUILD)/user/fs_spawner.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fs_spawner.o

$(REG_BUILD)/user/SMPAFF.ELF: user/smp_aff.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/smp_aff.c -o $(REG_BUILD)/user/smp_aff.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/smp_aff.o

$(REG_BUILD)/user/FPUMIG.ELF: user/fpu_mig.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fpu_asm.o
	$(APP_CC) $(USER_CFLAGS) -c user/fpu_mig.c -o $(REG_BUILD)/user/fpu_mig.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/fpu_asm.o $(REG_BUILD)/user/fpu_mig.o

$(REG_BUILD)/user/TLBRD.ELF: user/tlb_vic.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DTLB_VIC_MODE=1 -c user/tlb_vic.c -o $(REG_BUILD)/user/tlb_rd.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/tlb_rd.o

$(REG_BUILD)/user/TLBWR.ELF: user/tlb_vic.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -DTLB_VIC_MODE=2 -c user/tlb_vic.c -o $(REG_BUILD)/user/tlb_wr.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/tlb_wr.o

$(REG_BUILD)/user/TLBUNMAP.ELF: user/tlb_unmap.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/tlb_unmap.c -o $(REG_BUILD)/user/tlb_unmap.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/tlb_unmap.o

$(REG_BUILD)/user/ASLRCHK.ELF: user/aslr_chk.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/aslr_chk.c -o $(REG_BUILD)/user/aslr_chk.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/aslr_chk.o

$(REG_BUILD)/user/NMISPIN.ELF: user/nmi_spin.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/nmi_spin.c -o $(REG_BUILD)/user/nmi_spin.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/nmi_spin.o

$(REG_BUILD)/user/MEMHOG.ELF: user/mem_hog.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/mem_hog.c -o $(REG_BUILD)/user/mem_hog.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/mem_hog.o

$(REG_BUILD)/user/KILLVIC.ELF: user/kill_victim.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/kill_victim.c -o $(REG_BUILD)/user/kill_victim.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/kill_victim.o

$(REG_BUILD)/user/SPAWNER.ELF: user/spawner.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/spawner.c -o $(REG_BUILD)/user/spawner.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/spawner.o

$(REG_BUILD)/user/SPWNCAP.ELF: user/spawncap.c user/libdimon.h arch/x86/syscall.h $(USER_RUNTIME_OBJS)
	$(APP_CC) $(USER_CFLAGS) -c user/spawncap.c -o $(REG_BUILD)/user/spawncap.o
	$(APP_CC) $(USER_LDFLAGS) -o $@ $(USER_RUNTIME_OBJS) $(REG_BUILD)/user/spawncap.o

$(REG_BUILD)/badelf/.stamp: $(REG_BUILD)/user/SPAWNER.ELF tools/mkbadelf.py | $(REG_BUILD)
	python3 tools/mkbadelf.py --ref-pie $(REG_BUILD)/user/SPAWNER.ELF --out-dir $(REG_BUILD)/badelf
	touch $@

$(REG_DISK): dimon-mkiso apps $(REG_BUILD)/apps/BIGCODE.APP $(REG_USER_ELFS) $(REG_BUILD)/badelf/.stamp | $(REG_BUILD)
	mkdir -p $(REG_BUILD)/fixtures
	python3 -c "import struct; open('$(REG_BUILD)/fixtures/LARGE.TXT','wb').write(b'A'*4500); open('$(REG_BUILD)/fixtures/BADENC.BIN','wb').write(bytes([0xFF, 0xFE, 0xFD, 0xFC, 0x80, 0x81, 0xC0, 0xAF, 0xE0, 0x80])); open('$(REG_BUILD)/fixtures/sub_notes.txt','w').write('Subdirectory notes content\n'); h=bytearray(56); h[0:7]=b'NAPP64\0'; struct.pack_into('<I',h,8,1); struct.pack_into('<I',h,28,4096); struct.pack_into('<I',h,32,4096); h[40:46]=b'OLDVER'; open('$(REG_BUILD)/fixtures/OLDVER.APP','wb').write(bytes(h)+b'\x90'*4096)"
	./dimon-mkiso -o $@ build/apps/SNAKE.APP:SNAKE.APP $(REG_BUILD)/apps/BIGCODE.APP:BIGCODE.APP $(REG_BUILD)/fixtures/OLDVER.APP:OLDVER.APP $(REG_BUILD)/fixtures/LARGE.TXT:LARGE.TXT $(REG_BUILD)/fixtures/BADENC.BIN:BADENC.BIN --force > $(REG_BUILD)/mkiso.log
	./dimon-mkiso --mkdir $@ /DOCS >> $(REG_BUILD)/mkiso.log
	./dimon-mkiso --add $@ $(REG_BUILD)/fixtures/sub_notes.txt:/DOCS/NOTES.TXT >> $(REG_BUILD)/mkiso.log
	./dimon-mkiso --mkdir $@ /BIN >> $(REG_BUILD)/mkiso.log
	@for f in $(REG_USER_ELFS); do \
		base=$$(basename "$$f"); \
		./dimon-mkiso --add $@ "$$f:/BIN/$$base" >> $(REG_BUILD)/mkiso.log || exit 1; \
	done
	./dimon-mkiso --mkdir $@ /BAD >> $(REG_BUILD)/mkiso.log
	@for name in $(REG_BAD_ELFS); do \
		./dimon-mkiso --add $@ "$(REG_BUILD)/badelf/$$name:/BAD/$$name" >> $(REG_BUILD)/mkiso.log || exit 1; \
	done

$(REG_BUILD)/boot.o: arch/x86/boot.S $(REG_DISK) | $(REG_BUILD)
	$(BM_CC) -DDIMON_SELFTEST -DDISK_IMAGE_PATH='"$(abspath $(REG_DISK))"' -c -o $@ arch/x86/boot.S

$(REG_BUILD)/ap_trampoline.o: arch/x86/ap_trampoline.S | $(REG_BUILD)
	$(BM_CC) -DDIMON_SELFTEST -c -o $@ arch/x86/ap_trampoline.S

$(REG_BUILD)/kernel.o: arch/x86/kernel.c arch/x86/mm.h arch/x86/syscall.h arch/x86/elf.h arch/x86/fpu.h arch/x86/acpi.h arch/x86/apic.h arch/x86/spinlock.h lock.h arch/x86/percpu.h arch/x86/smp.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/kernel.c

$(REG_BUILD)/ata.o: arch/x86/ata.c arch/x86/ata.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/ata.c

$(REG_BUILD)/mm.o: arch/x86/mm.c arch/x86/mm.h arch/x86/spinlock.h lock.h arch/x86/percpu.h arch/x86/apic.h arch/x86/smp.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/mm.c

$(REG_BUILD)/elf.o: arch/x86/elf.c arch/x86/elf.h arch/x86/mm.h arch/x86/syscall.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/elf.c

$(REG_BUILD)/fpu.o: arch/x86/fpu.c arch/x86/fpu.h arch/x86/io.h arch/x86/syscall.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/fpu.c

$(REG_BUILD)/acpi.o: arch/x86/acpi.c arch/x86/acpi.h arch/x86/mm.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/acpi.c

$(REG_BUILD)/apic.o: arch/x86/apic.c arch/x86/apic.h arch/x86/acpi.h arch/x86/mm.h arch/x86/io.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/apic.c

$(REG_BUILD)/smp.o: arch/x86/smp.c arch/x86/smp.h arch/x86/percpu.h arch/x86/apic.h arch/x86/acpi.h arch/x86/mm.h arch/x86/io.h arch/x86/fpu.h lock.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/smp.c

$(REG_BUILD)/lock.o: arch/x86/lock.c lock.h arch/x86/io.h arch/x86/percpu.h arch/x86/apic.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ arch/x86/lock.c

$(REG_BUILD)/desktop.o: desktop.c | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ desktop.c

$(REG_BUILD)/kernel_runtime.o: kernel_runtime.c lock.h | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ kernel_runtime.c

$(REG_BUILD)/dimonfs.o: dimonfs.c | $(REG_BUILD)
	$(BM_CC) $(REG_CFLAGS) -c -o $@ dimonfs.c

$(REG_KERNEL): $(REG_BUILD)/boot.o $(REG_BUILD)/ap_trampoline.o $(REG_BUILD)/kernel.o $(REG_BUILD)/ata.o $(REG_BUILD)/mm.o $(REG_BUILD)/elf.o $(REG_BUILD)/fpu.o $(REG_BUILD)/acpi.o $(REG_BUILD)/apic.o $(REG_BUILD)/smp.o $(REG_BUILD)/lock.o \
               $(REG_BUILD)/desktop.o $(REG_BUILD)/kernel_runtime.o $(REG_BUILD)/dimonfs.o arch/x86/linker.ld
	$(BM_LD) -T arch/x86/linker.ld -nostdlib -o $@ \
	  $(REG_BUILD)/boot.o $(REG_BUILD)/ap_trampoline.o $(REG_BUILD)/kernel.o $(REG_BUILD)/ata.o $(REG_BUILD)/mm.o $(REG_BUILD)/elf.o $(REG_BUILD)/fpu.o $(REG_BUILD)/acpi.o $(REG_BUILD)/apic.o $(REG_BUILD)/smp.o $(REG_BUILD)/lock.o \
	  $(REG_BUILD)/desktop.o $(REG_BUILD)/kernel_runtime.o $(REG_BUILD)/dimonfs.o

$(REG_ISO): $(REG_KERNEL) arch/x86/grub.cfg
	mkdir -p $(REG_BUILD)/iso/boot/grub
	cp $(REG_KERNEL) $(REG_BUILD)/iso/boot/dimon-kernel.elf
	cp arch/x86/grub.cfg $(REG_BUILD)/iso/boot/grub/grub.cfg
	grub-mkrescue -o $@ $(REG_BUILD)/iso > $(REG_BUILD)/grub.log 2>&1

# S0.4: Ensure release kernel ELF (and disk/mkiso prerequisites) are always built
# when running `make regression` or `make regression-*` on a fresh clone.
regression-artifacts: $(REG_DISK) $(REG_ISO) dimon-kernel.elf dimon-disk.img

regression-qemu: regression-artifacts
	python3 tests/qemu_regression.py --build-dir $(REG_BUILD)

regression-selftest: regression-artifacts
	python3 tests/qemu_selftest.py --build-dir $(REG_BUILD) --test-pf

regression-mm1a: regression-artifacts
	python3 tests/qemu_mm1a_test.py --build-dir $(REG_BUILD)

regression-usermode: regression-artifacts
	python3 tests/qemu_usermode_test.py --build-dir $(REG_BUILD)

regression-elf: regression-artifacts
	python3 tests/qemu_elf_test.py --build-dir $(REG_BUILD)

regression-fpu: regression-artifacts
	python3 tests/qemu_fpu_test.py --build-dir $(REG_BUILD)

regression-step0: regression-artifacts
	python3 tests/qemu_step0_test.py --build-dir $(REG_BUILD)

regression-apic: regression-artifacts
	python3 tests/qemu_apic_test.py --build-dir $(REG_BUILD)

regression-smp: regression-artifacts
	python3 tests/qemu_smp_test.py --build-dir $(REG_BUILD)

regression-persistent: regression-artifacts
	python3 tests/qemu_persistent_regression.py --build-dir $(REG_BUILD)

regression-uefi: regression-artifacts
	python3 tests/qemu_uefi_test.py --build-dir $(REG_BUILD)

clean:
	rm -f -- dimon-mkiso dimon-kernel.elf dimon-baremetal.iso dimon-disk.img dimon.iso
	rm -f -- *.o arch/x86/*.o
	rm -f -- *.ppm *.log
	rm -rf -- build "$(REG_BUILD)" tests/__pycache__

help:
	@echo "Targets:"
	@echo "  make all               kernel ELF + mkiso host tool"
	@echo "  make dimon-disk.img    create raw FAT16 disk image if missing (preserves user files)"
	@echo "  make reset-disk        recreate dimon-disk.img from scratch (--force)"
	@echo "  make dimon.iso         alias for dimon-disk.img (backward compat)"
	@echo "  make dimon-baremetal.iso  bootable GRUB ISO-9660"
	@echo "  make qemu              boot in QEMU (VGA/VBE, PC speaker, serial)"
	@echo "  make kill-qemu         terminate any running qemu-system-x86_64"
	@echo "  make test              FAT16 unit tests"
	@echo "  make regression        unit tests + QEMU regressions"
	@echo "  make data-disk-new     writable FAT16 data disk for persistence"
	@echo "  make run-qemu-persistent  boot ISO + IDE data disk"

.PHONY: all apps disk-new reset-disk baremetal baremetal-iso qemu kill-qemu run-qemu-persistent \
        test test-mknapp regression regression-artifacts regression-qemu regression-selftest regression-mm1a regression-usermode regression-elf regression-fpu regression-step0 regression-apic regression-smp regression-persistent regression-uefi \
        data-disk-new data-disk-new-force data-disk-list clean help
