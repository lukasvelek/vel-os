CC  := clang
LD  := ld.lld
OVMF ?= /usr/share/ovmf/OVMF.fd

CFLAGS := --target=x86_64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
          -ffreestanding -fno-stack-protector -fno-stack-check -fno-PIC \
          -mno-red-zone -mcmodel=kernel -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
          -Ikernel/include -Ikernel -Ikernel/lib/uacpi/include \
          -Ikernel/lib/lwip/src/include -Ikernel/net/port -MMD -MP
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
# in the root filesystem
USER_CFLAGS := --target=x86_64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
               -fno-stack-protector -fno-PIC -isystem $(SYSROOT)/include
USER_LDFLAGS := -m elf_x86_64 -static -z max-page-size=0x1000
USER_BINS := $(patsubst user/%.c,build/root/bin/%,$(wildcard user/*.c))
ROOT_FILES := $(shell find root -type f)

.PHONY: all run run-bios test clean build/test.img
all: build/vel-os.img

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

-include $(OBJS:.o=.d) # headers each object was built from (-MMD), so changing one rebuilds them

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

build/root/bin/%: build/user/%.o $(MLIBC)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(SYSROOT)/lib/crt1.o $< $(MLIBC) $(BUILTINS) -o $@

# Ports: existing programs, fetched pinned like Limine and mlibc, built against mlibc like user/
# programs and installed in /bin. Their sources are never edited; VEL OS glue lives in ports/<name>/
PORT_CFLAGS := $(USER_CFLAGS) -w # their warnings are not ours to fix
PORT_LINK = $(LD) $(USER_LDFLAGS) $(SYSROOT)/lib/crt1.o $(1) $(MLIBC) $(BUILTINS) -o $@

LUA_VERSION := 5.4.7
LUA_SRC := build/ports/lua-$(LUA_VERSION)/src

$(LUA_SRC)/lua.c:
	@mkdir -p build/ports
	curl -fL -o build/ports/lua.tar.gz https://www.lua.org/ftp/lua-$(LUA_VERSION).tar.gz
	tar -xzf build/ports/lua.tar.gz -C build/ports
	touch $@

# C89 mode: no isatty, popen or dlopen. Shell glob, not $(wildcard): make caches directories
build/root/bin/lua: $(LUA_SRC)/lua.c $(MLIBC)
	@mkdir -p build/ports/lua-obj $(dir $@)
	for f in $(LUA_SRC)/*.c; do [ $$f = $(LUA_SRC)/luac.c ] && continue; \
		$(CC) $(PORT_CFLAGS) -DLUA_USE_C89 -c $$f -o build/ports/lua-obj/$$(basename $$f .c).o || exit 1; done
	$(call PORT_LINK,build/ports/lua-obj/*.o)

DOOMGENERIC_COMMIT := e257a09527062bfb986b6e5e0780839b6cbd5b71 # github.com/ozkl/doomgeneric master, 2026-12-03
DOOM_SRC := build/ports/doomgeneric/doomgeneric

$(DOOM_SRC)/doomgeneric.c:
	git clone -q https://github.com/ozkl/doomgeneric.git build/ports/doomgeneric
	git -C build/ports/doomgeneric -c advice.detachedHead=false checkout -q $(DOOMGENERIC_COMMIT)

# every source but the other platforms' (doomgeneric_<os>.c, SDL, Allegro), plus ours
build/root/bin/doom: $(DOOM_SRC)/doomgeneric.c ports/doom/doomgeneric_velos.c $(MLIBC)
	@mkdir -p build/ports/doom-obj $(dir $@)
	for f in $(DOOM_SRC)/*.c ports/doom/doomgeneric_velos.c; do \
		case $$f in ports/*) ;; */doomgeneric_*|*/i_sdl*|*/i_allegro*) continue;; esac; \
		$(CC) $(PORT_CFLAGS) -DNORMALUNIX -DLINUX -D_DEFAULT_SOURCE -I$(DOOM_SRC) \
			-c $$f -o build/ports/doom-obj/$$(basename $$f .c).o || exit 1; done
	$(call PORT_LINK,build/ports/doom-obj/*.o)

PORT_BINS := build/root/bin/lua build/root/bin/doom

.SECONDARY: # keep the user .o files make sees as intermediate
.DELETE_ON_ERROR: # a half-built disk image must not look up to date

$(LIMINE)/limine:
	@mkdir -p build
	curl -fL -o build/limine-binary.tar.gz https://github.com/Limine-Bootloader/Limine/releases/latest/download/limine-binary.tar.gz
	tar -xzf build/limine-binary.tar.gz -C build
	$(MAKE) -C $(LIMINE)

# The boot disk: GPT with the ESP (FAT32: Limine, the kernel, limine.conf), the root
# filesystem (ext2: root/ plus the user programs and an empty /tmp; /dev and /boot are mount
# points) and, in the gap before the ESP, the BIOS boot partition for Limine's BIOS stage 2.
# $(1): the limine.conf to boot with.
ESP_MB := 64
ROOT_MB := 128
IMG_DEPS := build/kernel.elf $(USER_BINS) $(PORT_BINS) $(ROOT_FILES) $(LIMINE)/limine

# Owners and modes in the root filesystem. mkfs.ext2 -d copies the build machine's (on WSL's
# /mnt/c: the build user's, 0777), so debugfs sets them afterwards: root owns everything,
# directories 0755, programs 0755, other files 0644, then these exceptions.
PERMS := 'sif /tmp mode 041777' 'sif /root mode 040700' 'sif /etc/shadow mode 0100600' \
	'sif /home/user uid 1000' 'sif /home/user gid 1000' 'sif /home/user mode 040700'
# $(1): the ext2 image made from build/root
define set_perms
	cd build/root && { find . -type d -printf 'sif /%P mode 040755\n'; \
		find . -type f -printf 'sif /%P mode 0100644\n'; \
		find bin -type f -printf 'sif /%p mode 0100755\n'; \
		find . -printf 'sif /%P uid 0\nsif /%P gid 0\n'; \
		printf '%s\n' $(PERMS); } > $(abspath $(1)).perms
	debugfs -w -f $(1).perms $(1) > /dev/null
	rm $(1).perms
endef

define build_img
	mkdir -p build/root/dev build/root/boot build/root/tmp build/root/root build/root/home/user
	cp -r root/. build/root/
	rm -f $@ $@.esp $@.root
	truncate -s $(ESP_MB)M $@.esp
	mkfs.fat -F 32 -n VELOS-ESP $@.esp > /dev/null
	mmd -i $@.esp ::/EFI ::/EFI/BOOT ::/boot ::/boot/limine
	mcopy -i $@.esp $(LIMINE)/BOOTX64.EFI ::/EFI/BOOT/
	mcopy -i $@.esp $(LIMINE)/limine-bios.sys ::/boot/limine/
	mcopy -i $@.esp build/kernel.elf ::/boot/kernel
	mcopy -i $@.esp $(1) ::/boot/limine/limine.conf
	truncate -s $(ROOT_MB)M $@.root
	mkfs.ext2 -q -F -b 4096 -L velos-root -O ^dir_index -E root_owner=0:0 -d build/root $@.root
	$(call set_perms,$@.root)
	truncate -s $$((1 + $(ESP_MB) + $(ROOT_MB) + 1))M $@
	sgdisk -a 1 -n 1:2048:+$(ESP_MB)M -t 1:ef00 -c 1:esp -n 2:0:+$(ROOT_MB)M -t 2:8300 -c 2:velos-root \
		-n 3:34:2047 -t 3:ef02 -c 3:limine-bios $@ > /dev/null
	dd if=$@.esp of=$@ bs=1M seek=1 conv=notrunc,sparse status=none
	dd if=$@.root of=$@ bs=1M seek=$$((1 + $(ESP_MB))) conv=notrunc,sparse status=none
	rm $@.esp $@.root
	$(LIMINE)/limine bios-install $@ > /dev/null
endef

# Rebuilt only when an input changes; rebuilding wipes what VEL OS wrote to it.
build/vel-os.img: boot/limine.conf $(IMG_DEPS)
	$(call build_img,boot/limine.conf)

# the same boot entry plus "cmdline: test": the kernel runs /bin/test instead of /bin/init
# (appended, so it lands in the last entry: keep the VEL OS entry last in limine.conf)
build/test-limine.conf: boot/limine.conf
	@mkdir -p build
	{ cat $<; echo "    cmdline: test"; } > $@

# phony, so every make test starts from a fresh disk
build/test.img: build/test-limine.conf $(IMG_DEPS)
	$(call build_img,build/test-limine.conf)

# One scratch disk per block driver: 64 MiB with a GPT and one 32 MiB partition. Kept between
# builds (make test writes a sector and restores it); delete them for fresh ones.
DISKS := build/vblk.img build/ahci.img build/nvme.img build/usb.img
build/%.img:
	@mkdir -p build
	truncate -s 64M $@
	sgdisk -n 1:2048:+32M -c 1:velos-test $@ > /dev/null

# the devices every run gets; edu is a QEMU test device that checks MSI interrupts at boot.
# The AHCI disk goes on port 1 of the q35 controller. The boot disk ($<) comes after the
# scratch virtio disk, so it is vdb. Both network cards sit on one hub with QEMU's user network
# (NAT, DHCP, DNS at 10.0.2.3), where 10.0.2.100:80 runs tools/http-test.sh for make test.
# SMEP and SMAP aren't in QEMU's default cpu; make test fails without them. RDRAND seeds ASLR.
QEMU_CPU := -cpu qemu64,+smep,+smap,+rdrand

QEMU_DEVICES = -device edu \
	-netdev 'user,id=slirp,guestfwd=tcp:10.0.2.100:80-cmd:sh tools/http-test.sh' \
	-netdev hubport,id=hub-slirp,hubid=0,netdev=slirp \
	-netdev hubport,id=hub-vnet,hubid=0 -device virtio-net-pci,netdev=hub-vnet,disable-legacy=on \
	-netdev hubport,id=hub-e1000e,hubid=0 -device e1000e,netdev=hub-e1000e \
	-drive file=build/vblk.img,if=none,id=vblk,format=raw -device virtio-blk-pci,drive=vblk,disable-legacy=on \
	-drive file=build/ahci.img,if=none,id=ahci,format=raw -device ide-hd,drive=ahci,bus=ide.1 \
	-drive file=build/nvme.img,if=none,id=nvme,format=raw -device nvme,drive=nvme,serial=velos0 \
	-device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
	-drive file=build/usb.img,if=none,id=usb,format=raw -device usb-storage,bus=xhci.0,drive=usb \
	-drive file=$<,if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0

run: build/vel-os.img $(DISKS)
	qemu-system-x86_64 -M q35 $(QEMU_CPU) -m 2G -bios $(OVMF) -serial stdio -no-reboot -smp 4 $(QEMU_DEVICES)

run-bios: build/vel-os.img $(DISKS)
	qemu-system-x86_64 -M q35 $(QEMU_CPU) -m 2G -serial stdio -no-reboot -smp 4 $(QEMU_DEVICES)

# Boots the test disk headless; /bin/test reports to serial and the kernel exits QEMU
# with 1 (pass) or 3 (fail) through isa-debug-exit. timeout catches hangs. Then Linux's
# tools check both filesystems and read what VEL OS wrote (tools/check-disk.sh).
test: build/test.img $(DISKS)
	@timeout 300 qemu-system-x86_64 -M q35 $(QEMU_CPU) -m 2G -bios $(OVMF) -serial stdio -display none \
		-no-reboot -smp 4 $(QEMU_DEVICES) -device isa-debug-exit,iobase=0xf4,iosize=0x04; \
	status=$$?; \
	if [ $$status -ne 1 ]; then echo "make test: FAILED (qemu exit status $$status)"; exit 1; fi
	@tools/check-disk.sh $< $(ESP_MB) $(ROOT_MB) && echo "make test: passed"

clean:
	rm -rf build