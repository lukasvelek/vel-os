# The kernel's build, on its own so that VEL OS can rebuild its kernel (M22: make -f kernel.mk in
# /usr/src/vel-os). The Makefile includes it. It needs only make, a shell, clang and ld.lld:
# no find, so the sources are listed with make's own wildcard.
CC  := clang
LD  := ld.lld

# M44: make ARCH=aarch64 ... builds everything for that cpu, under build/aarch64
ARCH ?= x86_64
B := build$(if $(filter aarch64,$(ARCH)),/aarch64)
LD_EMULATION := $(if $(filter aarch64,$(ARCH)),aarch64elf,elf_x86_64)
KERNEL_LDS := $(if $(filter aarch64,$(ARCH)),kernel/arch/aarch64/linker.ld,linker.ld)
# no floating-point registers in the kernel: they are the programs'
CFLAGS_x86_64 := -mno-red-zone -mno-80387 -mno-mmx -mno-sse -mno-sse2
CFLAGS_aarch64 := -mgeneral-regs-only -mno-outline-atomics -mno-omit-leaf-frame-pointer

CFLAGS := --target=$(ARCH)-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
          -ffreestanding -fno-stack-check -fPIE -fno-omit-frame-pointer $(CFLAGS_$(ARCH)) \
          -fstack-protector-strong -mstack-protector-guard=global -fsanitize=undefined \
          -Ikernel/include -Ikernel -Ikernel/arch/$(ARCH) -Ikernel/lib/uacpi/include \
          -Ikernel/lib/lwip/src/include -Ikernel/net/port -MMD -MP
# M46a: a position-independent kernel; Limine relocates it to a random base (KASLR)
LDFLAGS := -m $(LD_EMULATION) -nostdlib -pie --no-dynamic-linker -z text -z max-page-size=0x1000 -T $(KERNEL_LDS)

# $(call rwildcard,dir,patterns): the files under dir, at any depth, that match
rwildcard = $(foreach d,$(wildcard $(1:=/*)),$(call rwildcard,$d,$2) $(filter $(subst *,%,$2),$d))
# the other cpu's files stay out, and off x86_64 its 32-bit Linux programs
SRCS := $(filter-out $(if $(filter aarch64,$(ARCH)),kernel/arch/x86_64/% kernel/core/linux32.c,kernel/arch/aarch64/%),$(call rwildcard,kernel,*.c *.S))
OBJS := $(patsubst %,$(B)/%.o,$(basename $(SRCS)))

# vendored code (not ours to edit) calls callbacks through pointers of a compatible-in-practice
# type (lwIP: netif_poll as a tcpip_callback_fn); UBSan's other checks stay on for it
$(B)/kernel/lib/%.o: CFLAGS += -fno-sanitize=function
$(B)/kernel/lib/monocypher/%.o: CFLAGS += -w # vendored (Argon2id, XChaCha20-Poly1305 for M36g)
$(B)/kernel/lib/lz4.o $(B)/kcov/kernel/lib/lz4.o: CFLAGS += -fno-sanitize=undefined # M65: runs for every page that goes to swap

$(B)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -mgeneral-regs-only,$(CFLAGS)) -c $< -o $@

$(B)/kernel.elf: $(OBJS) $(KERNEL_LDS)
	$(LD) $(LDFLAGS) $(OBJS) -o $@

-include $(OBJS:.o=.d) # headers each object was built from (-MMD), so changing one rebuilds them

# M36e: kernels that crash on purpose (make test-rollback): kernel.c built with -DCRASH_AT_early or -DCRASH_AT_init
$(B)/crash-%/kernel.o: kernel/core/kernel.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DCRASH_AT_$* -c $< -o $@

$(B)/kernel-crash-%.elf: $(OBJS) $(B)/crash-%/kernel.o $(KERNEL_LDS)
	$(LD) $(LDFLAGS) $(filter-out $(B)/kernel/core/kernel.o,$(OBJS)) $(B)/crash-$*/kernel.o -o $@

# M46a: the kernel for make test-fuzz, which notes what it runs (kernel/core/kcov.c). Not the vendored code, nor what
# thread_current() itself needs
$(B)/kcov/kernel/%.o: CFLAGS += -DKCOV -fsanitize-coverage=trace-pc
$(B)/kcov/kernel/lib/%.o: CFLAGS += -fno-sanitize-coverage=trace-pc -fno-sanitize=function
$(B)/kcov/kernel/lib/monocypher/%.o: CFLAGS += -w
$(B)/kcov/kernel/core/kcov.o $(B)/kcov/kernel/core/sched.o $(B)/kcov/kernel/arch/%.o: CFLAGS += -fno-sanitize-coverage=trace-pc
$(B)/kcov/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/kcov/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/kernel-kcov.elf: $(OBJS:$(B)/%=$(B)/kcov/%) $(KERNEL_LDS)
	$(LD) $(LDFLAGS) $(OBJS:$(B)/%=$(B)/kcov/%) -o $@
-include $(OBJS:$(B)/%.o=$(B)/kcov/%.d)
