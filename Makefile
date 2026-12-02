CC  := clang
LD  := ld.lld
OVMF ?= /usr/share/ovmf/OVMF.fd

CFLAGS := --target=x86_64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
          -ffreestanding -fno-stack-protector -fno-stack-check -fno-PIC \
          -mno-red-zone -mcmodel=kernel -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
          -Ikernel/include -Ikernel
LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 -T linker.ld

SRCS := $(shell find kernel -name "*.c" -o -name "*.S")
OBJS := $(patsubst %,build/%.o,$(basename $(SRCS)))
LIMINE := build/limine-binary

# user programs: flat binaries linked at 0x400000, installed as /bin/<name> in the initrd
USER_BINS := $(patsubst user/%.S,build/initrd/bin/%,$(wildcard user/*.S))
INITRD_FILES := $(shell find initrd -type f)

.PHONY: all run run-bios clean
all: build/vel-os.iso

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

build/user/%.o: user/%.S kernel/core/syscall.h
	@mkdir -p $(dir $@)
	$(CC) --target=x86_64-unknown-none -Ikernel -c $< -o $@

build/initrd/bin/%: build/user/%.o
	@mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static -Ttext=0x400000 -e _start --oformat binary $< -o $@

# initrd/ is copied as is; files are sorted so the archive is the same on every build
build/initrd.tar: $(USER_BINS) $(INITRD_FILES)
	cp -r initrd/. build/initrd/
	tar --format=ustar --owner=0 --group=0 --sort=name -cf $@ -C build/initrd .

$(LIMINE)/limine:
	@mkdir -p build
	curl -fL -o build/limine-binary.tar.gz https://github.com/Limine-Bootloader/Limine/releases/latest/download/limine-binary.tar.gz
	tar -xzf build/limine-binary.tar.gz -C build
	$(MAKE) -C $(LIMINE)

build/vel-os.iso: build/kernel.elf build/initrd.tar boot/limine.conf $(LIMINE)/limine
	rm -rf build/iso_root
	mkdir -p build/iso_root/boot/limine build/iso_root/EFI/BOOT
	cp build/kernel.elf build/iso_root/boot/kernel
	cp build/initrd.tar build/iso_root/boot/initrd.tar
	cp boot/limine.conf $(LIMINE)/limine-bios.sys $(LIMINE)/limine-bios-cd.bin $(LIMINE)/limine-uefi-cd.bin build/iso_root/boot/limine/
	cp $(LIMINE)/BOOTX64.EFI build/iso_root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J \
		-b boot/limine/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
		-hfsplus -apm-block-size 2048 \
		--efi-boot boot/limine/limine-uefi-cd.bin -efi-boot-part --efi-boot-image --protective-msdos-label \
		build/iso_root -o $@
	$(LIMINE)/limine bios-install $@

run: build/vel-os.iso
	qemu-system-x86_64 -M q35 -m 2G -bios $(OVMF) -cdrom $< -serial stdio -no-reboot -smp 4

run-bios: build/vel-os.iso
	qemu-system-x86_64 -M q35 -m 2G -cdrom $< -serial stdio -no-reboot -smp 4

clean:
	rm -rf build