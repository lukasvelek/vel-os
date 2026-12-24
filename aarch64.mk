# M44: what make ARCH=aarch64 needs besides the Makefile's rules, and its machine, QEMU's `virt` (UEFI firmware, then
# Limine's BOOTAA64.EFI). The Makefile includes it; make test runs test-aarch64 when an aarch64 QEMU is there.
# QEMU_AARCH64 and AARCH64_EFI name the emulator and firmware when they are not installed system-wide (Ubuntu:
# qemu-system-arm, qemu-efi-aarch64).
QEMU_AARCH64 ?= qemu-system-aarch64
AARCH64_EFI ?= /usr/share/qemu-efi-aarch64/QEMU_EFI.fd

# shortcut: the desktop, a shell and the tools; the other ports' recipes still say x86_64
PORTS_aarch64 := dash toybox zlib freetype fribidi harfbuzz mbedtls libjpeg-turbo ncurses less fonts-noto \
                 dosfstools e2fsprogs dropbear make lua gzip xz zstd tar sqlite expat libpng tree espeak-ng nano vim tmux libevent \
                 rsync wget curl file m4 pkgconf libiconv libwebp giflib sdl2 sdl2_image sdl2_net sdl_mixer sdl2_ttf git redis htop mandoc openssh-sftp

ifeq ($(ARCH),aarch64)
PORT_ENV := PORTS_DIR=$(B)/ports VELOS_ARCH=aarch64 VELOS_BUILTINS=$(CURDIR)/$(B)/builtins.a

$(B)/velos.cross-file: user/mlibc/velos.cross-file
	@mkdir -p $(dir $@)
	sed "s/x86_64-unknown-none'/&, '-Wl,-maarch64elf', '-Wno-unused-command-line-argument'/; s/x86_64/aarch64/g; s/'-fno-stack-protector'/'-fno-stack-protector', '-mno-outline-atomics'/" $< > $@

# compiler-rt's builtins, which distributions ship for their own cpu only: from the llvm port's sources
RT := build/ports/llvm/tree/compiler-rt/lib/builtins
RT_NOT := atomic% crtbegin% crtend% emutls% enable_execute_stack% eprintf% gcc_personality% os_version% trampoline_setup% \
          %bf2.c %bfsf2.c %xc3.c %xf.c %xf2.c fixxf% fixunsxf% extendxf% truncxf% fp_mode% cpu_model%
RT_SRCS = $(filter-out $(RT_NOT:%=$(RT)/%),$(wildcard $(RT)/*.c)) $(RT)/aarch64/fp_mode.c
$(CURDIR)/$(B)/builtins.a:
	@[ -d $(RT) ] || { echo "$(RT) is missing: make build/ports/llvm/installed fetches it"; exit 1; }
	@mkdir -p $(B)/rt
	for f in $(RT_SRCS); do $(CC) --target=aarch64-unknown-none -O2 -w -ffreestanding -nostdlibinc -fPIC -mno-outline-atomics -DCOMPILER_RT_HAS_FLOAT16 \
		-I$(RT) -c $$f -o $(B)/rt/$$(basename $$f .c).o || exit 1; done
	ar rcs $@ $(B)/rt/*.o

# the C++ ports here need only libc++'s headers, which are the same for every cpu
$(B)/ports/llvm/installed: | build/ports/llvm/installed
	@mkdir -p $(B)/ports
	ln -sfn ../../ports/llvm $(B)/ports/llvm
endif

test-aarch64:
	$(MAKE) --no-print-directory ARCH=aarch64 build/aarch64/vel-os.img
	sh tools/aarch64-test.sh build/aarch64/vel-os.img $(AARCH64_EFI) $(QEMU_AARCH64)

run-aarch64: # in a window
	$(MAKE) --no-print-directory ARCH=aarch64 build/aarch64/vel-os.img
	$(QEMU_AARCH64) -M virt,gic-version=3 -cpu cortex-a72 -smp 4 -m 2G -bios $(AARCH64_EFI) -nodefaults -serial stdio -no-reboot \
	  -drive if=none,format=raw,file=build/aarch64/vel-os.img,id=boot -device virtio-blk-pci,drive=boot,disable-legacy=on,bootindex=0 \
	  -device virtio-gpu-pci -device qemu-xhci -device usb-kbd -device usb-tablet -netdev user,id=n0 -device virtio-net-pci,netdev=n0,disable-legacy=on

# make test's step: skipped, with a note, on a host without an aarch64 QEMU
test-aarch64-if-there:
	@if command -v $(firstword $(QEMU_AARCH64)) > /dev/null && [ -f $(AARCH64_EFI) ]; then $(MAKE) --no-print-directory test-aarch64; \
	  else echo "test-aarch64: skipped, no $(firstword $(QEMU_AARCH64)) or $(AARCH64_EFI)"; fi

.PHONY: test-aarch64 test-aarch64-if-there run-aarch64
