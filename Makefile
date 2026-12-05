include kernel.mk # the kernel: CC, LD, CFLAGS, build/kernel.elf
.DEFAULT_GOAL := all

OVMF ?= /usr/share/ovmf/OVMF.fd
LIMINE := build/limine-binary

# The C library: mlibc, pinned, with our sysdeps (user/mlibc), built with meson into a sysroot:
# libc.a for the user programs, and ld.so + libc.so (installed in /lib) for the ports.
MLIBC_VERSION := 7.0.0
MLIBC_SRC := build/mlibc-src
MLIBC_BUILD := build/mlibc-build
SYSROOT := build/sysroot
MLIBC := $(SYSROOT)/lib/libc.a
MLIBC_SYSDEPS := $(shell find user/mlibc -type f) kernel/core/syscall.h
# compiler-rt's builtins (128-bit division and the like), which clang-compiled code may call
BUILTINS := $(shell $(CC) --target=x86_64-linux-gnu -rtlib=compiler-rt -print-libgcc-file-name)
# libc.so links the builtins in itself; libc.a leaves them to each program
MLIBC_SETUP := --cross-file user/mlibc/velos.cross-file --prefix=/ --buildtype=release \
	-Ddefault_library=both -Db_staticpic=false -Dlibgcc_dependency=false -Duse_freestnd_hdrs=enabled \
	-Dc_link_args=$(BUILTINS) -Dcpp_link_args=$(BUILTINS)

# user programs: each user/<name>.c is a static ELF linked with mlibc, installed as /bin/<name>
# in the root filesystem
USER_CFLAGS := --target=x86_64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
               -fno-stack-protector -fno-PIC -isystem $(SYSROOT)/include
USER_LDFLAGS := -m elf_x86_64 -static -z max-page-size=0x1000
USER_BINS := $(patsubst user/%.c,build/root/bin/%,$(wildcard user/*.c))
ROOT_FILES := $(shell find root -type f)

.PHONY: all run run-bios test selfhost-test clean build/test.img build/selfhost.img
all: build/vel-os.img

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
	# set up from scratch the first time and whenever the options or the cross file change
	stamp="$(MLIBC_SETUP) $$(cksum < user/mlibc/velos.cross-file)"; \
	[ "$$(cat $(MLIBC_BUILD)/velos-setup 2>/dev/null)" = "$$stamp" ] || { rm -rf $(MLIBC_BUILD) \
		&& meson setup $(MLIBC_BUILD) $(MLIBC_SRC) $(MLIBC_SETUP) && echo "$$stamp" > $(MLIBC_BUILD)/velos-setup; }
	meson compile -C $(MLIBC_BUILD)
	DESTDIR=$(abspath $(SYSROOT)) meson install -C $(MLIBC_BUILD) --no-rebuild --quiet
	touch $@

build/user/%.o: user/%.c $(wildcard user/*.h) $(MLIBC)
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

build/root/bin/%: build/user/%.o $(MLIBC)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(SYSROOT)/lib/crt1.o $< $(LINK_EXTRA) $(MLIBC) $(BUILTINS) -o $@

# Programs that check passwords (user/crypt.h, M26f) link Monocypher's SHA-512
CRYPT_OBJS := build/user/monocypher/monocypher.o build/user/monocypher/monocypher-ed25519.o
CRYPT_BINS := login sudo test
$(CRYPT_BINS:%=build/root/bin/%): LINK_EXTRA = $(CRYPT_OBJS)
$(CRYPT_BINS:%=build/root/bin/%): $(CRYPT_OBJS)
$(CRYPT_BINS:%=build/user/%.o): USER_CFLAGS += -Iuser/monocypher

# vpkg (M25) also links Monocypher (vendored in user/monocypher: ed25519 and SHA-512) and the zlib
# port's libz.a (gzip)
ZLIB := build/ports/zlib/root/usr
VPKG_LIBS := build/user/monocypher/monocypher.o build/user/monocypher/monocypher-ed25519.o $(ZLIB)/lib/libz.a
build/user/monocypher/%.o: USER_CFLAGS += -w # vendored: its warnings are not ours to fix
build/user/vpkg.o: USER_CFLAGS += -Iuser/monocypher -I$(ZLIB)/include
build/user/vpkg.o: build/ports/zlib/installed
$(ZLIB)/lib/libz.a: build/ports/zlib/installed
build/root/bin/vpkg: build/user/vpkg.o $(VPKG_LIBS) $(MLIBC)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(SYSROOT)/lib/crt1.o $< $(VPKG_LIBS) $(MLIBC) $(BUILTINS) -o $@

# The shared C library and the dynamic linker every port starts with (its PT_INTERP), and the
# libraries mlibc keeps empty for programs linked with -lm, -ldl, -lpthread or -lrt (llvm)
SHARED_LIBS := $(addprefix build/root/lib/,ld.so libc.so libm.so libdl.so libpthread.so librt.so)

$(SHARED_LIBS): build/root/lib/%: $(MLIBC)
	@mkdir -p $(dir $@)
	cp $(SYSROOT)/lib/$* $@

# user/dynamic/<name>.c: programs linked against libc.so like the ports (PORT_* below), for make test
DYN_BINS := $(patsubst user/dynamic/%.c,build/root/bin/%,$(wildcard user/dynamic/*.c))
$(DYN_BINS): build/root/bin/%: user/dynamic/%.c $(MLIBC)
	@mkdir -p build/user/dynamic $(dir $@)
	$(CC) $(PORT_CFLAGS) -c $< -o build/user/dynamic/$*.o
	$(LD) $(PORT_LDFLAGS) $(SYSROOT)/lib/crt1.o build/user/dynamic/$*.o -lc $(BUILTINS) -o $@

# Ports: existing programs, one recipe each (ports/<name>/recipe, built by tools/port.sh into
# build/ports/<name>/root, which is copied into the root filesystem; DEVELOPMENT.md, "Add a port").
# Sources are fetched pinned into build/ports and never edited; VEL OS glue sits next to the recipe.
# Ports are PIE programs linked against libc.so.
PORT_CFLAGS := $(filter-out -fno-PIC,$(USER_CFLAGS)) -fPIE -w # their warnings are not ours to fix
PORT_LDFLAGS := -m elf_x86_64 -pie -z max-page-size=0x1000 --dynamic-linker=/lib/ld.so -L$(SYSROOT)/lib
PORTS := $(patsubst ports/%/recipe,%,$(wildcard ports/*/recipe))
PORT_STAMPS := $(PORTS:%=build/ports/%/installed)

