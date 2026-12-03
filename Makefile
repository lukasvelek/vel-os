CC  := clang
LD  := ld.lld
OVMF ?= /usr/share/ovmf/OVMF.fd

CFLAGS := --target=x86_64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
          -ffreestanding -fno-stack-protector -fno-stack-check -fno-PIC \
          -mno-red-zone -mcmodel=kernel -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
          -Ikernel/include -Ikernel -Ikernel/lib/uacpi/include
LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 -T linker.ld

SRCS := $(shell find kernel -name "*.c" -o -name "*.S")
OBJS := $(patsubst %,build/%.o,$(basename $(SRCS)))
LIMINE := build/limine-binary

# The C library: mlibc, pinned, with our sysdeps (user/mlibc), built with meson into a sysroot.
MLIBC_VERSION := 7.0.0
MLIBC_SRC := build/mlibc-src
MLIBC_BUILD := build/mlibc-build
SYSROOT := build/sysroot
MLIBC := $(SYSROOT)/lib/libc.a
MLIBC_SYSDEPS := $(shell find user/mlibc -type f) kernel/core/syscall.h
# compiler-rt's builtins (128-bit division and the like), which clang-compiled code may call
BUILTINS := $(shell $(CC) --target=x86_64-linux-gnu -rtlib=compiler-rt -print-libgcc-file-name)

# user programs: each user/<name>.c is a static ELF linked with mlibc, installed as /bin/<name>
USER_CFLAGS := --target=x86_64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
               -fno-stack-protector -fno-PIC -isystem $(SYSROOT)/include
