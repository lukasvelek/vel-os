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
| M8 | Storage | Initrd as a Limine module (USTAR tar), VFS layer |
| M9 | Userland | ELF loader, `init`, shell, minimal libc |
| Later | | SMP (Limine MP request), PCI, AHCI/NVMe, USB (xHCI), networking, real filesystem |

## 6. BIOS vs UEFI notes

With Limine, the kernel sees the same environment on both. Differences that still matter:

- No VGA text mode under UEFI → always use the framebuffer.
- UEFI-only machines may lack PS/2 and legacy devices (keyboard is USB → needs an xHCI
  driver eventually). QEMU emulates PS/2, so this only matters on real hardware.
- QEMU needs OVMF firmware to test UEFI; BIOS boot works without it.
- Kernel code does not call UEFI runtime services (not planned).

## 7. Debugging

- `qemu ... -serial stdio` for serial log.
- `-no-reboot -no-shutdown -d int` to see exceptions instead of triple-fault reboots.
- `-s -S` + `gdb kernel.elf` → `target remote :1234`.

## 8. Open questions

- Kernel architecture: monolithic or microkernel?
- When to add SMP?
- License?
