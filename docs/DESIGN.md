# VEL OS – Design Document

Status: draft · Last updated: 2026-12-01

## 1. Key decisions

| Topic | Decision | Why |
|---|---|---|
| Architecture | x86_64 | Modern target, no 32-bit legacy to migrate away from later |
| Bootloader | Limine (Limine boot protocol) | Enters the kernel already in 64-bit long mode with paging set up; same interface on BIOS and UEFI |
| Firmware | UEFI primary, hybrid ISO also boots on BIOS | Limine hides the difference; costs nothing extra |
| Kernel layout | Higher half, loaded at `0xffffffff80000000` | Required by the Limine protocol; keeps the lower half for user space |
| Kernel output | Limine framebuffer (pixels) + COM1 serial | VGA text mode (`0xB8000`) does not exist under UEFI |
| Toolchain | `clang --target=x86_64-unknown-none` (or `x86_64-elf-gcc`), `ld.lld`/`ld`, `xorriso`, `make` | clang is a cross compiler out of the box, so no toolchain build |
| Test platform | QEMU (`qemu-system-x86_64`) + OVMF for UEFI | Fast iteration, gdb support |
| Language | Freestanding C (C17) + minimal assembly | |
| Kernel architecture | Monolithic (kept modular internally) | Simplest path to a working system: subsystems call each other directly, no IPC layer to design first; fastest by default; one address space is easy to debug; most reference material (OSDev wiki, xv6) assumes it. Cost: no fault isolation between drivers, so internal interfaces are kept clean by discipline |
| SMP | Designed in from the start, enabled after user mode (M8) | Enough exists by then to exercise real concurrency; doing it before storage/VFS avoids auditing every subsystem for locking at once. See §6 |

## 2. Repository layout

```
boot/limine.conf          Limine boot menu entry
kernel/
  include/limine.h        vendored from the Limine protocol repo
  core/                   kmain, panic, kprintf
  arch/x86_64/            GDT, IDT, interrupt stubs, port I/O, CPU helpers
  mm/                     physical + virtual memory, heap
  drivers/                serial, framebuffer console, keyboard, timer
linker.ld                 kernel memory layout
Makefile                  build kernel ELF, build ISO, run QEMU
tools/                    helper scripts (e.g. fetching Limine, OVMF)
docs/                     this file
```

## 3. Boot flow

1. Firmware (UEFI or BIOS) starts Limine from the ISO.
2. Limine reads `boot/limine.conf`, loads the kernel ELF into the higher half.
3. Limine switches to long mode, sets up paging (kernel mapping + HHDM, a direct
   map of all physical memory), a stack, and answers the kernel's *requests*
   (framebuffer, memory map, HHDM offset, RSDP, modules, ...).
4. Limine jumps to `kmain()` with interrupts disabled.
5. The kernel checks `LIMINE_BASE_REVISION_SUPPORTED`, then initialises itself.

## 4. Kernel compile/link rules

- Compile: `-ffreestanding -fno-stack-protector -fno-stack-check -fno-PIC
  -mno-red-zone -mcmodel=kernel -mno-80387 -mno-mmx -mno-sse -mno-sse2 -Wall -Wextra`
  - `-mno-red-zone`: interrupts would corrupt the red zone.
  - no SSE/FPU: their state is not saved on interrupts until we add that.
- Link: `-nostdlib -static -z max-page-size=0x1000 -T linker.ld`
- No libc in the kernel; we write `memcpy`/`memset`/`memmove`/`memcmp` ourselves
  (the compiler may emit calls to them).

## 5. Roadmap

Each milestone ends with: boots in QEMU (UEFI), committed, "done when" met.