USER_LDFLAGS := -m elf_x86_64 -static -z max-page-size=0x1000
USER_BINS := $(patsubst user/%.c,build/initrd/bin/%,$(wildcard user/*.c))
INITRD_FILES := $(shell find initrd -type f)

.PHONY: all run run-bios test clean
all: build/vel-os.iso

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

$(MLIBC_SRC)/meson.build:
	git clone -c advice.detachedHead=false --depth 1 --branch v$(MLIBC_VERSION) https://github.com/managarm/mlibc.git $(MLIBC_SRC)
	# teach mlibc's build about our OS: a branch before the demo one picks sysdeps/velos
	sed -i "s|^elif host_machine.system() == 'demo'|elif host_machine.system() == 'velos'\n\tsubdir('sysdeps/velos')\n&|" $@

# Needs meson and ninja. The first run also fetches mlibc's subprojects (frigg, headers) with git.
$(MLIBC): $(MLIBC_SRC)/meson.build $(MLIBC_SYSDEPS)
	rm -rf $(MLIBC_SRC)/sysdeps/velos
	cp -r user/mlibc $(MLIBC_SRC)/sysdeps/velos
	mkdir -p $(MLIBC_SRC)/sysdeps/velos/include/velos
	cp kernel/core/syscall.h $(MLIBC_SRC)/sysdeps/velos/include/velos/
	ln -s ../../../abis/linux $(MLIBC_SRC)/sysdeps/velos/include/abi-bits
	[ -f $(MLIBC_BUILD)/build.ninja ] || meson setup $(MLIBC_BUILD) $(MLIBC_SRC) \
		--cross-file user/mlibc/velos.cross-file --prefix=/ --buildtype=release \
		-Ddefault_library=static -Dlibgcc_dependency=false -Duse_freestnd_hdrs=enabled
	meson compile -C $(MLIBC_BUILD)
	DESTDIR=$(abspath $(SYSROOT)) meson install -C $(MLIBC_BUILD) --no-rebuild --quiet
	touch $@

build/user/%.o: user/%.c $(wildcard user/*.h) $(MLIBC)
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

build/initrd/bin/%: build/user/%.o $(MLIBC)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(SYSROOT)/lib/crt1.o $< $(MLIBC) $(BUILTINS) -o $@

.SECONDARY: # keep the user .o files make sees as intermediate

# initrd/ is copied as is; files are sorted so the archive is the same on every build
build/initrd.tar: $(USER_BINS) $(INITRD_FILES)
	mkdir -p build/initrd/dev
	cp -r initrd/. build/initrd/
	tar --format=ustar --owner=0 --group=0 --sort=name -cf $@ -C build/initrd .

$(LIMINE)/limine:
	@mkdir -p build
	curl -fL -o build/limine-binary.tar.gz https://github.com/Limine-Bootloader/Limine/releases/latest/download/limine-binary.tar.gz
	tar -xzf build/limine-binary.tar.gz -C build
	$(MAKE) -C $(LIMINE)

ISO_DEPS := build/kernel.elf build/initrd.tar $(LIMINE)/limine

# $(1): the limine.conf to boot with. Builds the hybrid BIOS/UEFI ISO $@.
define build_iso
	rm -rf $@.root
	mkdir -p $@.root/boot/limine $@.root/EFI/BOOT
	cp build/kernel.elf $@.root/boot/kernel
	cp build/initrd.tar $@.root/boot/initrd.tar
	cp $(1) $@.root/boot/limine/limine.conf
	cp $(LIMINE)/limine-bios.sys $(LIMINE)/limine-bios-cd.bin $(LIMINE)/limine-uefi-cd.bin $@.root/boot/limine/
	cp $(LIMINE)/BOOTX64.EFI $@.root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J \
		-b boot/limine/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
		-hfsplus -apm-block-size 2048 \
		--efi-boot boot/limine/limine-uefi-cd.bin -efi-boot-part --efi-boot-image --protective-msdos-label \
		$@.root -o $@
	$(LIMINE)/limine bios-install $@
endef

build/vel-os.iso: boot/limine.conf $(ISO_DEPS)
	$(call build_iso,boot/limine.conf)

# the same boot entry plus "cmdline: test": the kernel runs /bin/test instead of /bin/init
# (appended, so it lands in the last entry: keep the VEL OS entry last in limine.conf)
build/test-limine.conf: boot/limine.conf
	@mkdir -p build
	{ cat $<; echo "    cmdline: test"; } > $@

build/test.iso: build/test-limine.conf $(ISO_DEPS)
	$(call build_iso,build/test-limine.conf)

# One scratch disk per block driver: 64 MiB with a GPT and one 32 MiB partition. Kept between
# builds (make test writes a sector and restores it); delete them for fresh ones.
DISKS := build/vblk.img build/ahci.img build/nvme.img
build/%.img:
	@mkdir -p build
	truncate -s 64M $@
	sgdisk -n 1:2048:+32M -c 1:velos-test $@ > /dev/null

# the devices every run gets; edu is a QEMU test device that checks MSI interrupts at boot.
# The AHCI disk goes on port 1 of the q35 controller (-cdrom takes port 2).
QEMU_DEVICES := -device edu \
	-drive file=build/vblk.img,if=none,id=vblk,format=raw -device virtio-blk-pci,drive=vblk,disable-legacy=on \
	-drive file=build/ahci.img,if=none,id=ahci,format=raw -device ide-hd,drive=ahci,bus=ide.1 \
	-drive file=build/nvme.img,if=none,id=nvme,format=raw -device nvme,drive=nvme,serial=velos0

run: build/vel-os.iso $(DISKS)
	qemu-system-x86_64 -M q35 -m 2G -bios $(OVMF) -cdrom $< -serial stdio -no-reboot -smp 4 $(QEMU_DEVICES)

run-bios: build/vel-os.iso $(DISKS)
	qemu-system-x86_64 -M q35 -m 2G -boot d -cdrom $< -serial stdio -no-reboot -smp 4 $(QEMU_DEVICES)

# Boots the test ISO headless; /bin/test reports to serial and the kernel exits QEMU
# with 1 (pass) or 3 (fail) through isa-debug-exit. timeout catches hangs.
test: build/test.iso $(DISKS)
	@timeout 180 qemu-system-x86_64 -M q35 -m 2G -bios $(OVMF) -cdrom $< -serial stdio -display none \
		-no-reboot -smp 4 $(QEMU_DEVICES) -device isa-debug-exit,iobase=0xf4,iosize=0x04; \
	status=$$?; \
	if [ $$status -eq 1 ]; then echo "make test: passed"; \
	else echo "make test: FAILED (qemu exit status $$status)"; exit 1; fi

clean:
	rm -rf build