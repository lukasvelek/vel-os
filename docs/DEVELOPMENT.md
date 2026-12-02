# VEL OS – Developer Guide

Status: covers M0–M10 · Last updated: 2026-12-02

This guide is the *how*: setting up, building, debugging and the rules the code
follows. The *why* (decisions, roadmap, SMP plan) is in [DESIGN.md](DESIGN.md).

## 1. Setup (WSL / Ubuntu)

```sh
sudo apt install clang lld make xorriso curl qemu-system-x86 ovmf gdb
```

Limine is not installed by hand: the first `make` downloads the latest
`limine-binary` release into `build/` and builds its host tool.

If OVMF is not at `/usr/share/ovmf/OVMF.fd`, pass its path: `make run OVMF=/path/to/OVMF.fd`.

## 2. Build and run

| Command | What it does |
|---|---|
| `make` | Builds `build/kernel.elf` and the hybrid ISO `build/vel-os.iso` |
| `make run` | Boots the ISO in QEMU with UEFI (OVMF), 4 CPUs, 2 GiB, serial on the terminal |
| `make run-bios` | Same, legacy BIOS |
| `make clean` | Deletes `build/` (Limine is downloaded again on the next build) |

Every `.c` and `.S` file under `kernel/` is picked up automatically; there is
no list of sources to edit. Each `user/<name>.c` becomes `/bin/<name>` in the initrd.

**A good boot** prints, in order: framebuffer info, `GDT and IDT loaded`,
`paging: ...`, `mm self-test passed`, `vfs self-test passed`, the 1-second sleep,
`smp test passed`, `smp stress test passed`, the `hello`/`evil` user programs (evil must be
killed), `user mode test passed`, the motd, then the shell prompt `$ `. Anything else, or a
`*** KERNEL PANIC`, is a regression. Until `make test` exists (M11, see DESIGN §7) these
boot-time self-tests in `kmain` are the test suite, so run `make run` before
every commit and check both UEFI and, now and then, BIOS.

## 3. Debugging

Serial output is the main tool: `kprintf` goes to COM1 and the screen, and
`-serial stdio` puts it in your terminal, where it can be scrolled and copied.

Add these flags to the `qemu-system-x86_64` line of `make run` as needed:

| Flags | Use |
|---|---|
| `-no-shutdown -d int` | Log every exception; stops a triple fault from rebooting silently. Noisy: timer IRQs are logged too |
| `-d int -D qemu.log` | Same, to a file |
| `-smp 1` | Rule out (or confirm) an SMP race |
| `-s -S` | Wait for gdb on port 1234 before running |

With `-s -S`:

```sh
gdb build/kernel.elf
(gdb) target remote :1234
(gdb) break kmain
(gdb) continue
(gdb) info threads        # one thread per CPU
```

The kernel is built with `-O2 -g`; for stepping through confusing code,
temporarily build that file with `-O0`.

**Reading a panic.** CPU exceptions in the kernel print the vector, error code,
RIP and registers, then stop all CPUs. Turn the RIP into a source line with
`llvm-addr2line -e build/kernel.elf <rip>` (or `addr2line`). A fault in user
mode kills only that process (`[name killed: ...]`) and the kernel keeps going.

## 4. Source tree

```
boot/limine.conf          boot menu entry
kernel/
  core/                   kmain + boot self-tests, kprintf/panic, spinlocks,
                          scheduler (threads), processes, syscalls
  arch/x86_64/            GDT/TSS, IDT + ISR stubs, per-CPU data, PIC, LAPIC/IOAPIC,
                          SMP (AP start, IPIs, TLB shootdown), user-mode entry/exit,
                          cpu.h (port I/O, MSRs, cli/sti, irq_save/irq_restore)
  mm/                     pmm (physical pages), vmm (page tables), heap (kmalloc)
  drivers/                serial, framebuffer console, PS/2 keyboard, PIT, timer
  fs/                     VFS and tarfs (the initrd)
  lib/                    string functions; flanterm (vendored terminal, don't edit)
  include/limine.h        vendored Limine protocol header (don't edit)
user/                     user programs (init, sh, ls, cat, echo, test programs); lib/: crt0 + minimal libc
initrd/                   files copied as is into the initrd (user/ programs go to /bin)
linker.ld                 kernel memory layout
```

Includes are relative to `kernel/`: `#include "core/kprintf.h"`, and
`<limine.h>` for the vendored header.

## 5. Rules for kernel code

### Boot order

`kmain` is the only place subsystems are initialised, and the order matters:

1. `cpu_init_bsp()` first – spinlocks, `kprintf` and `panic` call `this_cpu()`.
2. `serial_init()` next, so later failures can be reported.
3. `idt_init()` → `pmm_init()` → `vmm_init()` → heap usable → `sched_init()`.
4. `apic_init()` → `timer_init()` → `sti()`; `timer_sleep_ms` needs interrupts on.
5. `syscall_init()`, then `smp_init()` last (it needs the scheduler, timer and syscalls).

Header comments say what each `*_init` depends on; keep them accurate when adding one.

### Locking (SMP is on)

Every CPU runs kernel code at once, and interrupts can arrive on any CPU.

- Any state reachable from more than one thread or from an IRQ handler is
  protected by a `spinlock_t` (`= SPINLOCK_INIT`).