| # | Milestone | Done when |
|---|---|---|
| M0 | Toolchain (WSL): clang/lld or x86_64-elf-gcc, qemu, xorriso, OVMF, Limine binaries | `make` produces an ISO |
| M1 | First boot | `kmain` draws something on the framebuffer, then `cli; hlt` loop |
| M2 | Output | `kprintf` to serial and to a framebuffer text console (bitmap font or the Flanterm library); `panic()` |
| M3 | CPU setup | Own GDT (+ TSS), IDT, handlers for exceptions 0–31 that print registers and halt |
| M4 | Memory | Physical frame allocator from the Limine memory map; own PML4 page tables using HHDM; kernel heap (`kmalloc`/`kfree`) |
| M5 | Interrupts & time | Timer IRQ ticking and PS/2 keyboard input. Start with legacy PIC + PIT; move to LAPIC/IOAPIC (via ACPI MADT) before SMP |
| M6 | Multitasking | Kernel threads, context switch, preemptive round-robin scheduler |
| M7 | User mode | Ring 3, `syscall`/`sysret` (STAR/LSTAR/SFMASK MSRs), per-process address space |
| M8 | SMP | All CPUs started via the Limine MP request, per-CPU scheduling, IPIs, TLB shootdown (see §6) |
| M9 | Storage | Initrd as a Limine module (USTAR tar), VFS layer |
| M10 | Userland | ELF loader, `init`, shell, minimal libc |
| Later | | PCI, AHCI/NVMe, USB (xHCI), networking, real filesystem |

## 6. SMP plan

SMP is enabled at M8, but the kernel is written SMP-ready from M3 on, because
retrofitting locking into a grown kernel is far harder than writing it in.

### Rules from day one

- **Locks everywhere shared state is touched.** A `spinlock_t` API
  (`spin_lock`/`spin_unlock`, plus `_irqsave` variants) is used from the start.
  On one CPU it only disables interrupts; at M8 it becomes a real atomic lock
  without changing callers.
- **No bare globals for per-CPU state.** `current` task, run queue, idle task,
  interrupt nesting depth etc. live in a `struct cpu`, reached through
  `this_cpu()` (GS base). At first there is exactly one `struct cpu`.
- **Per-CPU resources from the start:** each CPU gets its own kernel stack,
  GDT, TSS (and IST stacks) and idle task, even while only the BSP runs.
- **LAPIC/IOAPIC before M8.** The legacy PIC/PIT from M5 is replaced by the
  LAPIC timer and IOAPIC (found via the ACPI MADT) before SMP work starts.

### M8 work items

1. Use the Limine MP request to start the application processors (APs);
   Limine handles the INIT-SIPI-SIPI sequence and the real-mode trampoline.
2. Per-AP init: load its GDT/TSS/IDT, set GS base to its `struct cpu`,
   enable and calibrate its LAPIC timer, enter its idle loop.
3. Per-CPU run queues in the scheduler (simple load balancing can come later).
4. IPIs: reschedule, TLB shootdown, panic/halt-all.
5. TLB shootdown on every page-table change that other CPUs may have cached.
6. Make `kprintf`/`panic` SMP-safe (lock the console; panic stops other CPUs).

**Done when:** all CPUs given to QEMU (`-smp 4`) report in on the console and
run threads in parallel, and a stress test of thread creation/exit plus
memory map/unmap runs without crashes or corruption.

## 7. BIOS vs UEFI notes

With Limine, the kernel sees the same environment on both. Differences that still matter:

- No VGA text mode under UEFI → always use the framebuffer.
- UEFI-only machines may lack PS/2 and legacy devices (keyboard is USB → needs an xHCI
  driver eventually). QEMU emulates PS/2, so this only matters on real hardware.
- QEMU needs OVMF firmware to test UEFI; BIOS boot works without it.
- Kernel code does not call UEFI runtime services (not planned).

## 8. Debugging

- `qemu ... -serial stdio` for serial log.
- `-no-reboot -no-shutdown -d int` to see exceptions instead of triple-fault reboots.
- `-s -S` + `gdb kernel.elf` → `target remote :1234`.
- `-smp 4` to test SMP; in gdb, `info threads` shows one thread per CPU.

## 9. Open questions

- License?