.SECONDEXPANSION: # $$* below: a port is rebuilt when anything in its directory changes
$(PORT_STAMPS): build/ports/%/installed: $$(wildcard ports/$$*/*) tools/port.sh tools/velos-cc $(MLIBC)
	PORT_CC='$(CC) $(PORT_CFLAGS)' PORT_LD='$(LD) $(PORT_LDFLAGS)' PORT_CRT=$(SYSROOT)/lib/crt1.o \
		PORT_LIBS='-lc $(BUILTINS)' VELOS_SYSROOT=$(abspath $(SYSROOT)) sh tools/port.sh $* build/ports/$*/root
	touch $@

build/ports/git/installed: build/ports/zlib/installed # git links the zlib port's libz.a
build/ports/sdl_mixer/installed: build/ports/sdl2/installed # SDL_mixer is built against the sdl2 port's headers
build/ports/doom/installed: build/ports/sdl2/installed build/ports/sdl_mixer/installed # doom links libSDL2.a and libSDL2_mixer.a

# the window server's protocol (user/wm.h), for ports that open windows (SDL) as <velos/wm.h>
$(SYSROOT)/include/velos/wm.h: user/wm.h $(MLIBC)
	cp $< $@
$(PORT_STAMPS): $(SYSROOT)/include/velos/wm.h

# M25: each port packed (tools/pack.sh) into build/ports/<name>/pkg: its .vpkg, and its .PKGINFO
# and file list, which the image keeps in /var/lib/vpkg/<name> (the base image's ports are
# installed packages). make repo puts the packages in a signed repository, build/repo, which make
# run's VEL OS reaches at http://10.0.2.100/repo (tools/http-test.sh). VPKG_KEY signs it: made on
# first use, or CI's own; every image trusts its public half (/etc/vpkg.pub) and gets VPKG_REPO
# in /etc/vpkg.conf.
VPKG_KEY ?= build/vpkg.key
VPKG_REPO ?= http://10.0.2.100/repo
PACKAGES := $(PORTS:%=build/ports/%/pkg/.PKGINFO)

$(PACKAGES): build/ports/%/pkg/.PKGINFO: build/ports/%/installed tools/pack.sh
	sh tools/pack.sh ports/$*/recipe build/ports/$*/root build/ports/$*/pkg

$(VPKG_KEY):
	@mkdir -p $(dir $@)
	openssl genpkey -algorithm ed25519 -out $@

# the raw 32-byte public key, in hex: the last 32 bytes of its DER form
build/vpkg.pub: $(VPKG_KEY)
	openssl pkey -in $< -pubout -outform DER | tail -c 32 | od -An -v -tx1 | tr -d ' \n' > $@

.PHONY: repo
repo: $(PACKAGES) $(VPKG_KEY)
	sh tools/repo.sh $(VPKG_KEY) build/repo $(PORTS:%=build/ports/%/pkg)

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
ROOT_MB := 1024
IMG_DEPS := build/kernel.elf kernel.mk $(USER_BINS) $(DYN_BINS) $(PORT_STAMPS) $(PACKAGES) build/vpkg.pub $(SHARED_LIBS) \
	$(ROOT_FILES) $(LIMINE)/limine

# Owners and modes in the root filesystem. mkfs.ext2 -d copies the build machine's (on WSL's
# /mnt/c: the build user's, 0777), so debugfs sets them afterwards: root owns everything,
# directories 0755, programs and libraries 0755, other files 0644, then these exceptions.
PERMS := 'sif /tmp mode 041777' 'sif /root mode 040700' 'sif /etc/shadow mode 0100600' 'sif /bin/sudo mode 0104755' 'sif /bin/ping mode 0104755' \
	'sif /home/user uid 1000' 'sif /home/user gid 1000' 'sif /home/user mode 040700'
# $(1): the ext2 image made from build/root
define set_perms
	cd build/root && { find . -type d -printf 'sif /%P mode 040755\n'; \
		find . -type f -printf 'sif /%P mode 0100644\n'; \
		find bin lib $$(ls -d usr/bin usr/libexec 2>/dev/null) -type f -printf 'sif /%p mode 0100755\n'; \
		find . -printf 'sif /%P uid 0\nsif /%P gid 0\n'; \
		printf '%s\n' $(PERMS); } > $(abspath $(1)).perms
	debugfs -w -f $(1).perms $(1) > /dev/null
	rm $(1).perms
endef

define build_img
	mkdir -p build/root/dev build/root/boot build/root/tmp build/root/root build/root/home/user build/root/proc
	cp -r root/. build/root/
	cp /usr/share/zoneinfo/Europe/Prague build/root/etc/localtime # date's time zone (M26f; tzdata)
	ln -sfn /proc/net/resolv.conf build/root/etc/resolv.conf # the DNS servers DHCP gave (M26f)
	mkdir -p build/root/usr/src/vel-os # the kernel sources, which VEL OS can build (/bin/selfhost)
	cp -r kernel kernel.mk linker.ld build/root/usr/src/vel-os/
	for port in $(PORTS); do cp -r build/ports/$$port/root/. build/root/; \
		mkdir -p build/root/var/lib/vpkg/$$port; \
		cp build/ports/$$port/pkg/.PKGINFO build/root/var/lib/vpkg/$$port/PKGINFO; \
		cp build/ports/$$port/pkg/files build/root/var/lib/vpkg/$$port/files; done
	cp build/vpkg.pub build/root/etc/vpkg.pub
	echo "repo = $(VPKG_REPO)" > build/root/etc/vpkg.conf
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

# the same boot entry plus "cmdline: test" (the kernel runs /bin/test instead of /bin/init) or
# "cmdline: selfhost" (/bin/selfhost). Appended, so it lands in the last entry: keep the VEL OS
# entry last in limine.conf
build/%-limine.conf: boot/limine.conf
	@mkdir -p build
	{ cat $<; echo "    cmdline: $*"; } > $@

# phony, so every make test and selfhost-test starts from a fresh disk
build/test.img: build/test-limine.conf $(IMG_DEPS)
	$(call build_img,build/test-limine.conf)

build/selfhost.img: build/selfhost-limine.conf $(IMG_DEPS)
	$(call build_img,build/selfhost-limine.conf)

# One scratch disk per block driver: 64 MiB with a GPT and one 32 MiB partition. Kept between
# builds (make test writes a sector and restores it); delete them for fresh ones.
DISKS := build/vblk.img build/ahci.img build/nvme.img build/usb.img
build/%.img:
	@mkdir -p build
	truncate -s 64M $@
	sgdisk -n 1:2048:+32M -c 1:velos-test $@ > /dev/null

# the devices every run gets; edu is a QEMU test device that checks MSI interrupts at boot. The
# screen is virtio-vga: the firmware sets a mode through its VGA side, VEL OS shows it through virtio-gpu.
# The AHCI disk goes on port 1 of the q35 controller. The boot disk ($<) comes after the
# scratch virtio disk, so it is vdb. The three network cards (virtio-net, e1000e and e1000, the
# one without MSI) sit on one hub with QEMU's user network
# (NAT, DHCP, DNS at 10.0.2.3), where 10.0.2.100:80 runs tools/http-test.sh for make test.
# SMEP and SMAP aren't in QEMU's default cpu; make test fails without them. RDRAND seeds ASLR.
QEMU_CPU := -cpu qemu64,+smep,+smap,+rdrand

QEMU_DEVICES = -device edu -vga none -device virtio-vga \
	-netdev 'user,id=slirp,guestfwd=tcp:10.0.2.100:80-cmd:sh tools/http-test.sh' \
	-netdev hubport,id=hub-slirp,hubid=0,netdev=slirp \
	-netdev hubport,id=hub-vnet,hubid=0 -device virtio-net-pci,netdev=hub-vnet,disable-legacy=on \
	-netdev hubport,id=hub-e1000e,hubid=0 -device e1000e,netdev=hub-e1000e \
	-netdev hubport,id=hub-e1000,hubid=0 -device e1000,netdev=hub-e1000 \
	-drive file=build/vblk.img,if=none,id=vblk,format=raw -device virtio-blk-pci,drive=vblk,disable-legacy=on \
	-drive file=build/ahci.img,if=none,id=ahci,format=raw -device ide-hd,drive=ahci,bus=ide.1 \
	-drive file=build/nvme.img,if=none,id=nvme,format=raw -device nvme,drive=nvme,serial=velos0 \
	-device qemu-xhci,id=xhci,p2=8 -device usb-hub,bus=xhci.0,port=1 -device usb-kbd,bus=xhci.0,port=1.1 \
	-device usb-hub,bus=xhci.0,port=1.3 -device usb-mouse,bus=xhci.0,port=1.3.2 \
	-device usb-tablet,bus=xhci.0,port=2 \
	-drive file=build/usb.img,if=none,id=usb,format=raw -device usb-storage,bus=xhci.0,port=3,drive=usb \
	-drive file=$<,if=none,id=boot,format=raw -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0

# Both sound cards: virtio-sound (its output stream only) and an HDA controller with an output codec,
# each on its own QEMU audio backend. make run plays them through $(AUDIO): PulseAudio, which WSLg
# provides (make run AUDIO=none for silence). Headless runs record each to a wav file instead, which
# make test checks.
AUDIO ?= pa
QEMU_SOUND = -device virtio-sound-pci,audiodev=snd0,streams=1 -device intel-hda -device hda-output,audiodev=snd1
QEMU_SOUND_OUT = -audiodev $(AUDIO),id=snd0 -audiodev $(AUDIO),id=snd1
QEMU_SOUND_WAV = -audiodev wav,id=snd0,path=build/virtio-snd.wav,out.frequency=48000 \
	-audiodev wav,id=snd1,path=build/hda.wav,out.frequency=48000

run: build/vel-os.img $(DISKS)
	qemu-system-x86_64 -M q35 $(QEMU_CPU) -m 2G -bios $(OVMF) -serial stdio -no-reboot -smp 4 $(QEMU_DEVICES) $(QEMU_SOUND) $(QEMU_SOUND_OUT)

run-bios: build/vel-os.img $(DISKS)
	qemu-system-x86_64 -M q35 $(QEMU_CPU) -m 2G -serial stdio -no-reboot -smp 4 $(QEMU_DEVICES) $(QEMU_SOUND) $(QEMU_SOUND_OUT)

# Boots $< headless: the kernel exits QEMU with 1 (pass) or 3 (fail) through isa-debug-exit, and
# timeout catches hangs (--foreground: run from a terminal, QEMU would be stopped for setting it up
# from a background process group). $(1): seconds to allow it; $(2): the name to report a failure under;
# $(3): the exit status expected instead of 1. The serial output also goes to build/serial.log.
define run_headless
	@timeout --foreground $(1) qemu-system-x86_64 -M q35 $(QEMU_CPU) -m 2G -bios $(OVMF) -display none \
		-chardev stdio,id=serial,logfile=build/serial.log -serial chardev:serial \
		-no-reboot -smp 4 $(QEMU_DEVICES) $(QEMU_SOUND) $(QEMU_SOUND_WAV) -device isa-debug-exit,iobase=0xf4,iosize=0x04 $(4); \
	status=$$?; \
	if [ $$status -ne $(or $(3),1) ]; then echo "$(2): FAILED (qemu exit status $$status)"; exit 1; fi
endef

# /bin/test reports to serial. Then Linux's tools check both filesystems and read what VEL OS wrote
# (tools/check-disk.sh). Each card must have played something (the kernel's audio_selftest):
# its recording has a sample that isn't silence past the 44-byte wav header. Then the disk boots again
# with "cmdline: overflow" (M26a): a kernel thread overflows its stack, which must panic (status 3)
# with "kernel stack overflow", caught by the guard page below it.
# tools/test-host.py runs beside the first boot: an SNTP server, and over QMP it plugs in a mouse
# when /bin/test asks (M26f); it ends when QEMU does.
# QMP's socket is not under build/: WSL's /mnt/c has no Unix sockets
QMP_SOCK := /tmp/velos-qmp-$(shell id -u).sock
TEST_QMP = -qmp unix:$(QMP_SOCK),server=on,wait=off
test: build/test.img build/overflow-limine.conf $(DISKS)
	sh tools/test-repo.sh $(VPKG_KEY) build/test-repo build/ports/lua/pkg
	@rm -f build/serial.log $(QMP_SOCK)
	@python3 tools/test-host.py build/serial.log $(QMP_SOCK) > build/test-host.log 2>&1 &
	$(call run_headless,900,make test,,$(TEST_QMP)) # UBSan (M26a) about doubles the time
	@for f in build/virtio-snd.wav build/hda.wav; do \
		[ -n "$$(tail -c +45 $$f | tr -d '\000' | head -c 1)" ] || { echo "make test: $$f is silent"; exit 1; }; done
	@tools/check-disk.sh $< $(ESP_MB) $(ROOT_MB)
	@mcopy -o -i $<@@1048576 build/overflow-limine.conf ::/boot/limine/limine.conf
	$(call run_headless,60,make test (the stack overflow),3)
	@grep -q 'kernel stack overflow' build/serial.log || { echo "make test: a kernel stack overflow did not panic cleanly"; exit 1; }
	@echo "make test: passed"

# M22, VEL OS rebuilds its own kernel and boots it. The first boot runs /bin/selfhost: VEL OS's
# clang builds /usr/src/vel-os and the result replaces /boot/kernel. The second boots that kernel
# with make test's command line, which runs the test suite on it. Slow: the build runs emulated
# (without KVM, very slow).
selfhost-test: build/selfhost.img build/test-limine.conf $(DISKS)
	$(call run_headless,7200,make selfhost-test (the build))
	mcopy -n -i $<@@1048576 ::/boot/kernel build/selfhost-kernel.elf
	! cmp -s build/selfhost-kernel.elf build/kernel.elf # VEL OS's build, not the one make put there
	mcopy -o -i $<@@1048576 build/test-limine.conf ::/boot/limine/limine.conf
	sh tools/test-repo.sh $(VPKG_KEY) build/test-repo build/ports/lua/pkg
	$(call run_headless,600,make selfhost-test (the tests))
	@tools/check-disk.sh $< $(ESP_MB) $(ROOT_MB) && echo "make selfhost-test: passed"

clean:
	rm -rf build