- Use `spin_lock_irqsave` / `spin_unlock_irqrestore` by default. Plain
  `spin_lock` / `spin_unlock` only in code that already runs with interrupts
  off (IRQ handlers, inside `schedule()`).
- Never sleep, yield or call `schedule()` while holding a lock.
- Taking a lock you already hold panics (the lock records its owner CPU).
- Spinning with interrupts off must keep serving TLB shootdowns:
  `spin_lock` does this; any other busy-wait with interrupts off must call
  `smp_tlb_flush_pending()` in its loop (see `smp.h`).
- Simple counters and flags can use `__atomic_*` builtins instead of a lock.

### Per-CPU state

- Per-CPU data lives in `struct cpu` (`percpu.h`), reached through `this_cpu()`;
  no bare globals for "current thread" and the like.
- A thread can move to another CPU at any timer tick. If code reads
  `this_cpu()` and must stay on that CPU while using the result, wrap it in
  `irq_save()` / `irq_restore()`.
- Fields used from assembly have fixed offsets: update the `#define`s at the top
  of `percpu.h` with them (the `_Static_assert`s catch mistakes).

### Memory

| API | Gives you | Notes |
|---|---|---|
| `pmm_alloc()` / `pmm_free()` | one 4 KiB physical page, **zeroed** | Physical address; use `PHYS_TO_VIRT()` to touch it |
| `kmalloc()` / `kfree()` | 16-byte aligned heap memory, **not zeroed** | Any size |
| `vmm_map()` / `vmm_unmap()` | kernel mappings | TLB shootdown is done for you. `vmm_unmap` returns the physical page; the caller frees it |
| `vmm_map_in(pml4, ...)` | mapping in a user address space | Set `PTE_USER` |
| `vmm_map_phys()` | MMIO at its HHDM address | e.g. with `PTE_PCD` for uncached |

All physical memory is mapped at the HHDM, so most kernel code never needs new
mappings: `PHYS_TO_VIRT(phys)` is enough.

### Errors

- Kernel bug or broken invariant → `panic(...)` or `kassert(cond)`. Don't try
  to limp on.
- Anything caused by user space (bad pointer, bad argument, bad syscall
  number) → return `-1` (later: an errno), never panic.
- **Never dereference a user pointer** before checking it with
  `vmm_user_readable(addr, len)`. (Full validation and safe copy helpers
  arrive in M12.)

### Known shortcuts

A deliberate simplification is marked in the code so it can be found later:

```c
// shortcut: <what is missing>, <when to fix it>
```

`grep -rn "shortcut:" kernel` lists them all. Check that list before building
on a subsystem: it says what it doesn't handle yet.

### Style

- C17 (GNU extensions allowed), 4 spaces, `#pragma once` in headers.
- Comments say *why*, or state a contract (units, who frees, what must hold
  before calling); one line where possible. Put the contract in the header.
- No SSE/FPU in kernel code (`-mno-sse`): no `float`/`double`.
- Vendored code (`lib/flanterm`, `include/limine.h`, later uACPI/lwIP/mlibc)
  is not edited; VEL OS code talks to it only through its port layer.

## 6. How to …

### Add a syscall

1. Add `#define SYS_NAME n` to `core/syscall.h` with a one-line signature
   comment. The header is also included by the user programs, so keep it
   assembly-safe (nothing outside the `#ifndef __ASSEMBLER__` block but `#define`s).
2. Add a `case` in `syscall_dispatch` (`core/syscall.c`), with the work in a
   `static sys_name()` function. Validate every user pointer first.
3. ABI: number in `rax`, arguments in `rdi`, `rsi`, `rdx` (three at most for
   now), result in `rax`. `rcx` and `r11` are clobbered by `syscall`.
4. Exercise it from a user program, including a bad-argument case (like `evil`).

### Handle a hardware interrupt

```c
static void mydev_irq(void) { /* read the device, wake whoever waits */ }
irq_register(ISA_IRQ, mydev_irq);   // for ISA IRQs 0-15 this also routes it through the IOAPIC
```

Handlers run with interrupts off; EOI is already sent by the dispatcher.
Keep them short: read the device, put data in a locked buffer, return. New IPI
or internal vectors go in `idt.h` (`IRQ_*`, raise `IRQ_COUNT`).
Shortcut for now: every device IRQ is delivered to the BSP.

### Start a kernel thread

```c
thread_create("name", entry, arg, 0);   // cr3 = 0: kernel address space only
```

Returning from `entry` (or calling `thread_exit()`) ends the thread. Stacks are
16 KiB with no guard page, so keep large buffers off the stack.

### Ask Limine for something

Add a `static volatile struct limine_*_request` with
`__attribute__((used, section(".limine_requests")))` next to the others in
`core/kernel.c`, and check that `.response != NULL` before using it.

### Add a boot self-test

Write a `static void name_selftest(void)` in `kernel.c` that uses `kassert` and
ends with `kprintf("... passed\n")`, and call it from `kmain` after the
subsystem's init. Free everything it allocates. These move into `make test`
at M11.

## 7. Workflow

- Work milestone by milestone (DESIGN §5); a commit is one working step and
  must boot with all self-tests passing.
- When a decision changes, update DESIGN.md in the same commit (or the next).
- When a new rule or "how to" appears, add it here.
