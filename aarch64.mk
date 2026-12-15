# M44 part 1: the aarch64 kernel and its boot test on QEMU `virt` (UEFI firmware, then Limine's BOOTAA64.EFI).
# The Makefile includes it; make test runs test-aarch64 when an aarch64 QEMU is there. QEMU_AARCH64 and AARCH64_EFI
# name the emulator and firmware when they are not installed system-wide (Ubuntu: qemu-system-arm, qemu-efi-aarch64).
QEMU_AARCH64 ?= qemu-system-aarch64
AARCH64_EFI ?= /usr/share/qemu-efi-aarch64/QEMU_EFI.fd

A64_CFLAGS := --target=aarch64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra -ffreestanding -fno-stack-check \
              -fno-pic -mcmodel=large -mgeneral-regs-only -fno-omit-frame-pointer -Ikernel/include -MMD -MP
A64_SRCS := $(wildcard kernel/arch/aarch64/*.c kernel/arch/aarch64/*.S)
A64_OBJS := $(patsubst %,build/aarch64/%.o,$(basename $(A64_SRCS)))

build/aarch64/%.o: %.c
	@mkdir -p $(dir $@)
	clang $(A64_CFLAGS) -c $< -o $@

build/aarch64/%.o: %.S
	@mkdir -p $(dir $@)
	clang $(A64_CFLAGS) -c $< -o $@

build/aarch64/kernel.elf: $(A64_OBJS) kernel/arch/aarch64/linker.ld
	ld.lld -nostdlib -static -z max-page-size=0x1000 -T kernel/arch/aarch64/linker.ld $(A64_OBJS) -o $@

build/aarch64/esp.img: build/aarch64/kernel.elf boot/limine-aarch64.conf $(LIMINE)/BOOTAA64.EFI
	rm -f $@
	dd if=/dev/zero of=$@ bs=1M count=64 status=none
	mkfs.fat -F 32 -n VELOS-A64 $@ > /dev/null
	mmd -i $@ ::/EFI ::/EFI/BOOT ::/boot ::/boot/limine
	mcopy -i $@ $(LIMINE)/BOOTAA64.EFI ::/EFI/BOOT/BOOTAA64.EFI
	mcopy -i $@ build/aarch64/kernel.elf ::/boot/kernel
	mcopy -i $@ boot/limine-aarch64.conf ::/boot/limine/limine.conf

# boots and checks the serial log: devices mapped, vectors working, timer interrupts arriving (100 Hz for half a second)
test-aarch64: build/aarch64/esp.img
	@rm -f build/aarch64/serial.log
	@timeout --foreground 60 $(QEMU_AARCH64) -M virt,gic-version=3 -cpu cortex-a72 -m 1G -bios $(AARCH64_EFI) \
	    -drive if=none,format=raw,file=build/aarch64/esp.img,id=esp -device virtio-blk-pci,drive=esp \
	    -nodefaults -display none -serial file:build/aarch64/serial.log -no-reboot 2> /dev/null & \
	  pid=$$!; for i in $$(seq 60); do sleep 1; grep -aq "aarch64: ok\|panic" build/aarch64/serial.log 2>/dev/null && break; done; \
	  kill $$pid 2>/dev/null; wait $$pid 2>/dev/null; tr -d '\r' < build/aarch64/serial.log | grep -ao "[a-zA-Z ]*aarch64: .*" || true
	@grep -aq "1 breakpoint taken" build/aarch64/serial.log && grep -aq "aarch64: ok" build/aarch64/serial.log \
	  && tr -d '\r' < build/aarch64/serial.log | grep -a "ticks in half a second" | awk '{ exit !($$6 >= 30) }' \
	  && echo "test-aarch64: PASS" || { echo "test-aarch64: FAIL"; exit 1; }

# make test's step: skipped, with a note, on a host without an aarch64 QEMU
test-aarch64-if-there:
	@if command -v $(firstword $(QEMU_AARCH64)) > /dev/null && [ -f $(AARCH64_EFI) ]; then $(MAKE) --no-print-directory test-aarch64; \
	  else echo "test-aarch64: skipped, no $(firstword $(QEMU_AARCH64)) or $(AARCH64_EFI)"; fi

.PHONY: test-aarch64 test-aarch64-if-there
-include $(A64_OBJS:.o=.d)
