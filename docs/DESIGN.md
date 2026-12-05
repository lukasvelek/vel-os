# VEL OS – Design Document

Status: draft · Last updated: 2026-12-05

## 1. Key decisions

| Topic | Decision | Why |
|---|---|---|
| Architecture | x86_64 | Modern target, no 32-bit legacy to migrate away from later |
| Bootloader | Limine (Limine boot protocol) | Enters the kernel already in 64-bit long mode with paging set up; same interface on BIOS and UEFI |
| Firmware | UEFI primary; the GPT boot disk also boots on BIOS (Limine's BIOS boot partition) | Limine hides the difference; costs nothing extra |
| Kernel layout | Higher half, loaded at `0xffffffff80000000` | Required by the Limine protocol; keeps the lower half for user space |
| Kernel output | Limine framebuffer (pixels) + COM1 serial | VGA text mode (`0xB8000`) does not exist under UEFI |
| Toolchain | `clang --target=x86_64-unknown-none` (or `x86_64-elf-gcc`), `ld.lld`/`ld`, `make`; mtools, dosfstools, e2fsprogs and sgdisk build the disk image | clang is a cross compiler out of the box, so no toolchain build |
| Test platform | QEMU (`qemu-system-x86_64`) + OVMF for UEFI | Fast iteration, gdb support |
| Language | Freestanding C (C17) + minimal assembly | |
| Kernel architecture | Monolithic (kept modular internally) | Simplest path to a working system: subsystems call each other directly, no IPC layer to design first; fastest by default; one address space is easy to debug; most reference material (OSDev wiki, xv6) assumes it. Cost: no fault isolation between drivers, so internal interfaces are kept clean by discipline |
| User-space libc | Own minimal libc for M10–M11, then port mlibc (static) in M12; from M21 also shared (`ld.so`, `libc.so`) for the ports | mlibc is built for hobby kernels: one small "sysdeps" layer per OS, near-full POSIX, so software ports (M19) mostly just compile. The own libc stays small while the syscall ABI is still changing |
| TCP/IP | Vendored lwIP | Mature, small, designed to be embedded; gets M18 working without writing TCP. The kernel provides the `sys_arch` port and the NIC drivers |
| Filesystems | ext2 first (M15), then FAT32 | ext2 has Unix semantics (inodes, permissions, symlinks) that match the VFS. FAT32 follows for the ESP and USB sticks |
| SMP | Designed in from the start, enabled after user mode (M8) | Enough exists by then to exercise real concurrency; doing it before storage/VFS avoids auditing every subsystem for locking at once. See §6 |

## 2. Repository layout

```
boot/limine.conf          Limine boot menu entry
kernel/
  include/limine.h        vendored from the Limine protocol repo
  core/                   kmain, panic, kprintf
  arch/x86_64/            GDT, IDT, interrupt stubs, port I/O, CPU helpers
  mm/                     physical + virtual memory, heap
  drivers/                serial, framebuffer console, keyboard, timer, PCI + PCI drivers
  fs/                     VFS layer, ext2 (the root), FAT32 (the ESP on /boot), devfs (/dev)
  net/                    lwIP's port, the network cards as netifs, sockets
ports/<name>/             one build recipe per ported program plus its VEL OS glue (sources are fetched into build/ports)
user/                     user programs (static ELF linked against mlibc, one per .c file), installed in the root's /bin;
                          mlibc/ holds the VEL OS sysdeps, monocypher/ vendored Monocypher (for vpkg)
root/                     files copied as is into the ext2 root filesystem
linker.ld                 kernel memory layout
kernel.mk                 the kernel build (the Makefile includes it; VEL OS runs it on itself)
Makefile                  build kernel ELF, build the boot disk image, run QEMU
tools/                    helper scripts (check-disk.sh: Linux's fsck and tools check a disk after make test; port.sh builds a port from its recipe; pack.sh, repo.sh: packages and the signed repository; test-repo.sh, http-test.sh: make test's repositories and web server; velos-cc, velos-c++: the compilers for ports with their own build system)
docs/                     this file, DEVELOPMENT.md (build, debug, coding rules)
```

## 3. Boot flow

1. Firmware (UEFI or BIOS) starts Limine from the boot disk's ESP (or, on BIOS, its BIOS boot partition).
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

| # | Status | Milestone | Work | Done when |
|---|---|---|---|---|
| M0 | Done | Toolchain | WSL: clang/lld or x86_64-elf-gcc, qemu, xorriso, OVMF, Limine binaries | `make` produces an ISO |
| M1 | Done | First boot | `kmain` draws something on the framebuffer, then `cli; hlt` loop | |
| M2 | Done | Output | `kprintf` to serial and to a framebuffer text console (bitmap font or the Flanterm library); `panic()` | |
| M3 | Done | CPU setup | Own GDT (+ TSS), IDT, handlers for exceptions 0–31 that print registers and halt | |
| M4 | Done | Memory | Physical frame allocator from the Limine memory map; own PML4 page tables using HHDM; kernel heap (`kmalloc`/`kfree`) | |
| M5 | Done | Interrupts & time | Timer IRQ ticking and PS/2 keyboard input. Start with legacy PIC + PIT; move to LAPIC/IOAPIC (via ACPI MADT) before SMP | |
| M6 | Done | Multitasking | Kernel threads, context switch, preemptive round-robin scheduler | |
| M7 | Done | User mode | Ring 3, `syscall`/`sysret` (STAR/LSTAR/SFMASK MSRs), per-process address space | |
| M8 | Done | SMP | All CPUs started via the Limine MP request, per-CPU scheduling, IPIs, TLB shootdown (see §6) | See §6 |
| M9 | Done | Storage | Initrd as a Limine module (USTAR tar), VFS layer (vnodes with read/lookup/readdir ops; read-only, absolute paths, one root mount) | Kernel lists the initrd, reads `/etc/motd`, and starts the user programs from `/bin` instead of embedding them |
| M10 | Done | Userland | ELF loader, `init`, shell, minimal libc; stopgap syscalls (`spawn`/`wait`, path-based `readdir`/`read_file`, keyboard `read`) until M11 brings fds, `fork` and `execve`; user code built without SSE | `init` starts the shell from the initrd; the shell runs `ls`, `cat`, `echo` with arguments, reports exit codes, survives a killed program, and `init` restarts it after `exit` |
| M11 | Done | Processes & IPC | `fork` (copy-on-write, reference-counted pages), `execve`, `waitpid`, `exit`; per-process fd table, `pipe`, `dup2`, `open` (read-only); wait queues in the scheduler; tty line discipline (echo, Ctrl-C, Ctrl-D); basic signals (SIGINT, SIGKILL, SIGCHLD, plus SIGSEGV and SIGPIPE) with default actions and `SIG_IGN` only, since handler functions need signal frames with FPU state (M12); process groups and a foreground group for Ctrl-C; syscalls return -errno; `make test` (see §7) | Shell runs `ls \| wc` and Ctrl-C kills the foreground job; `make test` passes |
| M12 | Done | User-space hardening | FPU/SSE state saved per thread (FXSAVE, later XSAVE); every user pointer validated in syscalls; user page faults kill the process instead of the kernel; demand-zero paging; `brk`/`mmap`/`munmap`; per-thread TLS (FS base); port mlibc with VEL OS sysdeps, replacing the M10 libc | A fuzzer that sends garbage pointers and syscall numbers cannot crash the kernel; `init`, the shell and the test suite are rebuilt against mlibc and `make test` passes |
| M13 | Done | PCI & driver model | PCIe enumeration through ACPI MCFG (ECAM); MSI/MSI-X; driver registry that matches on vendor/device/class; `/dev` in the VFS (`null`, `zero`, `tty`, `fb0`) | Boot log lists every PCI device and the driver bound to it |
| M14 | Done | Block storage | virtio-blk first, then AHCI and NVMe; block cache; GPT partition parsing | All three drivers read and write sectors of a QEMU disk image |
| M15 | Done | Filesystem | ext2 (read first, then write) mounted in the VFS; root moves from the initrd to disk; `sync` and unmount at shutdown; then FAT32 (read/write, long file names) | Files created in VEL OS survive a reboot, and Linux can mount the image and read them; the boot disk's ESP mounts as FAT32 |
| M16 | Done | ACPI & time | AML interpreter (vendored uACPI, like Flanterm) for shutdown, reboot and the power button; HPET/invariant TSC calibration; RTC wall clock; `clock_gettime`, `nanosleep` | `shutdown` powers QEMU off cleanly; `date` prints the correct time |
| M17 | Done | USB | xHCI, device enumeration, HID boot-protocol keyboard and mouse, mass storage as a block device | Keyboard works with PS/2 removed (`-device qemu-xhci -device usb-kbd`) |
| M18 | Done | Networking | Vendored lwIP: `sys_arch` port (threads, semaphores, mailboxes, timers on kernel primitives); virtio-net, then e1000, as lwIP netifs; DHCP; BSD sockets syscalls mapped onto lwIP inside the kernel | Gets an address over DHCP, answers ping, and a user program fetches a page over HTTP |
| M19 | Open: no real PC yet | Real hardware & ports | Boot from a USB stick on a real UEFI PC; port existing software (e.g. Lua, DOOM); USB hubs (on many real PCs and laptops the keyboard and ports sit behind an internal hub) | Boots on at least one physical machine and runs a ported program, typed into with its own keyboard |
| M20 | Done | Security | Users and groups, ext2 permissions, `setuid`, `login`; NX, SMEP/SMAP, user-space ASLR; W^X in the kernel | An unprivileged user cannot read another user's files or crash the system |
| M21 | Done | Dynamic linking & ports | mlibc's dynamic linker (`ld.so`), shared libraries; a ports tree of build recipes (or a simple package format) | Ported programs link against a shared `libc.so`; a port builds from one recipe |
| M22 | Done | Self-hosting | Port clang and lld (one LLVM build, rather than GCC and binutils), make, git | VEL OS rebuilds its own kernel and boots the result |
| M23 | Done | Graphics | Input events (`/dev/input`); user-space window server/compositor on `/dev/fb0`, then virtio-gpu; SDL2 port | Several windowed apps run side by side; an SDL game runs |
| M24 | Done | Audio | Intel HDA and virtio-sound; simple PCM device; SDL audio backend | A ported game plays sound |
| M25 | Done | Packages (`vpkg`) | Binary packages (`.vpkg`: tar.gz with a `.PKGINFO`), the `vpkg` tool (`install`, `remove`, `list`, `update`), a static repository signed with ed25519 (vendored Monocypher), built by `make repo` from the ports tree (CI to run it); the graphical store comes in M28 (see §7, "How M25 works") | `vpkg install lua` on a running VEL OS downloads, verifies and installs Lua, `lua` runs, and `vpkg remove lua` deletes every file it installed; a package or index changed on the server is refused |
| M26a | Planned | Kernel checks & hardening | Debug checks first, so they catch bugs in the rest of M26: UBSan handlers (`-fsanitize=undefined`), a lock-order checker for DEVELOPMENT.md §5; kernel hardening after M20: guard pages under kernel stacks, `-fstack-protector` | A kernel stack overflow panics cleanly; `make test` runs with UBSan and the lock-order checker on and neither reports anything |
| M26b | Planned | Threads & timers | Threads (`clone`, real futexes, per-thread signal masks); high-resolution timers (LAPIC one-shot TSC-deadline, tickless; sleeps no longer round up to the 10 ms tick) | `pthread_create` works and SDL audio plays from its own thread; `nanosleep` of 1 ms takes about 1 ms |
| M26c | Planned | Page cache & links | Shared page cache (file pages shared between processes, a bigger block cache with writeback instead of write-through), `mmap` of files mapping cache pages (writable shared mappings too) and `ld.so` mapping libraries instead of reading them; symlinks and hard links | Every process maps the same `libc.so` pages; a `MAP_SHARED` write reaches the file; `ln` and `ln -s` work |
| M26d | Planned | Terminals | ptys (`/dev/ptmx`, `/dev/pts/N`) with the tty line discipline moved onto them; `setsid` and controlling terminals; `ioctl` (`TIOCGWINSZ`, termios, `/dev/input` ranges) | A program on a pty sees its window size and gets Ctrl-C |
| M26e | Planned | Local sockets | AF_UNIX stream sockets (paths in the VFS) with `SCM_RIGHTS` | A client connects to a running server over AF_UNIX and receives an shm fd |
| M26f | Planned | System services | USB hot plug (port change events, hubs' status endpoints, stall recovery); a small `/proc` (process list, `meminfo`, `mounts`); hashed passwords (sha512-crypt or yescrypt behind `auth.h`, before the M27 greeter); DNS server from DHCP written to `resolv.conf`, clock sync with lwIP's SNTP, `clock_settime`, a time zone for `date` | A mouse plugged in after boot works; `ps` reads `/proc`; `/etc/shadow` holds no plain-text password; `date` prints the local time after an SNTP sync |
| M27 | Planned | Desktop session by default | Terminal emulator (flanterm in user space, drawing into a wm buffer, on a pty); graphical greeter started by init instead of `/bin/login` (reuses `auth.h`, then runs `wm panel term` as the user, restarted when wm exits); "text mode" Limine entry and fallback to the text login if wm fails; a panic redraws the console over wm; panel (app list from `/usr/share/apps`, clock, window buttons, log out / reboot / shut down); `WM_SPAWN` (later AF_UNIX) to start apps from inside the session | VEL OS boots to the greeter, the user logs in, opens a terminal and apps from the panel and shuts down, never seeing the text console |
| M28 | Planned | Complete window manager & apps | Several windows per program, titles, resize, maximize/minimize, Alt+Tab, clipboard, cursor shapes; scroll wheel, USB key repeat, double-click, keyboard layouts (Czech first); fonts (libschrift or stb_truetype) and a small UI library (microui or Nuklear); virtio-gpu with its own resources (resolution change, hardware cursor); file manager, text editor, settings (resolution, layout, volume), image viewer, task manager (process list via `/proc` or a syscall), package store (a graphical front end over M25's `vpkg`) | Everyday use (files, editing, settings, installing apps) works from the desktop alone |
| M29 | Planned | Installer & laptops | Install to disk with its own ESP; ACPI battery and S3 sleep; IOMMU (VT-d) DMA protection; CPU frequency scaling; getting online: USB CDC-ECM and RNDIS Ethernet (also phone tethering) on the existing bulk transfers as a `struct nic`, and Realtek r8169 for desktops; filesystem recovery: port `e2fsck` and run it at boot when `s_state` isn't clean | Installs to and boots from a real laptop's disk and survives suspend/resume; gets online through a USB Ethernet adapter or a phone; boots cleanly after the power is cut |
| Later | Planned | | IPv6 (lwIP has it), TLS (mbedTLS, for `fetch https://`; see §11), SSH port (needs the M26f hashed passwords), SMP scalability (the global `waitq_lock` and `process_lock`, load balancing beyond stealing when idle) | |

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

### How the scheduler works

Item 3 came after M24: until then one run queue behind one `sched_lock` served every CPU.

- **Run queues.** Each CPU has its own FIFO queue and lock (`core/sched.c`) and runs it round robin
  on its 10 ms tick. `schedule()` holds its CPU's queue lock across `switch_context`; the thread
  switched to releases it, so a thread is never taken by another CPU while it is still on its stack.
- **Placement.** A new or woken thread goes to its last CPU if that one is idle, else to any idle
  CPU, else to its last CPU; an idle target gets a reschedule IPI (this CPU too, when an interrupt
  wakes a thread on an idle CPU). A CPU whose queue is empty takes the head of another CPU's
  queue, with `spin_trylock` only, so two CPUs never wait for each other's queue locks.
- **Sleeping.** One `waitq_lock` guards every wait queue and each thread's `blocked`/`wake_pending`
  fields. `wait_on` takes its CPU's queue lock before letting go of `waitq_lock` and keeps it until
  it is off the CPU, and a waker needs that queue lock to make it runnable, so no wakeup is lost.
  Lock order: subsystem locks → `waitq_lock` → a queue lock → heap/`pmm_lock`.
- **Exited threads** are freed by the next `schedule()` on the CPU they ran on.
- **Not done:** load balancing beyond stealing when idle (a busy CPU keeps a long queue while
  others are busy too), CPU affinity, priorities.

## 7. Post-M10 plan

### Why this order

- **Process model first (M11).** From here on almost everything is tested from
  user space, so the shell needs pipes, jobs and a regression suite.
- **Hardening before drivers (M12).** Each new driver and syscall adds attack
  surface. The kernel should survive bad user input before that happens.
  (If M10 builds user programs with SSE, FPU state saving moves into M10.)
- **PCI before storage, USB and network.** All three find their controllers
  over PCI and use MSI interrupts.
- **ACPI (M16) before USB and real hardware.** Real machines need AML for
  power-off and some device setup. QEMU mostly doesn't.

- **After M19: security before big software (M20).** Networking is in and
  self-hosting runs large untrusted programs, so permissions and memory
  protections come first.
- **Dynamic linking (M21) before self-hosting and graphics.** Compilers and
  GUI software expect shared libraries; static ports of them are painful.
- **Self-hosting (M22) before graphics (M23).** Once VEL OS builds itself, most
  later work can happen inside it. The two can swap without breaking anything.

- **After M24: the desktop (M26–M28).** The goal is that a user never needs the
  text console. Kernel features first (M26a–M26f), since a terminal needs ptys and late
  clients need AF_UNIX; then the smallest session that replaces the console (M27:
  terminal, greeter, panel); then everything that makes the WM complete (M28).
  The text console stays as the recovery path. No X11/Wayland compatibility for now.
- **Gaps closed.** USB hubs move into M19, because a real
  machine's keyboard often sits behind an internal hub. Getting online without a
  wired port and `e2fsck` at boot go into M29 (laptops, power loss). M26 also gets
  what the desktop and the ports depend on: the page cache and file mappings (a
  session of wm, panel, terminal and SDL apps would otherwise hold one copy of
  `libc.so` each, and the emulated kernel build takes about 37 minutes),
  high-resolution timers (smooth dragging and audio threads), symlinks, hashed
  passwords before the greeter, `/proc`, and kernel stack guards and debug checks.
- **M26 in six parts (M26a–M26f),** each one testable on its own. The debug checks and
  stack guards come first (M26a), so every later part runs under them. Threads and
  high-resolution timers (M26b) come next: SDL audio, and many ports, need threads,
  and threaded programs make the timers matter. The page cache and links (M26c) are
  the biggest kernel change and stand alone. Terminals (M26d) and AF_UNIX (M26e) are
  what M27's terminal and late clients need. M26f gathers small, independent pieces
  (hot plug, `/proc`, hashed passwords, DNS and time) that only have to land before
  M27. M26d–M26f don't depend on each other and can go in any order.
- **Packages first (M25).** The command-line part needs only M21 (shared libraries) and
  `fetch`, so nothing holds it back, and from then on new ports can reach a running system without
  a new image. An installed system (M29) has no other way to update itself. Signed indexes rather
  than TLS keep it off the "Later" TLS work. How many ports it can offer grows with M26 (threads,
  symlinks, ptys, AF_UNIX); the graphical store comes with M28's UI library.
- **Installer and laptops last (M29).** What gets installed should be the finished system: it
  boots to the desktop (M27–M28), keeps hashed passwords (M26f) and updates itself with `vpkg`
  (M25). The laptop work also builds on M26: S3 resume has to restore M26b's one-shot LAPIC
  timers, so it is written once against them; a USB Ethernet adapter or a phone is usually plugged
  in after boot (M26f's hot plug); and `e2fsck` at boot matters most once M26c's block cache writes
  back instead of through.

### Rules

- **virtio first.** Each device class gets a virtio driver before the
  real-hardware driver. virtio is small and well specified, and it separates
  bugs in the subsystem from bugs in the driver.
- **Narrow driver interfaces.** A block device exposes only
  `read/write(lba, count, buf)` and a NIC only `send/recv(frame)`. Drivers get
  IRQs through one `irq_register()` API (IOAPIC or MSI). DMA memory is
  `pmm_alloc()` pages (physical address for the device, `PHYS_TO_VIRT` for
  the CPU): every ring, queue and buffer so far fits in one page. A
  contiguous `dma_alloc()` comes when a driver needs more.
- **SMP rules from §6 still apply.** Every driver locks its state. Interrupts
  can arrive on any CPU.
- **Vendor libraries for hard specs.** uACPI (AML), lwIP (TCP/IP) and mlibc
  (user-space libc) are vendored rather than written. Each one talks to the
  kernel through one port layer (uACPI kernel API, lwIP `sys_arch`, mlibc
  sysdeps), and that layer is the only VEL OS code it touches.
- **mlibc (done in M12).** mlibc v7.0.0 is cloned at build time (pinned tag),
  built statically with the Linux ABI headers, so errno, signal and flag
  values are Linux's and the kernel uses the same numbers. Threads in user
  space still need `futex` and a `clone`-style syscall; the futex sysdeps are
  stubs (sleep 1 ms) until then.

### How M12 works

- **User memory.** Each process has a sorted list of areas (`mm/uspace.c`):
  ELF segments, the brk heap (from the end of the program up to 4 GiB), mmap
  areas (top-down below the stack) and an 8 MiB stack. Pages appear on first
  touch (demand-zero); a fault outside an area, or one that breaks its
  protection, kills the process with SIGSEGV. User allocations stop at an
  8 MiB reserve, so user space can't starve the kernel; a process is freed at
  exit, before its parent wakes.
- **FPU and TLS.** Every thread has a 512-byte FXSAVE area and an FS base, both
  switched in `schedule`. Kernel code stays SSE-free, so nothing else needs to save them.
- **Signals.** Handlers run on the user stack with a frame that holds the
  saved registers, the blocked mask and the FPU state; `sigreturn` checks
  everything it restores (user selectors, safe flags, addresses below
  `USER_LIMIT`). Handlers need `SA_RESTORER` (mlibc always sets it). Faults
  (SIGSEGV etc.) still kill without calling a handler.
- **Validation.** All user pointers go through the copy helpers, which check
  the range and fault pages in first. `user/fuzz.c` calls every syscall with
  random arguments in many children; it is part of `make test`.

### How M13 works

- **PCI.** `drivers/pci.c` finds ECAM through the ACPI MCFG table and scans
  from each segment's first bus, following PCI-to-PCI bridges. Drivers are
  listed in `drivers[]` in `pci.c`; each device goes to the first driver whose
  ids match and whose `probe` returns 0. The boot log prints every device and
  its driver.
- **Interrupts.** Devices get MSI-X (entry 0) or MSI. `irq_alloc` hands out vectors 51–82; every MSI
  goes to the BSP, like the ISA IRQs. (Legacy INTx came later, with the e1000: see How M18 works.)
- **Test devices.** QEMU's `edu` device (added to every QEMU run) and the q35
  default NIC (e1000e) have stub drivers that only make the device raise one
  interrupt, which proves MSI and MSI-X. `make test` fails if either does not bind.
  (M18 replaced the e1000e stub with a real driver; MSI-X is now proven by its traffic.)
- **/dev** is `fs/devfs.c`, mounted over the initrd's empty `/dev` (the only
  mount point so far): `null`, `zero`, `tty` and `fb0` (the boot framebuffer's
  raw bytes, readable, writable and seekable). Devices ignore the open mode;
  regular files are still read-only (`EROFS`).

### How M14 works

- **Block layer.** `drivers/block.c` keeps the list of block devices: disks
  (`vda`, `sda`, `nvme0n1`) and their GPT partitions (`vda1`, `nvme0n1p1`). A
  partition is a `block_dev` with no driver ops, only a parent and a start
  sector. `block_read`/`block_write` check the range, map a partition onto its
  disk and go through the cache.
- **Cache.** 64 sector-sized entries keyed by (disk, LBA), least recently used
  replaced first, each with a busy flag so disk I/O never happens under a
  spinlock. Writes go through to the disk at once, so nothing needs `sync`
  (M15 kept it that way; it grew to 256 entries and multi-sector runs).
- **GPT.** `block_register` reads the primary header at LBA 1 and checks its
  signature and both CRC32s (header and entry table) before registering
  partitions. The backup header is not read. UEFI firmware repairs a broken
  primary GPT from the backup before we boot; BIOS does not.
- **Drivers.** virtio-blk (modern virtio-pci only), AHCI (ATA disks; ATAPI
  ports such as the QEMU CD are skipped) and NVMe (namespace 1, one I/O queue
  pair). Each one runs one command at a time per disk (`block_begin` /
  `block_wait` / `block_end`), copies data through one bounce page, and is
  woken by its MSI/MSI-X handler.
- **Testing.** Every QEMU run gets three 64 MiB scratch disks
  (`build/{vblk,ahci,nvme}.img`, GPT with one partition, made by `sgdisk`). In
  test mode the kernel writes a pattern to each partition's first sector,
  reads it back past the cache, and restores it.

### How M16 works

M16 was done before M15: nothing in it needs a filesystem. M15 added unmounting to the power-off path.

- **uACPI** 7.0.0 is vendored in `lib/uacpi` (unmodified; `VERSION` says where from) and built
  with the kernel. `arch/x86_64/uacpi_port.c` is its kernel API and the only file that includes
  it. Tables map at their HHDM address and are never unmapped; PCI config space goes through
  `pci_config()` (ECAM, present devices or not); semaphores are wait queues (timed waits yield
  in a loop); deferred work (GPE methods, Notify) runs in order on one `acpi-work` thread.
  The static tables the kernel needs before AML (MADT, MCFG, HPET, FADT) are still read by `acpi.c`.
- **Power.** `acpi_aml_init()` (after `pci_init`) loads and initialises the namespace, enables
  GPEs and installs the power-button fixed event; the button starts a thread that powers off.
  `acpi_poweroff()` is S5 (`_PTS`, then SLP_TYP/SLP_EN). `acpi_reboot()` writes the FADT reset
  register, then falls back to the keyboard controller and a triple fault. User space gets
  them through `reboot(RB_POWER_OFF / RB_AUTOBOOT)` (`/bin/shutdown`, `/bin/reboot`); only root
  may call it (M20).
- **Time.** `timer_ns()` reads the TSC, calibrated against the HPET for 20 ms in `timer_init`
  (tick resolution if there is no HPET). The TSC is assumed constant-rate and in sync across
  CPUs; the boot log says whether CPUID reports it invariant (QEMU TCG does not, but its TSC is
  steady). The SCI and the scheduler still run on the 100 Hz LAPIC tick.
- **Wall clock.** `rtc_init()` reads the CMOS RTC once (BCD or binary, 12/24 h, the FADT's
  century register if any), assumes it holds UTC, and `CLOCK_REALTIME` is that plus `timer_ns()`.
  No `clock_settime`, no time zones (`date` prints UTC).
- **Sleeping.** `SYS_NANOSLEEP(ns, *left)` replaces the old millisecond sleep and reports the
  time left when a signal interrupts it. Sleeps still end on a tick, so they round up to 10 ms.
- **Testing.** `make test` fails if uACPI cannot load the namespace; `user/test.c` checks the
  clocks, nanosleep (timing, EINTR with time left, bad arguments) and `date`. Powering off can't
  be checked from inside `make test` (it ends through isa-debug-exit); `shutdown`, `reboot`
  and QEMU's `system_powerdown` were checked by hand.

### How M15 works

- **Boot disk.** `make` builds `build/vel-os.img`: GPT with the ESP (FAT32, 64 MiB: Limine,
  `/boot/kernel`, `limine.conf`), the root (ext2, 128 MiB, 4 KiB blocks, made by `mkfs.ext2 -d`
  from `root/` plus the user programs) and a BIOS boot partition for Limine's BIOS stage.
  The initrd and tarfs are gone. The image is rebuilt only when an input changes, so what VEL OS
  writes to it survives reboots until then.
- **Finding the disk.** Limine's executable-file response gives the GPT disk and partition
  GUIDs it booted from. The partition with that GUID mounts on `/boot` (FAT32); the first ext2
  partition on the same disk mounts as `/`. Each `block_dev` keeps its GPT partition GUID.
- **VFS.** Vnodes are reference counted: `vfs_lookup` returns a reference, `vfs_put` drops it,
  and an open file holds one. New ops: `write`, `truncate`, `create` (files and directories),
  `unlink` (files and empty directories; `EBUSY` on a mount point), `put` and `unmount`.
  Syscalls: `mkdir`, `unlink` (with `AT_REMOVEDIR` for rmdir), `ftruncate`, and `open` with
  `O_CREAT`/`O_EXCL`/`O_TRUNC`/`O_APPEND` and access modes. No rename or symlinks yet.
- **ext2** (`fs/ext2.c`): revision 0 and 1, any block size, direct and 1–3 level indirect
  blocks, linear directories (an `htree` directory is read linearly and its index flag cleared
  on change). Unknown incompat features refuse to mount; unknown ro_compat ones mount read-only.
  A file unlinked while open is freed at its last reference.
- **FAT32** (`fs/fat.c`): long file names (UTF-8 in, UCS-2 on disk) and generated `~N` short
  names; names compare case-insensitively. A node is identified by its directory entry's disk
  offset. FAT12/16 are not supported. The FSInfo free count is set to unknown on mount.
- **Locking.** Each mounted filesystem has one sleeping mutex (`struct mutex`, `core/sched.h`),
  held across its disk I/O.
- **Shutdown.** No write-back cache, so nothing to `sync`: `vfs_unmount_all()` (power off,
  reboot, and the end of `make test`) marks ext2 clean (`s_state`) and clears the FAT dirty bit.
- **Testing.** `make test` boots a fresh `build/test.img`; `user/test.c` creates, writes,
  appends, truncates, lists and removes files and directories on `/tmp` (ext2) and `/boot`
  (FAT32), and leaves one file on each. Then `tools/check-disk.sh` runs `e2fsck -fn` and
  `fsck.fat -n` on the image and reads those files back with `debugfs` and `mtype`.
  Booting a used disk a second time and BIOS boot were checked by hand.

### How M17 works

- **xHCI** (`drivers/xhci.c`): takes the controller from the firmware (USB legacy support
  capability), resets it, and sets up the device context array (plus the scratchpad pages it
  asks for), a command ring and one event ring segment, each a page. MSI-X/MSI on interrupter 0.
  Every ring is a page of 256 TRBs closed by a link TRB. Each root port with a device is reset
  once at boot and the device enumerated: Enable Slot, Address Device, endpoint 0's packet
  size fixed from the first 8 bytes of the device descriptor (Evaluate Context), the first
  configuration read and set. The first interface a class driver claims gets the device.
- **Transfers** (`drivers/usb.h`): `usb_control`, `usb_bulk` (one TD at a time per endpoint;
  the caller sleeps until its transfer event) and `usb_poll` (an interrupt IN endpoint queued
  again after every report, whose callback runs in the IRQ). One controller spinlock guards
  the rings and the event ring.
- **HID** (`drivers/usb_hid.c`): boot protocol, idle 0. Keyboard reports turn new key presses
  into characters for the tty (US layout, Shift, Ctrl), like PS/2. Mouse reports (3 bytes:
  buttons, dx, dy) queue for `/dev/mouse`, which returns whole reports and never blocks.
- **Mass storage** (`drivers/usb_storage.c`): bulk-only transport, SCSI READ/WRITE(10) on
  LUN 0 through a bounce page; the disk is `usb0` (partitions `usb0p1`, ...).
- **Not done:** hubs (M19 added them), hot plug, stall recovery (a halted endpoint stays halted), key repeat,
  32-bit-only controllers. PS/2 still works; with no i8042 (`-M q35,i8042=off`) its init no
  longer spins.
- **Testing.** Every QEMU run gets `qemu-xhci` with `usb-kbd`, `usb-mouse` and `usb-storage`
  on `build/usb.img` (since M19 the keyboard and mouse sit behind hubs). `make test` checks the xHCI binds, one keyboard and one mouse are found,
  and writes and reads back a sector on `usb0p1`; `/bin/test` reads the empty `/dev/mouse`.
  Typing with PS/2 removed (QEMU monitor `sendkey`) and mouse reports (`mouse_move`) were
  checked by hand.

### How M18 works

- **lwIP** 2.2.1 is vendored in `lib/lwip` (unmodified: `src/core`, `src/api`, the Ethernet
  layer and the headers; `VERSION` says where from) and built with the kernel. Its port is
  `net/port/` (`lwipopts.h`, `arch/cc.h`, `arch/sys_arch.h`, and tiny `string.h`/`stdlib.h`/`stdio.h`
  for the few libc names it wants) plus `net/sys_arch.c`: kernel threads, semaphores and mailboxes
  on wait queues, mutexes on `struct mutex`, `SYS_ARCH_PROTECT` as a nesting spinlock. Timed waits
  use `wait_on_until` (new in `sched.c`: the timer tick wakes sleepers whose deadline passed; uACPI's
  timed semaphores use it too). Memory comes from the kernel heap, not static pools. API calls take
  lwIP's core lock instead of messaging its `tcpip` thread. Its `errno` is per thread (`thread_errno`).
- **Cards** (`net/net.c`, `net/net.h`). A driver's probe registers a `struct nic`: a MAC and
  `send`/`recv(frame)`, nothing lwIP-specific. `net_init` (after `pci_init`) starts lwIP with
  127.0.0.1, makes each card a netif (`en1`, `en2`, ...: lwIP numbers all netifs, `lo0` first), and
  starts DHCP; a thread per card moves received frames into lwIP. The first card with an address
  is the default route; the boot log prints each address as it arrives.
- **Drivers.** virtio-net (modern only; 16 receive and 16 send buffers of 2 KiB; the handshake and
  queue setup are now shared with virtio-blk in `drivers/virtio.c`), the Intel 82574 (e1000e,
  legacy descriptors, 32 each way) and the original e1000 (82540EM), added after M24 to the same
  driver (`e1000e.c`; it differs in the EEPROM register layout, has no IVAR and no MSI).
- **Legacy INTx**, for the e1000. `pci_enable_irq` falls back to the device's interrupt pin when it
  has neither MSI-X nor MSI, and records it; once uACPI has loaded the namespace (and `_PIC(1)` has
  told the firmware we use the IOAPIC), `pci_route_intx` swizzles the pin through each bridge up
  to the root bus, looks it up in the root bridge's `_PRT` (a GSI, or a link device whose `_CRS`
  gives one) and routes that GSI to the device's vector on the BSP, level triggered and active low
  unless `_CRS` says otherwise. The boot log prints `pci ...: INTA is GSI n (level, active low)`.
  Only the first root bridge's `_PRT` is read, and a line two devices share is refused (each needs
  its own vector until handlers can be chained).
- **Sockets** (`net/socket.c`, syscalls 35–45). A socket is an open file (`read`/`write` are
  `recv`/`send`) holding an lwIP socket. AF_INET only: TCP, UDP and raw IP (`ping`); addresses are
  Linux's `sockaddr_in`. Every lwIP socket is non-blocking: a call that would block waits in the
  kernel in 100 ms `lwip_poll` slices, so a signal (Ctrl-C, SIGKILL) ends any wait. lwIP's own waits
  can't be cut short. `poll` works on sockets; other files count as ready. Not there yet:
  `setsockopt`/`getsockopt`, `sendmsg`/`recvmsg`, SIGPIPE, close-on-exec, IPv6.
- **Names.** mlibc resolves them itself: `/etc/hosts`, then DNS to the server in
  `/etc/resolv.conf` (QEMU's 10.0.2.3; a fixed file, not taken from DHCP yet). mlibc also needs
  `/etc/services` to find the DNS port, so a two-line one ships.
- **Programs.** `/bin/ping` (a raw ICMP socket) and `/bin/fetch http://host[:port]/path` (HTTP/1.0).
- **Testing.** Every QEMU run puts the three cards (virtio-net, e1000e, e1000) on one hub with QEMU's
  user network (DHCP, NAT, DNS); its `guestfwd` runs `tools/http-test.sh` for each connection to
  10.0.2.100:80. `make test` checks that all three cards get an address within 10 s; `user/test.c`
  covers TCP and UDP over 127.0.0.1, `poll`, a signal ending a blocked `accept`, bad arguments, `ping`
  of the gateway and of every card (a ping between the cards crosses the hub one way: lwIP picks the
  first card on the subnet for the request, and the answer leaves on the card that got it, so each
  of the others receives through its interrupt and sends), and `fetch` of the test page. The fuzzer
  now covers the socket calls. Fetching a real site by name and booting with only one card were
  checked by hand.

### How M19 works

The ports and USB hubs are done; M19 stays open until VEL OS boots on a real PC.

- **USB hubs** (`drivers/xhci.c`, added after M24): an interface of class 9 makes a device a hub.
  The controller is told so with a Configure Endpoint command that changes only the slot context
  (hub flag, number of ports, and for a high-speed hub its TT think time); a USB 3 hub first gets
  `SET_HUB_DEPTH`. Every port is powered, and after the hub's power-good time plus 100 ms each
  connected one is reset (`SET_FEATURE(PORT_RESET)`, polled for its change bit) and its device
  enumerated like one on a root port, with the route string (4 bits per tier, 5 tiers), the root
  port and, for a low- or full-speed device below a high-speed hub, that hub's slot and port (its
  transaction translator) in the slot context. The log names a device by its path, `usb: port 5.3.2: ...`.
  Only what is plugged in at boot: the hub's status endpoint isn't polled, so no hot plug (M26f).
  QEMU's `usb-hub` is full speed, so the TT and USB 3 paths are untested.

- **Ports** (`Makefile`, "Ports"). Each port is fetched pinned into `build/ports` (a release
  tarball or a git commit, like Limine and mlibc), built with `PORT_CFLAGS` (the user-program flags,
  warnings off: the sources are never edited) and linked with `PORT_LINK` like a user program, into
  `/bin`. VEL OS glue lives in `ports/<name>/`. M21 turned the Makefile rules into recipes.
- **Lua** 5.4.7, every source but `luac.c`, built with `LUA_USE_C89` (no `isatty`, `popen` or
  `dlopen`). `os.rename` fails (no rename syscall).
- **DOOM**: doomgeneric (pinned commit `e257a09`) plus `ports/doom/doomgeneric_velos.c`. It draws its
  640x400 picture centred on `/dev/fb0`, a row per `lseek`/`write`, and reads keys from `/dev/kbd`.
  The WAD is not in the repo (`*.wad` is ignored): put one in `root/` and run
  `doom -iwad /freedoom1.wad`. Its config and save games use relative paths, so they fail quietly.
- **/dev/fbinfo**: four `uint32_t`s, width, height, pitch and bpp, read once (there is no `ioctl`).
- **/dev/kbd** (`drivers/kbd_raw.c`): raw key events for programs that need key releases. Bytes are
  scancode set 1: `0xE0` before an extended key, bit 7 set on release. PS/2 passes its bytes through;
  USB boot reports are turned into the same codes by comparing each report with the last one. While
  `/dev/kbd` is open, keys skip the tty, so Ctrl-C does not reach the program. Reads never block.
- **Testing.** `make test` runs a Lua script (floats, `error`/`pcall`, tables, file I/O) and checks
  `/dev/fbinfo` and an empty `/dev/kbd`. DOOM was checked by hand in QEMU. For hubs, every QEMU run
  puts the USB keyboard behind a `usb-hub` and the mouse behind a second hub on that one (two
  tiers); `make test` checks two hubs, one keyboard and two mice (mouse, tablet) bind.

### How M20 works

- **Users.** Each process has real, effective and saved user and group ids (`struct cred`,
  `core/process.h`) and a umask (022 at boot); fork copies them. Uid 0 is root and passes every
  check. `setuid`/`setgid` follow POSIX: root sets all three ids, anyone else only the effective
  one, back to the real or saved id. No supplementary groups yet. The kernel's own threads act as root.
- **Permissions.** Every vnode has `mode` (07777), `uid` and `gid`; ext2 keeps them in the inode
  (with Linux's high 16 bits of the ids), FAT has none (everything is root's, 0755), devfs keeps them
  in memory. `vfs_permitted` checks rwx for owner, group or others. Looking up a path needs x on
  every directory (one we can't search reads as missing, `ENOENT`); creating or removing needs w+x
  on the directory, and a sticky directory (`/tmp`, 1777) only lets the owner remove a file. `open`
  checks r/w, `execve` x. `chmod` is for the owner or root, `chown` for root; a new owner drops the
  setuid and setgid bits.
- **setuid programs.** `execve` of a file with the setuid (setgid) bit sets the effective uid (gid)
  to the file's owner (group); the saved ids follow.
- **Root only:** `reboot`, raw sockets (so `ping`), signalling other users' processes (Linux's
  rule: the sender's real or effective uid must match the target's real or saved uid).
  `kill(-1)` signals every process the caller may signal but init and itself.
- **sudo.** `/bin/sudo` (setuid root, 4755) runs a command fully as root for members of group
  `wheel` (`/etc/group`; `user` is one) who type their own password; so `sudo shutdown`.
- **Login.** init (root) runs `/bin/login`, which checks `/etc/passwd` and `/etc/shadow` (0600,
  plain-text passwords for now), hands `/dev/fb0`, `/dev/kbd` and `/dev/mouse` (root's, 0600, at
  boot) to the user, drops to their ids and starts their shell. Accounts: `root`/`root`,
  `user`/`user` (home `/home/user`). The tty can turn echo off (`SYS_TTY_ECHO`, behind
  `tcsetattr`'s `ECHO`). The disk image gets its owners and modes from `debugfs` after `mkfs.ext2`
  (`set_perms` in the Makefile), since `mkfs.ext2 -d` copies the build machine's.
- **Memory protection.** Every cpu sets EFER.NXE, CR0.WP (read-only pages hold in ring 0 too) and,
  if the cpu has them, SMEP and SMAP (QEMU needs `-cpu qemu64,+smep,+smap`; `make test` fails
  without them). Kernel code touches user memory only between `user_access_begin`/`end` (stac/clac):
  the copy helpers, file reads and writes into user buffers, socket send/receive and signal frames.
  Such a region may sleep, so `switch_context` saves RFLAGS per thread; interrupt entry clears AC
  and `syscall` masks it. W^X in the kernel: each kernel section is mapped with only the rights
  it needs (since M4), and `vmm_map_in` refuses a writable, executable kernel page.
- **ASLR.** Per `execve`: the stack top moves down by up to 256 MiB, the brk heap starts up to
  256 MiB past the program, and mmap's top moves down by up to 1 TiB. User programs are static `ET_EXEC`
  files and stay where they were linked; ports are PIE and move too (M21). Randomness is
  RDRAND, or the TSC through splitmix64 without it; AT_RANDOM uses it too.
- **Testing.** `make test` checks the protections from a root process and from a child that dropped
  to uid 1000 (files, `/etc/shadow`, `/tmp`, kill, reboot, raw sockets), a setuid copy of `/bin/id`,
  NX on the stack and in mmap memory, and that two runs of a program get different addresses. The
  fuzzer runs as uid 1000.

### How M21 works

- **Loading.** `execve` takes `ET_EXEC` and `ET_DYN` files (`core/elf.c`). A PIE program loads at a
  random page up to 256 MiB above 4 MiB. A program with `PT_INTERP` also gets its interpreter (it must
  be `ET_DYN` with no interpreter of its own, and executable by the caller) in the mmap area, and
  starts there. The auxv adds `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_BASE`, `AT_ENTRY` and
  `AT_SECURE` (set for setuid and setgid programs, so `ld.so` ignores `LD_LIBRARY_PATH` and `LD_PRELOAD`).
- **mlibc** is built both ways (`-Ddefault_library=both`): `libc.a` for the user programs, which
  stay static so `init`, `login` and the shell don't depend on the dynamic linker, and `ld.so` +
  `libc.so` in `/lib` for the ports. `ld.so` reserves each library's range with `mmap(PROT_NONE)`
  (`MLIBC_MMAP_ALLOCATE_DSO`, so libraries move with the mmap area), maps its segments read-write
  over it, `read`s them in (no file mappings yet) and `mprotect`s them.
- **mprotect** (`SYS_MPROTECT`, `uspace_mprotect`): every page in the range must be mapped (`ENOMEM`).
  Present pages get the new rights at once; one made writable is marked copy-on-write, since it may
  be shared since a fork, and `PROT_NONE` clears the PTE's user bit.
- **Ports tree.** One recipe per port, `ports/<name>/recipe`: shell variables for the pinned source
  (a git commit, or a tarball with its sha256), the source directory, files to skip and extra
  flags. `tools/port.sh` fetches once per version, builds every `.c` file plus the glue next to
  the recipe as PIE, and links against `libc.so` into `/bin/<name>`. The Makefile finds the recipes.
- **Not done:** `dlopen` from ports (`ld.so` supports it, nothing uses it yet), file mappings (the
  libraries are read, not shared, so each process has its own copy), symbol versioning, a package
  format (the recipes build from source at image build time; M25 added one).
- **Testing.** `make test` checks `mprotect` (read-only and `PROT_NONE` faults from user space and
  the kernel, copy-on-write after a fork, making code executable, bad arguments) and that two runs
  of `lua` put both lua's own code and `libc.so`'s data at different addresses, besides the
  existing Lua checks. DOOM was checked by hand.

### How M22 works

- **Compiler: clang and lld**, not GCC and binutils: the kernel is already built with
  `clang --target=x86_64-unknown-none` and `ld.lld`, and one LLVM build gives both. `ports/llvm`
  builds in two cmake steps: libc++, libc++abi and libunwind for VEL OS (static), then clang and lld
  against them, with LLVM's threads off (VEL OS has none) and only the X86 target. VEL OS gets
  `/usr/bin/clang`, `/usr/bin/ld.lld` (real files: there are no symlinks) and clang's headers in
  `/usr/lib/clang/21/include`. clang finds them from its own path, which `dladdr` gives it: `ld.so`
  names the program after `AT_EXECFN`, now its absolute path rather than `argv[0]`.
- **VEL OS is not Linux to its ports.** `tools/velos-cc` compiles for `x86_64-linux-musl` (for the
  driver's unix defaults) with `__linux__` undefined and mlibc's headers, and links a PIE against
  `libc.so`. Ports with their own build system (configure, make, cmake) use it through a `build()`
  in their recipe. Where a port assumes something about every unix that mlibc lacks, a glue header
  next to the recipe fills it in (`ports/llvm/include`); the sources stay untouched.
- **What compilers and make need from the kernel:** a working directory per process (`chdir`,
  `getcwd`, relative paths everywhere), `rename` (ext2), `access`, `fcntl` (close-on-exec,
  `O_APPEND`), `pread`/`pwrite`, `pipe2`/`dup3`, `stat` with device, inode, link count and times,
  read-only and private file mappings (copied in at `mmap` time), up to 16384 arguments
  (256 KiB) to `execve`, `#!` scripts (one level, one argument, as on Linux) and `getrandom` (RDRAND).
- **Ports:** GNU make (`/usr/bin/make`), dash (`/bin/dash`, the shell for scripts and make; VEL OS's
  own `/bin/sh` stays the login shell), zlib (a static library for git) and git (`/usr/bin/git`
  alone: its built-in commands need no other files; no http remotes, threads or Perl).
- **Self-hosting.** The kernel build lives in `kernel.mk`, which the Makefile includes and which
  needs only make, a shell, clang and ld.lld (no `find`: make's wildcard lists the sources). Every
  image carries it with `kernel/` and `linker.ld` in `/usr/src/vel-os`; `/bin/selfhost` (a dash
  script) runs `make -f kernel.mk -j4` there and writes `build/kernel.elf` over Limine's
  `/boot/kernel` on the ESP (`/boot/boot/kernel` in VEL OS, which mounts the ESP on `/boot`), so
  the next boot runs the kernel VEL OS built. make's `-j` needs no `pselect` (it is built without:
  SIGCHLD interrupts its read instead) and no named pipes (`--jobserver-style=pipe`). The root filesystem grew to 1 GiB for it.
- **Not done:** threads (`pthread_create` fails), symlinks and hard links, `setsid`, writable
  shared mappings, `statvfs`, file mappings that share pages (each `mmap` copies), message catalogs
  (`catopen` fails), C++ in VEL OS (clang can compile it, but libc++ is not installed there).
- **Testing.** `make test` checks the new calls (working directory, `rename` cases, close-on-exec,
  `access` as another user, `pread`/`pwrite`, file `mmap`, 4000 arguments, `#!`, `getentropy`),
  `mkdir -p`, make running recipes with dash, a git commit, and clang plus ld.lld building a
  freestanding file with clang's own headers. `make selfhost-test` is the milestone's own check:
  VEL OS builds its kernel, the image's `/boot/kernel` is then not the host's build, and that kernel
  boots and passes the whole test suite.

### How M23 works

- **`/dev/input`** (`drivers/input.c`, replaces M19's `/dev/kbd` and USB `/dev/mouse`): Linux's
  `struct input_event` (`struct sys_input_event`): `EV_KEY` with Linux key codes (set-1 scancodes
  for plain keys, a table for `0xE0` ones) and `BTN_LEFT/RIGHT/MIDDLE`, `EV_REL` `REL_X/Y` or
  `EV_ABS` `ABS_X/Y`, then `EV_SYN`. PS/2 keys and USB boot keyboards and mice feed it, and USB
  pointers that only speak the report protocol: a small report-descriptor parser (`usb_hid.c`)
  finds their buttons, X and Y. That is QEMU's `usb-tablet`, which follows the host's pointer
  without grabbing it; its absolute positions are scaled to screen pixels (Linux gives device units
  and their range by `ioctl`, which VEL OS lacks). Reads are whole events and never block; while it
  is open, keys skip the tty (as `/dev/kbd` did). login gives it to the console's user.
- **Shared memory** (`fs/shm.c`): `SYS_SHM(size)` gives an fd of zeroed pages (at most 64 MiB),
  allocated up front; `mmap(MAP_SHARED)` maps them all at once with `PTE_SHARED`, which fork doesn't
  turn copy-on-write and `mprotect` keeps writable. `fstat` gives its size. It is the only shared
  writable memory there is (no shared file or anonymous mappings).
- **Nonblocking pipes:** `pipe2(O_NONBLOCK)` and `F_SETFL` make reads and writes `EAGAIN` instead
  of waiting; a nonblocking write of up to a pipe's size goes in whole or not at all, so messages
  never tear. Other files still ignore `O_NONBLOCK`.
- **`poll` waits for pipes and `/dev/input`:** files can have a `poll` op (pipes and `/dev/input`
  do; without one a file is always ready). Whatever such an op looks at calls `poll_notify`, which
  wakes every sleeping `poll`; a generation counter makes sure none misses a change between looking
  and sleeping. With sockets among the fds, the other files are only looked at between lwIP's
  100 ms slices.
- **The console steps aside:** while `/dev/fb0` is open the kernel console only updates its text
  grid (flanterm doesn't draw); closing it redraws the whole console.
- **virtio-gpu** (`drivers/virtio_gpu.c`, QEMU's `-vga none -device virtio-vga`, the default now):
  one 2D resource backed by the framebuffer Limine set up (its own physical memory), shown on
  scanout 0. Everything still draws into that memory; a kernel thread sends the changed rows to the
  host every 16 ms (`screen_changed`, called by `/dev/fb0` writes and the console). Without it (std
  VGA, real PCs) the framebuffer is shown directly, as before.
- **The window server** (`user/wm.c`, protocol in `user/wm.h`, `<velos/wm.h>` for ports): `wm prog
  args + prog args ...` starts each program with fd 3 its window's pixels (screen-sized shm), 4 events
  from wm, 5 requests to it, 6 acks from it (pipes). A client draws into its buffer and writes
  `{width, height}` to present it; the first present opens the window. wm copies the picture and
  acks, and `wm_present` waits for the ack, so the client never draws into what wm is reading and
  frames don't tear. wm sleeps in `poll` on `/dev/input` and the request pipes. It composites into a back
  buffer and writes only the changed rows to `/dev/fb0`: background, windows bottom to top, each
  with a title bar (blue when on top) and a close box, then the pointer. Clicking raises a window,
  dragging its bar moves it, the close box sends `WM_CLOSE`; keys go to the top window and pointer
  events (window coordinates, buttons) too. Ctrl+Alt+Backspace quits; wm ends when its last client
  does. `user/paint.c` is the example client.
- **SDL2** (`ports/sdl2`, 2.32.10, a static `libSDL2.a`): our `SDL_config.h` and one file,
  `SDL_velosvideo.c`, a video driver that takes the dummy driver's bootstrap slot, so SDL's sources
  are untouched. The window surface is the shm buffer itself (one window per program), updating it
  presents, `/dev/input` codes map through SDL's Linux scancode table. Only the software renderer;
  it is made the default so programs asking for an accelerated one get it. Audio was SDL's dummy
  driver until M24; joysticks, threads and `dlopen` are off. Ports link it with the recipe's `libs=`.
- **DOOM** now uses doomgeneric's own SDL backend (`doomgeneric_velos.c` is gone): `wm doom -iwad
  /doom/doom.wad`, a window beside the others. Keys only: doomgeneric's SDL backend ignores the
  mouse. It takes minutes to start in QEMU without KVM: its texture setup is slow on an emulated
  CPU (4 KiB reads of the WAD take well under a millisecond).
- **Shortcuts:** a panic while wm runs isn't drawn (the console is paused); no PS/2 mouse; one
  window per program; HID devices with several reports (report IDs) aren't supported (devices
  behind hubs are since M19's hub support).
- **Testing.** `make test` checks `/dev/input` (empty, non-blocking, root's), that the tablet binds
  (two USB mice), shm (bad sizes, `MAP_SHARED` only, a forked child's writes), nonblocking pipes,
  `poll` on pipes and `/dev/input`, `wm /bin/test --wm-client N` (a 32x24 window whose pixels must
  all reach the screen; twice side by side) and `wm sdltest` (the same through SDL's renderer).
  DOOM beside paint and dragging windows with the tablet were checked by hand.

### How M24 works

- **One format.** Every card plays 48 kHz, 16-bit signed little-endian stereo, the format virtio-sound,
  HDA codecs and SDL all handle; programs that want another rate get SDL's converter. No mixing in the
  kernel: `/dev/dsp` has one stream (two writers interleave their periods).
- **The audio layer** (`drivers/audio.c`): each card plays from a ring of 8 one-page periods (21 ms
  each, 171 ms in all). Writers fill the periods in ring order; a full one goes to the driver's `play`,
  and the driver's IRQ calls `audio_done` when it has been played, which zeroes it (so a card that runs
  past the last full period plays silence) and wakes writers. A driver sees only `play(period)` and
  reports `audio_done` in the same order; the ring's pages are its DMA buffers.
- **`/dev/dsp`** (devfs) is the first card registered; it is root's 0600 at boot and login gives it to
  the console's user, like the screen. `write` waits for a free period (a signal ends the wait), or
  with `O_NONBLOCK` (at open or by `fcntl`) takes what fits and is `EAGAIN` when the ring is full. The
  last close pads the period being filled with silence and plays it. Opening it without a card is
  `ENXIO`. No `ioctl`, so no format or ring size to set and no position to read.
- **virtio-sound** (`drivers/virtio_snd.c`): output stream 0 is set up once at boot (checked to take
  the format, `SET_PARAMS`, `PREPARE`, `START`) and stays running. Each period goes to the tx queue as a
  header, the page and a status; QEMU hands it back once played. Three descriptors a period and the
  16-entry queues of `virtio.c` allow 5 in flight; later periods wait in the driver.
- **HDA** (`drivers/hda.c`, any class 04/03 controller): the probe resets the controller, sends codec
  verbs over CORB/RIRB (polled; the RIRB response flag must be set and cleared for QEMU to keep
  going), and in the first codec with an audio function group routes every connected output pin (line
  out, speaker, headphones) to a DAC: a depth-limited search through the connection lists, selecting
  inputs on selectors and pins and unmuting the amps on the way at 0 dB, with EAPD on where a pin has
  it. The DACs take stream tag 1, the first output stream descriptor, whose buffer descriptor list is
  the ring itself (one entry per period, each interrupting). An interrupt means the entry was read,
  which can be before the codec played it, so the stream stops one silent period after the last
  queued one, and the next `play` resets it and restarts it there with the list rotated so that
  period is entry 0. Periods done are counted from the position register, and at least one per
  interrupt (on some chips the position lags).
- **SDL** (`ports/sdl2/SDL_velosaudio.c`, in the dummy audio driver's slot like the video driver):
  SDL has no threads here, so there is no audio thread. The driver opens `/dev/dsp` non-blocking, and
  the video driver's `PumpEvents` (every `SDL_PollEvent`, so every frame of a game) calls
  `VELOS_PumpAudio`, which runs the program's callback, converted by SDL if need be, for as long as the
  card takes more (the pattern of SDL's emscripten driver). A paused device writes nothing.
- **SDL_mixer** (`ports/sdl_mixer`, 2.8.1, a static `libSDL2_mixer.a`): its mixer and effects, WAV,
  AIFF and VOC sounds; the only music format is WAV (MIDI needs instrument patches, the others their
  libraries). DOOM is built with `FEATURE_SOUND` and doomgeneric's SDL sound code: its sound effects
  play through it. No music: DOOM gives SDL_mixer MIDI, which it refuses ("Error loading midi").
- **Make.** Every QEMU run gets both cards: `virtio-sound-pci` (output stream only) and `intel-hda`
  with `hda-output`, each on its own audio backend. `make run` plays through PulseAudio (WSLg has it;
  `AUDIO=none` for silence); headless runs record each card to `build/virtio-snd.wav` and `build/hda.wav`.
- **Not done:** recording (virtio-sound's input stream, HDA inputs), other formats and rates, volume
  control, jack sensing (HDA plays on every output pin at once), several cards at once (only the
  first is `/dev/dsp`), HDA's real-hardware quirks (Intel's TCSEL and snoop bits, widget power states,
  connection-list ranges), and SDL audio for programs that never pump events.
- **Testing.** In test mode the kernel plays two bursts of a 750 Hz tone on each card and checks every
  period is played at about the real rate (the second burst starts HDA mid-ring); `make test` then
  checks that neither recording is silent. `user/test.c` checks `/dev/dsp` (root's 0600, kept from
  other users, `O_NONBLOCK` filling the ring then `EAGAIN`, `EFAULT`, a blocking second of sound taking
  about a second, a signal ending a waiting write) and `wm sdltest` now also plays a second at
  22050 Hz mono through SDL, whose callback must run at the card's pace. DOOM's sound effects were
  checked in a recording.

### How M25 works

- **Format.** `name-version.vpkg` is a gzipped USTAR tar. It starts with `.PKGINFO`, `key = value`
  lines: `name`, `version` (upstream version plus a `-N` package revision), `depends` (one line per
  package, names only, no version ranges) and `desc`; the rest are the files, relative to `/`, owned
  by root, 0755 under `bin`, `lib`, `usr/bin` and `usr/libexec` and 0644 elsewhere, as in the image.
  No directories (vpkg makes them) and no install scripts: a port that needs setup ships the result.
- **Building.** Each recipe has `version=`, `desc=` and optionally `depends=` (`sdl_mixer` needs
  `sdl2`). After `tools/port.sh` builds a port, `tools/pack.sh` packs its `build/ports/<name>/root`
  into `build/ports/<name>/pkg` (the `.vpkg`, its `.PKGINFO` and its file list), as part of every
  `make`. Packing is a separate step rather than `PKG=1` in `port.sh` (the plan), whose `build()`
  ports end inside the recipe.
- **Repository.** Static files, no server code: the packages, an `index` with one entry per package
  (its `.PKGINFO` plus `size` and `sha512`, entries separated by empty lines) and `index.sig`, the
  index's raw 64-byte ed25519 signature. `make repo` (`tools/repo.sh`) makes it in `build/repo` and
  signs with OpenSSL (`openssl pkeyutl -sign -rawin`) using `VPKG_KEY`: `build/vpkg.key`, made on the
  first build, unless the builder passes its own. Every image trusts the public half of the key it
  was built with (`/etc/vpkg.pub`, 64 hex digits) and gets `VPKG_REPO` in `/etc/vpkg.conf` (`repo =
  URL`). The default is `http://10.0.2.100/repo`, which QEMU's guestfwd sends to
  `tools/http-test.sh`, which serves `build/repo`: `make repo` then `make run` and `vpkg install`
  works against the host's own packages. The public repository is CI's job, still to be set up:
  build every recipe, `make repo VPKG_KEY=<its secret key> VPKG_REPO=<its URL>`, upload `build/repo`.
- **Trust.** `vpkg install` and `vpkg update` fetch `index` and `index.sig` (through `/bin/fetch`,
  plain HTTP) into `/var/cache/vpkg` and keep the index only if the signature checks against
  `/etc/vpkg.pub`; there is no fallback to an older index. A downloaded package must have the size
  and SHA-512 the index gives (SHA-512 rather than the plan's SHA-256: Monocypher's ed25519 needs it
  anyway, so there is nothing more to vendor), and its `.PKGINFO` must name the same package and
  version. Monocypher 4.0.2 (BSD/CC0, `monocypher.c` plus the optional `monocypher-ed25519.c` for
  RFC 8032 signatures) is vendored in `user/monocypher`; gzip is the zlib port's `libz.a`, linked
  into the static `/bin/vpkg`.
- **Installing.** `install` resolves `depends` from the index (depth first, a cycle is an error) and
  installs whatever isn't installed in the index's version, dependencies first; an installed one in
  another version is upgraded. A first pass over the tar checks every name (relative, no `.` or `..`
  parts, files and directories only, setuid and group or other write bits dropped) and refuses a
  file that already exists and isn't this package's own (the base system's or another package's). The
  second writes each file to `<path>.vpkg-new` and renames it into place, so a power cut never leaves a
  half-written binary, then deletes the files an old version had and the new one doesn't. The record
  is `/var/lib/vpkg/<name>/PKGINFO` and `files` (one absolute path per line), written the same way.
  `remove` refuses a package an installed one depends on, deletes its files and every directory that
  leaves empty. `update` upgrades every installed package whose version differs from the index's (no
  version ordering: the repository is the truth). `list` needs no root; the rest do (`sudo vpkg ...`).
- **Base image.** The Makefile copies each port's `.PKGINFO` and file list into the image's
  `/var/lib/vpkg/<name>`, so the image's ports are installed packages that `update` can upgrade and
  `remove` can delete.
- **App store, in M28.** A graphical front end over `vpkg` (list, search, install, remove).
  Packages with a GUI app ship an entry in `/usr/share/apps`, the list M27's panel reads, so
  installed apps appear there without extra steps.
- **Not done:** version ranges and conflicts, install scripts, several repositories, third-party
  uploads (the repository holds only packages built from this tree), delta updates, HTTPS, key
  rotation (a new key needs a new image), the CI that builds and hosts the public repository, and a
  journal (the record is written after the files: a power cut mid-install leaves files no package
  owns).
- **Testing.** `make test` first runs `tools/test-repo.sh`, which signs three repositories in
  `build/test-repo` with the build's key: `good` (the lua package plus made-up `deptest`, which
  depends on `deplib`, and `clash`, which holds `/etc/motd`), `bad-pkg` (a package changed after
  signing) and `bad-index` (the index changed). `user/test.c` checks that `vpkg list` shows the
  image's ports, that a user can't remove one, that `vpkg remove lua` deletes `/bin/lua` and `vpkg
  install lua` brings it back from the repository and it runs, a dependency pulled in, a package
  others need kept, removal leaving no directories behind, `/etc/motd` not overwritten, and the
  changed package and index refused.

### Automated testing (from M11)

`make test` boots the test disk image headless in QEMU with a test `init`. The test init
runs a suite of user programs and prints `PASS`/`FAIL` to serial, then exits
QEMU through `isa-debug-exit`. Every milestone after M11 adds its tests there,
so earlier milestones don't break silently.

## 8. BIOS vs UEFI notes

With Limine, the kernel sees the same environment on both. Differences that still matter:

- No VGA text mode under UEFI → always use the framebuffer.
- UEFI-only machines may lack PS/2 and legacy devices; their keyboard is USB, which the
  xHCI driver (M17) handles. QEMU emulates PS/2 as well.
- QEMU needs OVMF firmware to test UEFI; BIOS boot works without it.
- Kernel code does not call UEFI runtime services (not planned).

## 9. Debugging

- `qemu ... -serial stdio` for serial log.
- `-no-reboot -no-shutdown -d int` to see exceptions instead of triple-fault reboots.
- `-s -S` + `gdb kernel.elf` → `target remote :1234`.
- `-smp 4` to test SMP; in gdb, `info threads` shows one thread per CPU.

## 10. Known shortcuts

Every `// shortcut:` comment in VEL OS's own code (`grep -rn "shortcut:" kernel user ports`, vendored code left out),
collected on 2026-12-05: 99 in all. Each says what is missing and when to fix it. The code is the
source of truth: when a shortcut is fixed or added, update this list in the same commit.

### CPU, interrupts and ACPI

| Where | Shortcut |
|---|---|
| `kernel/arch/x86_64/apic.c:172` | xAPIC (MMIO) only; firmware that leaves x2APIC on needs the MSR interface |
| `kernel/arch/x86_64/apic.c:286` | every IRQ goes to the BSP; spread them over CPUs once there are busy devices |
| `kernel/arch/x86_64/idt.c:124` | the signal always kills, even if the process has a handler for it; deliver it as a signal when a program needs to catch SIGSEGV. |
| `kernel/arch/x86_64/idt.h:23` | handlers get no argument, so a driver with several devices looks them up by irq; add a void * when one needs it |
| `kernel/arch/x86_64/percpu.c:57` | without RDRAND this is the timestamp counter through splitmix64, which an attacker can guess; seed a real generator (RTC, interrupt timing) if that matters |
| `kernel/arch/x86_64/uacpi_port.c:180` | one ACPI interrupt (the SCI, an ISA IRQ) is all uACPI asks for on PCs; a table when there are more |
| `kernel/arch/x86_64/uacpi_port.c:200` | the IOAPIC uses ISA defaults (edge, active high) unless the MADT overrides the IRQ; the SCI is level/active low, and firmware (QEMU too) gives it an override |
| `kernel/arch/x86_64/uacpi_port.c:259` | GPE work should run on CPU 0 (firmware SMI bugs); the worker runs wherever it is scheduled |
| `kernel/arch/x86_64/uacpi_port.c:366` | only the first root bridge's _PRT, so only bus 0 (pci.c swizzles devices behind bridges onto it); a second host bridge needs its own, like pci.c's scan |
| `kernel/arch/x86_64/usermode.S:21` | no protection against an NMI or machine check right here, before swapgs. |

### Processes, scheduler and syscalls

| Where | Shortcut |
|---|---|
| `kernel/core/elf.c:72` | every page is read in at execve, so a big program is slow to start and uses its whole size in memory; map pages from a page cache on first touch once there is one |
| `kernel/core/process.c:447` | polls each tick; only kmain waits this way, for init |
| `kernel/core/process.c:826` | no ucontext_t for SA_SIGINFO handlers; add one when a program needs it |
| `kernel/core/process.c:859` | every default action that isn't "ignore" ends the process (no stop/continue) |
| `kernel/core/sched.c:15` | no guard page, an overflow silently corrupts the heap; add one with per-thread mappings |
| `kernel/core/syscall.c:321` | only pipes and /dev/dsp honour O_NONBLOCK; other files still block |
| `kernel/core/syscall.c:523` | the file is copied in, so a shared mapping would not write back: refused if writable |
| `kernel/core/syscall.c:552` | SEEK_CUR read the offset before taking the lock; a read or write by another process sharing the file in between is lost from the result |
| `kernel/core/syscall.c:779` | sleeps end on a timer tick, so they last at least ns rounded up to 10 ms; a timer queue would wake on time |

### Memory

| Where | Shortcut |
|---|---|
| `kernel/mm/heap.c:12` | first-fit linked list, O(n) per call; replace with a slab allocator when it shows up in profiles |
| `kernel/mm/pmm.c:56` | bootloader-reclaimable memory stays used (it holds our stack and limine's responses) reclaim it once we have our own stack and copied what we need |
| `kernel/mm/pmm.c:165` | two cpus can both pass the check; the reserve absorbs that |
| `kernel/mm/uspace.c:215` | no shared anonymous memory (it needs a page cache); SYS_SHM instead |
| `kernel/mm/uspace.c:228` | ignores the address hint |
| `kernel/mm/uspace.c:245` | the file is read in now, page by page (a copy, so later writes to the file don't show); map pages from a page cache on first touch once there is one |
| `kernel/mm/vmm.c:110` | 4 KiB pages only; use 2 MiB pages if boot gets slow with lots of RAM |
| `kernel/mm/vmm.c:383` | emptied page tables stay until the process exits |

### Storage and block layer

| Where | Shortcut |
|---|---|
| `kernel/drivers/ahci.c:194` | a 32-bit-only HBA panics if the pages land above 4 GiB; add a low-memory allocator then |
| `kernel/drivers/ahci.c:217` | the port stays in ports[] and its pages allocated |
| `kernel/drivers/ahci.c:249` | no BIOS/OS handoff (BOHC); firmware that keeps the HBA needs it on real hardware |
| `kernel/drivers/block.c:16` | pages are mostly empty with 512-byte sectors |
| `kernel/drivers/block.c:164` | no write-back; add dirty entries and a flush if writes get too slow |
| `kernel/drivers/block.c:196` | no timeout; a device that never answers hangs its caller (make test's timeout catches it) |
| `kernel/drivers/block.c:267` | the backup header at the end of the disk is never read |
| `kernel/drivers/nvme.c:238` | stays in ctrls[] with its pages and irq; the controller is left idle |
| `kernel/drivers/nvme.c:252` | any queue pages already allocated stay allocated |
| `kernel/drivers/usb_storage.c:14` | no reset recovery; a stalled endpoint ends the device's use until reboot |
| `kernel/drivers/usb_storage.c:126` | names stop making sense past usb9 |
| `kernel/drivers/usb_storage.c:134` | endpoints already configured stay configured |
| `kernel/drivers/virtio_blk.c:120` | the pages and irq stay allocated |

### USB and input

| Where | Shortcut |
|---|---|
| `kernel/drivers/keyboard.c:66` | arrows, alt etc. ignored; handle when the shell needs them |
| `kernel/drivers/usb_hid.c:16` | no key repeat (USB keyboards leave it to the host), no caps lock or keypad; add them when the shell needs them |
| `kernel/drivers/usb_hid.c:148` | scaled to screen pixels: Linux says the range by ioctl, which we lack |
| `kernel/drivers/usb_hid.c:158` | devices with report IDs (several reports) are refused; parse them when one needs it |
| `kernel/drivers/xhci.c:16` | no hot plug (port change events and hubs' status endpoints are ignored), no stall recovery (a halted endpoint stays halted); M26f adds them. |
| `kernel/drivers/xhci.c:184` | one command at a time, which holds while only boot-time enumeration issues them |
| `kernel/drivers/xhci.c:467` | an unclaimed device keeps its slot and pages |
| `kernel/drivers/xhci.c:471` | the slot stays enabled, with its rings and contexts |
| `kernel/drivers/xhci.c:623` | our pages may be above 4 GiB |
| `kernel/drivers/xhci.c:687` | stays in ctrls[] (the irq handler may still look at it), halted, with its pages |
| `kernel/drivers/xhci.c:709` | pages already allocated stay allocated |

### PCI, timers, display, sound and network cards

| Where | Shortcut |
|---|---|
| `kernel/drivers/console.c:72` | flanterm doesn't say which rows it drew |
| `kernel/drivers/e1000e.c:234` | the pages and the struct stay allocated |
| `kernel/drivers/hda.c:18` | no jack sensing, widget power states or Intel's TCSEL/snoop quirks; the M29 laptops (the comment in the code ends here) |
| `kernel/drivers/hda.c:165` | an entry marking a range of nodes is taken as the single node it names |
| `kernel/drivers/hda.c:297` | stays claimed if the probe fails |
| `kernel/drivers/pci.c:108` | scans only from the first bus of each segment, so a second host bridge's root bus is missed; fine on QEMU and PCs with one |
| `kernel/drivers/pci.c:160` | no legacy port 0xCF8 access; every PCIe machine (and QEMU q35) has an MCFG |
| `kernel/drivers/pci.c:305` | a line shared by two devices would need a list of handlers per irq; refused |
| `kernel/drivers/pci.c:337` | the irq stays allocated; nothing gives irqs back yet |
| `kernel/drivers/timer.c:53` | without an HPET the clock stays at tick resolution; calibrate against the PIT when a machine needs it |
| `kernel/drivers/timer.c:65` | a 32-bit HPET counter wraps after ~40 s at QEMU's 100 MHz, far longer than this loop |
| `kernel/drivers/timer.c:83` | a TSC that is not invariant changes speed with CPU power states, and TSCs are assumed in sync across CPUs; both hold on QEMU and modern PCs |
| `kernel/drivers/virtio_gpu.c:134` | the page and irq stay allocated |
| `kernel/drivers/virtio_net.c:79` | assumes the device finishes sends in order (QEMU does, at once), so a slot is free once fewer than QSIZE are outstanding; track free descriptors if a device reorders |
| `kernel/drivers/virtio_net.c:134` | the pages, the struct and the irq stay allocated |
| `kernel/drivers/virtio_snd.c:140` | the pages and irq stay allocated, and a second card can't bind |

### Filesystems and files

| Where | Shortcut |
|---|---|
| `kernel/fs/devfs.c:197` | only /dev/dsp looks at it |
| `kernel/fs/ext2.c:125` | bookkeeping writes (counts, bitmap bits) only log an I/O error; a fsck fixes what is left. Propagate them if disks start failing for real |
| `kernel/fs/ext2.c:780` | symlinks, devices, fifos and sockets are listed but can't be opened; add them when the VFS has symlinks |
| `kernel/fs/ext2.c:800` | walks from the start for every entry, so listing is quadratic; fine for small directories, keep a position in the open file if big ones show up |
| `kernel/fs/ext2.c:1157` | leaks the half-made fs; only a broken disk gets here |
| `kernel/fs/fat.c:369` | no times for stat |
| `kernel/fs/fat.c:555` | "." and ".." in subdirectories are not followed (they would need the parent's entry, not just its cluster); paths from the VFS don't need them yet |
| `kernel/fs/fat.c:775` | long entries already written stay behind without their short entry; a reader ignores them and fsck.fat removes them. Only a full or failing disk gets here |
| `kernel/fs/file.c:81` | O_APPEND reads the size, then writes; two writers appending to one file at once can land on the same offset. Move the append into the filesystem's lock if that matters |
| `kernel/fs/file.c:131` | devices ignore the access mode (a read-only /dev/null can be written) |
| `kernel/fs/file.c:166` | stops at a NUL byte in the data; fine for text |
| `kernel/fs/file.h:32` | one wait queue for everything, so every change wakes every poll; fine for a few pollers |
| `kernel/fs/vfs.c:85` | no supplementary groups, a user is only in their own group; add setgroups when /etc/group needs it |
| `kernel/fs/vfs.c:157` | a directory we may not search reads as missing (ENOENT, not EACCES); return the error if a program needs it |

### Networking

| Where | Shortcut |
|---|---|
| `kernel/net/net.c:121` | link state is not watched; a card is assumed plugged in |
| `kernel/net/socket.c:83` | SOCK_CLOEXEC is accepted and ignored, there is no close-on-exec yet |
| `kernel/net/socket.c:163` | no SIGPIPE on a closed connection, as if MSG_NOSIGNAL was always set |
| `kernel/net/socket.c:268` | with sockets among them, other files are only looked at between slices |
| `kernel/net/sys_arch.c:38` | TSC-seeded xorshift, guessable; DHCP ids, ports and TCP sequence numbers need no more until TLS (later) |

### User space, mlibc and ports

| Where | Shortcut |
|---|---|
| `user/auth.h:37` | /etc/shadow holds plain-text passwords, protected only by its mode (0600, root); store crypt() hashes once mlibc has crypt |
| `user/mlibc/sysdeps.cpp:114` | processes have one thread, so nobody else can change *pointer or wake us; wait briefly and report a spurious wakeup. Add a real futex call with threads. |
| `user/mlibc/sysdeps.cpp:167` | no symlinks yet, so AT_SYMLINK_NOFOLLOW changes nothing |
| `user/mlibc/sysdeps.cpp:287` | only the console's foreground process group, which job control needs; no termios |
| `user/mlibc/sysdeps.cpp:305` | echo is the only terminal setting (login turns it off for the password); the rest reads back as a canonical, signal-generating line discipline and can't be changed |
| `user/mlibc/sysdeps.cpp:358` | no record locks; every lock is granted (one process at a time uses a file so far) |
| `user/mlibc/sysdeps.cpp:479` | AT_EACCESS is ignored (the real ids are checked) |
| `user/mlibc/sysdeps.cpp:535` | no resource accounting; wait4 callers get the struct unchanged |
| `user/mlibc/sysdeps.cpp:603` | accept4 can't make a non-blocking socket; close-on-exec doesn't exist yet |
| `user/vpkg.c:514` | the record is written after the files, so a power cut mid-install leaves files no package owns (installing again then refuses them); write a journal first once that matters |
| `user/wm.c:185` | what failed halfway stays open; wm starts few programs, once |
| `ports/llvm/include/nl_types.h:2` | there are no catalogs, catopen always fails; drop this once mlibc has them |
| `ports/sdl2/SDL_velosaudio.c:6` | a program that never pumps events (no window) plays nothing; threads would fix it |

## 11. Suggested additions

Proposals from a review of this document and the shortcuts in §10 (2026-12-05). None is decided yet:
when one is taken up, move it into the roadmap (§5) and delete it here. The page cache, high-resolution
timers, symlinks, hashed passwords, `/proc`, kernel hardening and checks and the network and time
fixes moved into M26; filesystem recovery and getting laptops online into M29; packages (`vpkg`) into M25; USB hubs into M19,
where they are done. The roadmap now has a status column.

### Not on any milestone yet

- **A crash screen with a symbolized backtrace.** Real machines often have no COM1, and reading a
  panic now needs serial plus `addr2line`. Embed a symbol table (second link pass) and have
  `panic` draw the backtrace on the framebuffer; this fits M27's "a panic redraws the console".
- **Sound mixing, in M28.** `/dev/dsp` has one stream and two writers interleave. A desktop needs a
  mixer, in a small user-space sound server or in the kernel. Shortcut: `SDL_velosaudio.c:6`.
- **HTTPS for `fetch`.** `fetch` speaks only HTTP/1.0 on port 80 and refuses any URL that isn't
  `http://`; nothing in the tree does TLS (git is built with `NO_CURL` and `NO_OPENSSL` too). It
  needs: an mbedTLS port; `fetch` taking `https://` (port 443, the handshake over the socket it
  already opens); a CA bundle in the image (`/etc/ssl/certs/ca-certificates.crt`); a strong random
  source, since the TSC-seeded xorshift (shortcut `sys_arch.c:38`) is not enough for TLS (RDRAND/RDSEED
  behind a `getrandom` syscall); and a right clock for certificate dates (the RTC, or M26f's SNTP).
- **Chromium, as a milestone after M28.** Most of the work is in the kernel and mlibc, and
  M26b (threads, futexes, high-resolution timers), M26c (shared and writable file mappings,
  symlinks), M26e (AF_UNIX with `SCM_RIGHTS`, which Mojo IPC runs on) and M26f (`/proc/self`) are
  prerequisites. Not on the roadmap yet:
  - `poll` with real readiness for pipes and sockets and no 64-fd limit, ideally `epoll` and
    `eventfd`: Chromium's message loop sleeps on fds, and "other files count as ready" makes it spin.
  - `socketpair`; `setsockopt`/`getsockopt` (`SO_ERROR` for non-blocking connects, `TCP_NODELAY`,
    `SO_REUSEADDR`); `accept4` with `SOCK_NONBLOCK`/`SOCK_CLOEXEC` (shortcut `sysdeps.cpp:603`).
  - Memory: large cheap `PROT_NONE` reservations committed later (V8's pointer-compression cage
    alone reserves 4 GiB per process), frequent RW/RX `mprotect` flips, `madvise(MADV_DONTNEED/FREE)`.
    Check the mmap area fits several such reservations per process.
  - Smaller calls: `sigaltstack`, `sched_yield`, `gettid`, `uname`, `getrlimit`/`setrlimit`,
    `getrusage`, `fsync`/`fdatasync`, `flock`, `statfs`, `ioctl(FIONREAD)`, `readlink("/proc/self/exe")`.
  - Fonts (`.ttf` files and a `fonts.conf`; Chromium bundles FreeType and fontconfig) and 4 GB of
    RAM in QEMU.

  Chromium side: cross-build from WSL (100+ GB disk, hours), never on VEL OS. Target "Linux" with an
  mlibc sysroot rather than a new `target_os`, patching glibc assumptions (Alpine's musl patches
  are the template); `is_component_build=false`, `use_ozone=true`, and glib, dbus, udev, ALSA,
  PulseAudio, CUPS, GTK, Qt and Kerberos off (check flag names against the pinned release). Run with
  `--no-sandbox --no-zygote` (the Linux sandbox needs seccomp-bpf and namespaces) and stub the raw
  `syscall(__NR_...)` calls in the sandbox, crash reporting and tcmalloc. Graphics through a new
  Ozone platform for wm (start from Ozone's headless platform: windows on SYS_SHM buffers,
  `/dev/input` events, cursor), software rendering only (`--disable-gpu`). TLS and DNS come with it
  (BoringSSL, its own resolver reading `resolv.conf`), so this doesn't wait on mbedTLS.

  Done when, in order: `content_shell --headless --dump-dom http://example.com` prints the page's
  HTML (threads, IPC, network and V8 work, no graphics); content_shell shows a page in a wm window
  and links can be clicked; then the full `chrome` binary. If the goal is just a browser, NetSurf
  (C, framebuffer frontend, no JS engine) or WPE WebKit are far smaller ports.

### Process and docs

- **CI.** Run `make test` headless on every push (about 2 minutes), with the ports' build
  directory cached (LLVM alone takes about an hour).
- **License (§12).** Everything vendored (Limine, lwIP, uACPI, mlibc, flanterm) is BSD or MIT, so
  BSD-2 or MIT fits. The image also ships GPL programs (git, make, DOOM): add a third-party license
  notice and treat the pinned recipe sources as the source offer.

## 12. Open questions

- License?
