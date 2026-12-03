# The kernel's build, on its own so that VEL OS can rebuild its kernel (M22: make -f kernel.mk in
# /usr/src/vel-os). The Makefile includes it. It needs only make, a shell, clang and ld.lld:
# no find, so the sources are listed with make's own wildcard.
CC  := clang
LD  := ld.lld

CFLAGS := --target=x86_64-unknown-none -std=gnu17 -O2 -g -Wall -Wextra \
          -ffreestanding -fno-stack-protector -fno-stack-check -fno-PIC \
          -mno-red-zone -mcmodel=kernel -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
          -Ikernel/include -Ikernel -Ikernel/lib/uacpi/include \
          -Ikernel/lib/lwip/src/include -Ikernel/net/port -MMD -MP
LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 -T linker.ld

# $(call rwildcard,dir,patterns): the files under dir, at any depth, that match
rwildcard = $(foreach d,$(wildcard $(1:=/*)),$(call rwildcard,$d,$2) $(filter $(subst *,%,$2),$d))
SRCS := $(call rwildcard,kernel,*.c *.S)
OBJS := $(patsubst %,build/%.o,$(basename $(SRCS)))

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

-include $(OBJS:.o=.d) # headers each object was built from (-MMD), so changing one rebuilds them
