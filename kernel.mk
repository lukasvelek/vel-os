# The kernel's build, on its own so that VEL OS can rebuild its kernel (M22: make -f kernel.mk in
# /usr/src/vel-os). The Makefile includes it. It needs only make, a shell, clang and ld.lld:
# no find, so the sources are listed with make's own wildcard.
CC  := clang
LD  := ld.lld

CFLAGS := --target=x86_64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
          -ffreestanding -fno-stack-check -fPIE -fno-omit-frame-pointer \
          -mno-red-zone -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
          -fstack-protector-strong -mstack-protector-guard=global -fsanitize=undefined \
          -Ikernel/include -Ikernel -Ikernel/lib/uacpi/include \
          -Ikernel/lib/lwip/src/include -Ikernel/net/port -MMD -MP
# M46a: a position-independent kernel; Limine relocates it to a random base (KASLR)
LDFLAGS := -m elf_x86_64 -nostdlib -pie --no-dynamic-linker -z text -z max-page-size=0x1000 -T linker.ld

# $(call rwildcard,dir,patterns): the files under dir, at any depth, that match
rwildcard = $(foreach d,$(wildcard $(1:=/*)),$(call rwildcard,$d,$2) $(filter $(subst *,%,$2),$d))
SRCS := $(filter-out kernel/arch/aarch64/%,$(call rwildcard,kernel,*.c *.S)) # aarch64.mk builds those (M44)
OBJS := $(patsubst %,build/%.o,$(basename $(SRCS)))

# vendored code (not ours to edit) calls callbacks through pointers of a compatible-in-practice
# type (lwIP: netif_poll as a tcpip_callback_fn); UBSan's other checks stay on for it
build/kernel/lib/%.o: CFLAGS += -fno-sanitize=function
build/kernel/lib/monocypher/%.o: CFLAGS += -w # vendored (Argon2id, XChaCha20-Poly1305 for M36g)
build/kernel/lib/lz4.o build/kcov/kernel/lib/lz4.o: CFLAGS += -fno-sanitize=undefined # M65: runs for every page that goes to swap

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

-include $(OBJS:.o=.d) # headers each object was built from (-MMD), so changing one rebuilds them

# M36e: kernels that crash on purpose (make test-rollback): kernel.c built with -DCRASH_AT_early or -DCRASH_AT_init
build/crash-%/kernel.o: kernel/core/kernel.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DCRASH_AT_$* -c $< -o $@

build/kernel-crash-%.elf: $(OBJS) build/crash-%/kernel.o linker.ld
	$(LD) $(LDFLAGS) $(filter-out build/kernel/core/kernel.o,$(OBJS)) build/crash-$*/kernel.o -o $@

# M46a: the kernel for make test-fuzz, which notes what it runs (kernel/core/kcov.c). Not the vendored code, nor what
# thread_current() itself needs
build/kcov/kernel/%.o: CFLAGS += -DKCOV -fsanitize-coverage=trace-pc
build/kcov/kernel/lib/%.o: CFLAGS += -fno-sanitize-coverage=trace-pc -fno-sanitize=function
build/kcov/kernel/lib/monocypher/%.o: CFLAGS += -w
build/kcov/kernel/core/kcov.o build/kcov/kernel/core/sched.o build/kcov/kernel/arch/%.o: CFLAGS += -fno-sanitize-coverage=trace-pc
build/kcov/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
build/kcov/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
build/kernel-kcov.elf: $(OBJS:build/%=build/kcov/%) linker.ld
	$(LD) $(LDFLAGS) $(OBJS:build/%=build/kcov/%) -o $@
-include $(OBJS:build/%.o=build/kcov/%.d)
