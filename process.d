process.o: kernel/core/process.c kernel/core/process.h \
  kernel/arch/x86_64/idt.h kernel/core/sched.h kernel/core/spinlock.h \
  kernel/core/syscall.h kernel/fs/vfs.h kernel/mm/uspace.h \
  kernel/core/elf.h kernel/core/kprintf.h kernel/arch/x86_64/cpu.h \
  kernel/arch/x86_64/fpu.h kernel/arch/x86_64/gdt.h kernel/fs/file.h \
  kernel/lib/string.h kernel/mm/heap.h kernel/mm/pmm.h \
  kernel/include/limine.h kernel/mm/vmm.h
