# VEL OS – Developer Guide

Status: covers M0–M27 · Last updated: 2026-12-12

This guide is the *how*: setting up, building, debugging and the rules the code
follows. The *why* (decisions, roadmap, SMP plan) is in [DESIGN.md](DESIGN.md).

## 1. Setup (WSL / Ubuntu)

```sh
sudo apt install clang lld gcc g++ make xorriso curl qemu-system-x86 ovmf gdb git meson ninja-build cmake gdisk dosfstools mtools e2fsprogs openssl tzdata python3 python3-jsonschema python3-jinja2 patch lbzip2 pkgconf flex bison gperf xxd libpng-dev zlib1g-dev
```

Limine is not installed by hand: the first `make` downloads the latest
`limine-binary` release into `build/` and builds its host tool. The same goes
for mlibc: the first `make` clones the pinned release into `build/mlibc-src`,
builds it with meson and installs headers, `libc.a`, `libc.so`, `ld.so` and `crt1.o` into
`build/sysroot` (a minute or two; later builds only rebuild what changed).

The ports' recipes are the submodule `ports/`: `git submodule update --init` after a clone without `--recurse-submodules`.
`make PREBUILT=release` takes them built. Without that the first `make` also builds the ports, LLVM (clang and lld for VEL OS) the biggest: about an hour
on 12 cores. On WSL keep the port builds off `/mnt/c`, which is many times slower: put
`export PORTS_DIR=$HOME/velos-ports` in your shell profile (see "Add a port").

If OVMF is not at `/usr/share/ovmf/OVMF.fd`, pass its path: `make run OVMF=/path/to/OVMF.fd`.

## 2. Build and run

| Command | What it does |
|---|---|
| `make` | Builds `build/kernel.elf` and the boot disk `build/vel-os.img` (GPT: FAT32 ESP + ext2 root) |
| `make run` | Boots the disk in QEMU with UEFI (OVMF), 4 CPUs, 2 GiB, virtio-gpu, a USB tablet (the mouse works without grabbing it), virtio-sound and HDA played through PulseAudio (`make run AUDIO=none` for silence), serial on the terminal. Try `wm paint + doom -iwad /doom/doom.wad` (Ctrl+Alt+Backspace leaves wm) |
| `make run-bios` | Same, legacy BIOS |
| `make test` | Builds a fresh `build/test.img` (kernel cmdline `test`), boots it headless and runs `/bin/test` twice; passes only if every check passes, the second run leaks no pages, both sound cards' recordings (`build/*.wav`) aren't silent, and Linux's fsck and tools accept the disk afterwards (`tools/check-disk.sh`); then boots the disk again with cmdline `overflow`, where a kernel stack overflow must panic cleanly (M26a). About 15 minutes (UBSan, M26a, about doubles it; the build-tool checks of M47b run in the first pass only); times out after 1500 s. The serial output of the last boot is in `build/serial.log` |
| `make selfhost-test` | M22: VEL OS rebuilds its own kernel and boots it. Boots a fresh `build/selfhost.img` (cmdline `selfhost`), where `/bin/selfhost` builds `/usr/src/vel-os` with VEL OS's clang and installs the kernel on `/boot`; checks it differs from the host's build, then boots it with `make test`'s command line and checks the disk as `make test` does. Slow: the build is emulated, about 37 minutes without KVM; times out after 2 hours |
| `make test-powercut` | M45c: boots `build/vel-os.img` with `powercut` (`/bin/test --powercut` writes, renames and removes files in `/root/powercut`), kills QEMU `CUT` seconds (3) after its first `fsync`, boots again with `powercheck`: the root must mount with its journal (replayed if a transaction was cut), what was synced must be there, no file may have another's blocks and no complaint, the files must read back, and Linux's `e2fsck -fn` must find the root clean (tools/powercut-test.sh) |
| `make test-aarch64`, `make run-aarch64` | builds everything for 64-bit ARM under `build/aarch64` and tests it, or opens it in a window, on QEMU's `virt` machine (needs `qemu-system-arm` and `qemu-efi-aarch64`; the llvm port's sources must be there). `make ARCH=aarch64 <target>` builds any one file |
| `make test-rust` | M35b: builds the rust port (hours the first time) and has rustc and cargo compile programs on VEL OS, on a copy of the image with a larger root |
| `make test-gpu` | M40a: builds the mesa port (about 10 minutes the first time; needs `python3-mako` and `python3-yaml`) and runs OpenGL programs on VEL OS, on the host's OpenGL and on llvmpipe |
| `make run GL=1` | `make run` with 3D for VEL OS's programs, on the host's OpenGL |
| `make test-swift` | M49a, M49b: builds the swift port (about 10 minutes the first time; downloads the Swift compiler for Ubuntu, 1 GB) and with it the package `tools/swift-test` and the port `swift-calculator`, and runs them on VEL OS |
| `make test-swift-dev` | M49b: packs the swift-dev port (after the swift port), installs it with vpkg on a copy of the image with a larger root, and makes and builds apps there with `swiftapp`. About 10 minutes without KVM |
| `make test-chromium` | M38b: packs the chromium port (downloads 226 MB from Debian), installs it with vpkg on a copy of the image with a larger root, draws a page with its sandbox on, opens its window and a file dialog on the desktop, checks that it doesn't start without the sandbox's helper, and removes it. A few minutes without KVM |
| `make test-late` | Boots `build/vel-os.img` with `testlate`: only the slow groups at the end of `/bin/test`, to debug them in minutes instead of a whole `make test` (tools/test-late.sh). `TESTS="ptrace,files firewall"` picks groups: each word gets its own machine, all at the same time, with its serial output in `build/test-late<N>.log` |
| `make test-desktop` | A long desktop session in three machines at once, an hour each (`SOAK=600` for ten minutes, `SEEDS=soak` for one machine): apps are opened, used at random (keys, clicks, drags, halves of the screen) and closed, round after round (`/bin/test --soak`). Fails if anything crashes, or if memory or processes grow between the second quarter of the time and the last |
| `make test-headless` | M51a, M55d: boots without a screen and manages the machine from here with `ssh`, `scp` and `sftp`; kills a service; logs in on the serial line; then checks that the watchdog resets a dead kernel (tools/headless-test.sh). Needs OpenSSH's clients |
| `make test-vnc` | M55b: logs in to the desktop over VNC through an SSH tunnel, types, resizes, reconnects, logs out (tools/vnc-test.sh). Pictures in `build/vnc.d`. Two minutes without KVM; needs OpenSSH's clients and Python |
| `make test-rdp` | M55c: the same over Remote Desktop's protocol, with sound (tools/rdp-test.sh). Pictures in `build/rdp.d` |
| `make test-seat` | M55a, M53c: two users take turns at the screen, and the keyring (tools/seat-test.sh). Pictures in `build/seat.d`. Two minutes without KVM; needs the same |
| `make test-ps2` | A machine without USB: its PS/2 mouse and keyboard, as `/dev/input` reports them, used from the start of the boot and both at once (tools/ps2-test.sh). A minute; needs OpenSSH's clients and Python |
| `make iso` | M61a: `build/vel-os.iso`, the live system with the Installer (in a terminal `sudo vinstall`), for a CD or a USB stick, BIOS and UEFI. `ANSWERS=file` makes one that installs by itself: **it erases the disk the file names** |
| `make iso-net` | M61a: `build/vel-os-net.iso`, the small one: the Installer downloads the packages from `VPKG_REPO`, which must be this very build's (`make repo`) |
| `make test-linux` | M50a: this machine's own glibc, python3, bash, coreutils, tar and git run in VEL OS, and a client for the display and sound servers of `/bin/linux` (M50c) (tools/linux-test.sh). `GO_PROGRAM=file` adds a static Go program that knows `--version`. One minute without KVM; needs a C compiler with static glibc (`libc6-dev`), and `gcc-multilib` for the 32-bit programs (M50b), which are left out without it (`CC32=` another compiler) |
| `sh tools/linux-apps.sh DIR PACKAGE...` | M50c: a tree for `/compat/linux` with desktop programs from Ubuntu's or Debian's packages, e.g. `mousepad xwayland x11-apps dbus-daemon`; downloads them. A browser (M34b-0): add `epiphany-browser ca-certificates glib-networking gstreamer1.0-alsa libasound2-plugins`; it has **no sandbox** here, so no sites you do not trust |
| `make test-swap` | M65: a 512 MiB machine with a swap partition runs a program that needs 600 MiB (tools/swap-test.sh). Four minutes without KVM. `NOZSWAP=1` runs it without compression, to compare |
| `make test-fuzz` | M46a: the coverage-guided fuzzer on two machines for a minute (tools/fuzz-test.sh); `FUZZSECS=3600 MACHINES=4 FUZZSEED=n` for more. A panic leaves the program that did it in `build/fuzz-N.log`; `fuzz -r PROGRAM` runs it again |
| `make test-net-load` | M51b: speed and 10 000 connections over a tap in a network namespace (tools/net-load-test.sh), two minutes without KVM. `CONNECTIONS=100` for less, `PROFILE=1` prints where the kernel spent its time, `KERNEL=file` tries another kernel |
| `make test-install` | M61a: installs from such ISOs in two machines at once, onto an empty disk (then breaks and repairs that system) and encrypted beside another system; checks the disks with Linux's tools and boots them (tools/install-test.sh). About ten minutes without KVM |
| `make test-install-net` | M61a: installs everything from the small ISO and `build/repo` over a connection that breaks, then repairs that system with no network. About 5 minutes without KVM |
| `sh tools/bootset.sh OUT VERSION KERNEL VBOOT LIMINE` | M36f: a signed set for Secure Boot (`SBSIGN=`, `KEY=`, `CERT=`); `SET=OUT sh tools/update.sh ...` puts it into an update, `SET=OUT sh tools/iso.sh ...` on an installation disk |
| `make repo` | M25: every port's package, and the system's own (`base`; its version, the number of commits, can be another with `OS_VERSION=`), in a repository signed with `build/vpkg.key` (made on the first build; `VPKG_KEY=` another), in `build/repo`. `make run`'s VEL OS reaches it at `http://10.0.2.100/repo`, the default in `/etc/vpkg.conf` (`VPKG_REPO=` another; a release has the one on GitHub Pages: DESIGN.md, How M48 works): `sudo vpkg remove lua`, `sudo vpkg install lua` |
| `make PREBUILT=release` | The ports from the packages their own repository's CI built from the commit that `ports/` is at (it must be there: pushed, and its build done) |
| `make PREBUILT=ADDRESS PREBUILT_KEY=HEX` | M25: takes the ports from the packages of a repository instead of building them (hours, LLVM and Qt most of all): those built from the very recipes that are here, the others are built. `HEX` is the repository's public key, as in its systems' `/etc/vpkg.pub`; a directory (`PREBUILT=../other/build/repo`) needs none. A port whose sources are in `build/ports` is still built there |
| `make repo CLUSTER=1` | M57b: the ports are built by the machines of a cluster (`vcluster nodes`) and kept in `~/.cache/velos-ports` (`CLUSTER_CACHE=`). `CLUSTER_LOCAL=1` too: on this machine alone, with the same cache |
| `make test-cluster`, `make test-cluster-local` | M57: five virtual machines share 100 jobs, three of them files (M58b), and one is pulled; the scheduler and the ports' builds on this machine |
| `make test-mirror` | M51c: one of two mirrored disks is pulled while it is written to, then the power goes and the disk comes back |
| `make test ONLY=net,print` | those test groups only, on the full test machine; `TWICE=1 TESTS="fork swap" make test-late`: each word in a machine of its own, twice, to find leaks |
| `make clean` | Deletes `build/` (Limine is downloaded again on the next build; so is the repository key made again, which images built before no longer trust) |

Every `.c` and `.S` file under `kernel/` is picked up automatically; there is
no list of sources to edit. Each `user/<name>.c` becomes `/bin/<name>` on the root disk.
`build/vel-os.img` is rebuilt (and what VEL OS wrote to it lost) only when one of its inputs changes.

**A good boot** prints, in order: framebuffer info, `GDT and IDT loaded`,
`paging: ...`, `mm self-test passed`, `timer: TSC at ... MHz`,
`rtc: <date> UTC`, the 1-second sleep,
one `pci ...` line per device (with `edu` bound after its test
interrupt arrived, `e1000e`, `e1000`, `virtio-net` and `virtio-gpu` bound, then `virtio-gpu: showing the WxH framebuffer`; `audio: virtio-snd plays 48 kHz 16-bit stereo (/dev/dsp)` before the `virtio-snd` line, and `hda: codec 0, 1 output pin routed` and `audio: hda plays ...` before the `hda` one; before the line of each disk controller, its disks and partitions:
`vda`/`vda1`, `nvme0n1`/`nvme0n1p1`, `sda`/`sda1`; before the `xhci` line, `usb0`/`usb0p1` and one `usb: port N: ...` line per device, named by its path through hubs (`5.3.2`): storage, two `hub`s and three `hid`: keyboard, mouse, tablet), uACPI's `acpi info:` lines ending in
`acpi: AML namespace loaded (uACPI)` (any `acpi warn`/`acpi error` line is worth a look), `pci 00:05.0: INTA is GSI 21 ...` (the e1000's legacy interrupt),
`net: en1 is virtio-net, MAC ...`, `net: en2 is e1000e, ...` and `net: en3 is e1000, ...`, `ext2: vdb2: ...` and `fat: vdb1: FAT32 ...`, `vfs self-test passed`,
three `net: enN (...) is 10.0.2.1x/24, gateway 10.0.2.2` lines (DHCP; they may come at any point from here on),
`smp test passed`, `smp stress test passed`, the motd, then the shell prompt `$ `.
Anything else, or a `*** KERNEL PANIC`, is a regression.

**Before every commit** run `make test`. It runs the kernel self-tests above plus the
user-space suite in `user/test.c` (fork, exec, pipes, files, signals, the shell) and
prints `make test: passed`. In test mode the kernel also writes and reads back a sector on
each of the three scratch disks (`build/*.img`, made on first use; delete them to get fresh
ones). A kernel panic in test mode exits QEMU at once with a
failure. Now and then also try `make run-bios` and `-smp 1` (in the Makefile's QEMU line).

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

**Checks that panic (M26a).** The kernel is always built with UBSan (`-fsanitize=undefined`) and
the stack protector (`-fstack-protector-strong`), and spinlocks check the lock order (§5). Each
finding is a kernel bug and panics: `ubsan: <what> at file:line:col`, `stack smashing detected in
thread ...`, `lock order: lock <address> (level n) taken from <address> ...` or `schedule() in thread
... with a spinlock held`. Turn an address into a source line or a lock's name with
`llvm-addr2line -e build/kernel.elf <address>` (a static lock: `nm build/kernel.elf | grep <address>`).

**Reading a panic.** CPU exceptions in the kernel print the vector, error code,
RIP and registers, then stop all CPUs. Turn the RIP into a source line with
`llvm-addr2line -e build/kernel.elf <rip>` (or `addr2line`). A fault in user
mode kills only that process (`[name killed: ...]`) and the kernel keeps going.

**Emulator bugs.** QEMU 10.2.1 without KVM writes part of an 80-bit float into the wrong page when `fstpt` stores it across
a page boundary: the bytes past the boundary go to the page that follows the first one in physical memory, whoever's that is
(8- and 16-byte stores are right). So where a stack happens to lie, a program that works with `long double` can damage another
program's code, data or page tables. Every `scanf` did, `%s` too, and one in 60 desktop starts lost a program to it, until
`tools/mlibc-patch.sh` kept it to reading numbers with a fraction; `strtod` and `printf("%f")` may still. When something breaks
and four bytes at a page's start became `00 00 00 c0` (or the first entry of a page table did, and all the pages under it are
gone), it is this and not the kernel. Real processors and KVM are fine.

## 4. Source tree

```
boot/limine.conf          boot menu: desktop (default) and a `text` entry
kernel/
  core/                   kmain + boot self-tests, kprintf/panic, spinlocks,
                          scheduler (threads), processes, syscalls
  arch/x86_64/            GDT/TSS, IDT + ISR stubs, per-CPU data, PIC, LAPIC/IOAPIC,
                          SMP (AP start, IPIs, TLB shootdown), user-mode entry/exit,
                          cpu.h (port I/O, MSRs, rdtsc, cli/sti, irq_save/irq_restore),
                          serial, PS/2 keyboard and mouse, CMOS clock, TSC timer. Shared code includes "arch/x.h"
  arch/aarch64/           the same interface for 64-bit ARM (M44): vectors.S, trap.c, irq.c (GICv3), psci.c
  mm/                     pmm (physical pages), vmm (page tables), heap (kmalloc)
  drivers/                acpi.c (static tables), uacpi_port.c (uACPI's kernel API), efi.c,
                          framebuffer console, tty (line editing, Ctrl-C),
                          PIT, timer (ticks; TSC clock calibrated on the HPET), CMOS RTC (rtc.c),
                          PCI (pci.c) and PCI drivers, block layer + cache + GPT
                          (block.c) and the disk drivers (virtio_blk.c, ahci.c, nvme.c), virtio.c
                          (shared virtio-pci setup), network cards (virtio_net.c; e1000e.c for e1000e and e1000),
                          input events for /dev/input (input.c), virtio_gpu.c, sound: the
                          ring behind /dev/dsp (audio.c) and its drivers (virtio_snd.c, hda.c)
  fs/                     VFS, ext2 (the root), FAT32 (the ESP on /boot), devfs (/dev: null, zero,
                          tty, fb0, fbinfo, input, dsp),
                          open files (file.c), pipes, shared memory (shm.c)
  net/                    lwIP's port (port/, sys_arch.c), cards as netifs + DHCP (net.c),
                          sockets (socket.c)
  lib/                    string functions; flanterm (vendored terminal), uacpi (vendored
                          AML interpreter, uACPI 7.0.0) and lwip (vendored TCP/IP, lwIP 2.2.1): don't edit them
  include/limine.h        vendored Limine protocol header (don't edit)
user/                     user programs (init, sh with `>`/`>>` redirection, cat, echo, tree, mkdir (-p), date, shutdown, reboot, ping, fetch, vpkg; hello, evil, fuzz and test
                          for make test), linked statically against mlibc
user/mlibc/               the mlibc sysdeps for VEL OS (copied to sysdeps/velos in mlibc's tree)
user/vui/                 libvui, the widget toolkit over wm.h (M26g): vui.c, vui.h and the 8x16 font; built into build/sysroot/lib/libvui.a
user/monocypher/          vendored Monocypher 4.0.2 (ed25519, SHA-512) for vpkg: do not edit
root/                     files copied as is into the ext2 root (user/ programs go to /bin); etc/hosts, etc/services (the build adds etc/localtime and the etc/resolv.conf link)
tools/check-disk.sh       make test's check of the disk image with Linux's tools
tools/http-test.sh        make test's web server (QEMU runs it for 10.0.2.100:80; also serves build/repo and build/test-repo)
tools/port.sh             builds a port from its recipe (see "Add a port")
tools/prebuilt.sh         or takes it from a repository's package (make PREBUILT=)
tools/pack.sh, repo.sh    pack a built port into a .vpkg; make a signed repository of packages (M25)
tools/test-repo.sh        make test's package repositories (build/test-repo)
tools/velos-cc, velos-c++ the C and C++ compilers for ports with their own build system
kernel.mk                 the kernel's build (the Makefile includes it; VEL OS runs it on itself)
linker.ld                 kernel memory layout
ports/<name>/             a recipe per ported program plus its glue (sources are fetched into build/ports); the submodule vel-os-ports
```

Includes are relative to `kernel/`: `#include "core/kprintf.h"`, and
`<limine.h>` for the vendored header.

## 5. Rules for kernel code

### Boot order

`kmain` is the only place subsystems are initialised, and the order matters:

1. `cpu_init_bsp()` first – spinlocks, `kprintf` and `panic` call `this_cpu()`.
2. `serial_init()` next, so later failures can be reported.
3. `idt_init()` → `pmm_init()` → `vmm_init()` → heap usable → `sched_init()`.
4. `acpi_init()` → `apic_init()` → `timer_init()` (calibrates the TSC on the HPET) → `rtc_init()` → `sti()`;
   `timer_sleep_ms` needs interrupts on.
5. `syscall_init()` → `pci_init()` → `acpi_aml_init()` (AML may use PCI config space, and
   uACPI sleeps and starts its worker thread), then `smp_init()` last (it needs the scheduler, timer and syscalls).

Header comments say what each `*_init` depends on; keep them accurate when adding one.

### Locking (SMP is on)

Every CPU runs kernel code at once, and interrupts can arrive on any CPU.

- Any state reachable from more than one thread or from an IRQ handler is
  protected by a `spinlock_t` (`= SPINLOCK_INIT`).
- Use `spin_lock_irqsave` / `spin_unlock_irqrestore` by default. Plain
  `spin_lock` / `spin_unlock` only in code that already runs with interrupts
  off (IRQ handlers, inside `schedule()`).
- Never sleep, yield or call `schedule()` while holding a lock, except through
  `wait_on`, which releases the lock while asleep.
- Lock order: subsystem locks (process, pipe, tty, drivers; `process_lock` before a tty's lock,
  AF_UNIX's `unix_lock` on its own) → the scheduler's `waitq_lock` →
  a CPU's run queue lock (another one only with `spin_trylock`) → `heap_lock` → `vmm_lock` →
  the TLB shootdown lock → `pmm_lock` → kprintf's lock. `wake_all`
  and `thread_wake` take `waitq_lock` and run queue locks, so they may be
  called with a subsystem lock held, never the other way round.
- The lock-order checker (M26a) enforces this: every lock has a level (`LOCK_*` in `spinlock.h`;
  `SPINLOCK_INIT` is `LOCK_ANY`, `SPINLOCK_INIT_LEVEL(l)` another), and `spin_lock` panics when it
  would spin on a lock while this CPU holds one of a higher level, or with interrupts on;
  `schedule()` panics if anything but its run queue lock is held. A new lock that is taken
  under the scheduler's or memory's locks needs a level of its own. Subsystem locks nest freely
  among themselves: keep their order by hand.
- Sleeping locks (`struct mutex`) have an order too: a file's write lock (`writing` in `vfs.c`, never taken under a
  `uspace` lock) → a process's `uspace` lock → the filesystem's lock → the page cache's lock (`pcache.c`) → the block cache. The page cache reads a page in with
  its lock released, and filesystems call `pcache_free` holding theirs, so never call into a
  filesystem holding the page cache's lock.

### Sleeping until something happens

Use a wait queue (`sched.h`), never a polling loop:

```c
spin_lock_irqsave(&obj->lock);
while (!condition) {
    if (signal_pending()) { unlock; return -EINTR; } // so Ctrl-C and kill work
    wait_on(&obj->waitq, &obj->lock);                // may return early: loop
}
...
// whoever makes the condition true, holding obj->lock:
wake_all(&obj->waitq);
```

`pipe.c` and `tty.c` are short examples. Signals wake sleepers through
`thread_wake`, which is why the `signal_pending()` check is needed.
For a timeout, `wait_on_until(wq, lock, deadline)` also returns at the first timer tick after
`timer_ns()` reaches `deadline` (`sys_arch.c` uses it).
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
| `pmm_alloc()` / `pmm_free()` | one 4 KiB physical page, **zeroed** | Physical address; use `PHYS_TO_VIRT()` to touch it. Pages are reference counted: `pmm_ref()` adds a user (fork shares pages copy-on-write), `pmm_free()` drops one |
| `pmm_alloc_user()` | same, or 0 | For anything user space can make the kernel allocate. Returns 0 when only the 8 MiB kernel reserve is left, so a greedy process gets `-ENOMEM` or SIGKILL instead of starving the kernel |
| `uspace_mmap()` / `uspace_munmap()` / `uspace_mprotect()` / `uspace_brk()` | user memory areas (`mm/uspace.c`) | A process's memory is a sorted list of areas; pages are filled in (zeroed) on first touch by `uspace_fault()` |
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
  number) → return `-errno` (`EFAULT`, `EINVAL`, ... from `syscall.h`), never panic.
  The libc turns it into `-1` + `errno`.
- **Never touch user memory directly.** Use `copy_from_user`, `copy_to_user`,
  `copy_string_from_user` and `copy_strings_from_user` in `syscall.c`. They
  call `user_readable`/`user_writable` (`mm/uspace.h`), which check the range
  is below `USER_LIMIT`, fault in demand-zero pages and copy copy-on-write
  pages, so the kernel itself never takes a page fault on user memory.
- A fault in user mode never panics: `isr_handler` tries `uspace_fault()` and
  otherwise kills the process (SIGSEGV, SIGILL or SIGFPE; SIGKILL when out of memory).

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
- No SSE/FPU in kernel code (`-mno-sse`): no `float`/`double`. User FPU state
  is only saved and restored at thread switches, so the kernel must not touch it.
- Vendored code (`lib/flanterm`, `lib/uacpi`, `lib/lwip`, `include/limine.h`, mlibc)
  is not edited; VEL OS code talks to it only through its port layer.

## 6. How to …

### Add a syscall

1. Add `#define SYS_NAME n` to `core/syscall.h` with a one-line signature
   comment. The header is installed for mlibc as `<velos/syscall.h>` with
   `VELOS_LIBC` defined, so constants that mlibc's Linux ABI headers already
   define (errno, signals, flags) stay inside `#ifndef VELOS_LIBC`, with the
   same Linux values.
2. Add a `case` in `syscall_dispatch` (`core/syscall.c`), with the work in a
   `static sys_name()` function. Validate every user pointer first; return `-errno`.
3. ABI: number in `rax`, arguments in `rdi`, `rsi`, `rdx`, `r10`, `r8`, `r9`,
   result in `rax` (`-errno` on failure). `rcx` and `r11` are clobbered by
   `syscall`. The dispatcher gets the caller's saved registers
   (`struct interrupt_frame`); fork, execve and sigreturn use it.
4. Implement the matching sysdep in `user/mlibc/sysdeps.cpp` (return the
   positive errno, mlibc sets `errno`) and add its tag to `VelosSysdepTags` in
   `user/mlibc/include/mlibc/sysdeps.hpp`. Translate where the kernel differs
   from Linux, e.g. signal masks: Linux's `sigset_t` uses bit n−1 for signal n,
   the kernel bit n. The next `make` rebuilds mlibc.
5. Add checks to `user/test.c`, including a bad-argument case, and run `make test`.

### Add a user program

Create `user/<name>.c` with an ordinary `int main(int argc, char **argv)` using
the standard C and POSIX headers (`<stdio.h>`, `<unistd.h>`, `<sys/wait.h>`, ...).
`make` builds it against mlibc and puts it on the root disk as `/bin/<name>`. Not
there yet: datagram AF_UNIX sockets (stream only, DESIGN.md, How M26e works).
A program with a window is started by the window server (`wm prog args + prog args`) and uses
the UI toolkit libvui (`#include <velos/vui.h>`, `user/vui/`; add the program to `VUI_BINS` in the
Makefile to link it, DESIGN.md, How M26g works): widgets, an event loop and drawing only what
changed; `user/paint.c` is the example. Programs that draw their own pixels (SDL, ports) use
`user/wm.h` (`<velos/wm.h>`) directly. One that takes over the whole
screen reads `/dev/input` and writes `/dev/fb0` (DESIGN.md, How M23 works). Sound is 48 kHz 16-bit
stereo samples written to `/dev/dsp` (How M24 works); SDL programs get it through SDL's audio.
Raw syscalls for tests go through `user/raw_syscall.h`.

### Add a test

`user/test.c` is the regression suite. Add a `check(condition, "what it shows")`
to the matching `test_*` function, or a new `test_*` called from `main`. Tests
that need a child use `fork()`; `run_capture()` runs a program and collects its
stdout. Every milestone adds its tests here.

### Handle a hardware interrupt

```c
static void mydev_irq(void) { /* read the device, wake whoever waits */ }
irq_register(ISA_IRQ, mydev_irq);   // for ISA IRQs 0-15 this also routes it through the IOAPIC
```

Handlers run with interrupts off; EOI is already sent by the dispatcher.
Keep them short: read the device, put data in a locked buffer, return. New IPI
or internal vectors go in `idt.h` (`IRQ_*`, raise `IRQ_COUNT`).
Shortcut for now: every device IRQ is delivered to the BSP.

### Write a PCI driver

```c
static int mydev_probe(struct pci_device *d)
{
    volatile uint32_t *regs = pci_map_bar(d, 0, NULL);  // also enables memory decoding + bus mastering
    if (regs == NULL || pci_enable_irq(d, mydev_irq) < 0) // MSI-X or MSI
        return -1;                                        // not bound; the next driver may try
    return 0;
}
static const struct pci_id mydev_ids[] = { { 0x1af4, 0x1042, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver mydev_driver = { "mydev", mydev_ids, mydev_probe };
```

Add `&mydev_driver` to `drivers[]` in `drivers/pci.c`. Probes run on the BSP
with interrupts on, before the other CPUs start, so a probe may sleep and wait
for its device. `edu.c` is the smallest complete example. To test with a
QEMU device, add it to `QEMU_DEVICES` in the Makefile.

### Write a block driver

A disk driver is a PCI driver whose probe fills in a `struct block_dev` (`drivers/block.h`)
and calls `block_register`, which prints the disk and registers its GPT partitions. Embed the
`block_dev` first in the driver's own struct so the ops can cast back. The `read`/`write` ops
move at most one page per call, and follow the pattern in `block.h`: `block_begin`, issue the
command holding `d->lock` with `d->done = false`, `block_wait`, copy the data, `block_end`.
The IRQ handler, holding `d->lock`, sets `d->done` and calls `wake_all(&d->wq)` when the
command has really finished (check the device, not just that an interrupt came).
`virtio_blk.c` is the smallest example. Name the disk the Linux way (`vda`, `sda`,
`nvme0n1`) and add a scratch disk for it to the Makefile and `block_selftest` in `kernel.c`.

### Write a network driver

A network card driver is a PCI driver whose probe fills in a `struct nic` (`net/net.h`: the MAC,
`send` and `recv`) and calls `net_register`; it never sees lwIP. Embed the `nic` first in the
driver's struct. `send` copies one frame out and may sleep; `recv` sleeps until a frame arrives
(the IRQ handler only wakes it, holding the driver's lock) and copies it in. `net.c` calls `send`
from lwIP and `recv` from a thread per card. `virtio_net.c` is the smallest example. Add the card
to the hub in `QEMU_DEVICES` and raise the expected counts in `run_tests` (`kernel.c`).

### Write a sound driver

A sound card driver is a PCI driver whose probe sets the card up for the one format (48 kHz, 16-bit
stereo, `drivers/audio.h`), allocates the `AUDIO_PERIODS` pages of `ring` (its DMA buffers), fills
in `name` and `play`, and calls `audio_register`. `play(d, i)` gets the periods in ring order, each
full, from the writer's thread; it hands period `i` to the card and must not sleep. The IRQ handler
calls `audio_done(d)` once per period the card has played, in the same order. `virtio_snd.c` is the
smallest example. Add the card to `QEMU_SOUND` in the Makefile (with its own wav file in
`QEMU_SOUND_WAV`, checked by `make test`) and to `audio_selftest` and the expected driver count in `kernel.c`.

### Add a device to /dev

Add a `struct file_ops` and an entry to `nodes[]` in `fs/devfs.c`. The ops get
the open `struct file`; `f->offset` is the position, and `buf` is a user
pointer the syscall layer has already checked.

### Start a kernel thread

```c
thread_create("name", entry, arg, 0);   // cr3 = 0: kernel address space only
```

Returning from `entry` (or calling `thread_exit()`) ends the thread. Stacks are
16 KiB, so keep large buffers off the stack; running off the bottom hits an unmapped guard page and
panics with `kernel stack overflow in thread ...` (M26a), but a frame over 4 KiB can jump past it.

### Ask Limine for something

Add a `static volatile struct limine_*_request` with
`__attribute__((used, section(".limine_requests")))` next to the others in
`core/kernel.c`, and check that `.response != NULL` before using it.

### Add a boot self-test

Write a `static void name_selftest(void)` in `kernel.c` that uses `kassert` and
ends with `kprintf("... passed\n")`, and call it from `kmain` after the
subsystem's init. Free everything it allocates. Use these for kernel internals that
user space can't reach; everything reachable through syscalls is tested in `user/test.c`.

### Add a port

The ports are a repository of their own, the submodule `ports/`: commit there first, then the new state of `ports` here
(`ports/README.md`). `git pull --recurse-submodules` updates both; `git config submodule.recurse true` makes that the default.

A port is one recipe, `ports/<name>/recipe`, which `tools/port.sh` builds into `/bin/<name>`; the
Makefile picks up every recipe. `ports/lua/recipe` is the simplest:

```sh
version=5.4.7-1                                 # upstream version plus a package revision (M25)
desc="Lua, the scripting language"              # one line for vpkg's index
#depends=sdl2                                   # packages it needs installed, names only
url=https://www.lua.org/ftp/lua-5.4.7.tar.gz   # a tarball, or a git repository ending in .git
sha256=9fbf5e28...                              # required for a tarball
#commit=e257a095...                            # required for git instead
src=src                                         # the directory with the .c files, in the source tree
skip='luac.c'                                   # files there not to build (shell patterns)
cflags='-DLUA_USE_C89'                          # extra compiler flags
```

1. Write the recipe. Never edit the fetched sources (`build/ports/<name>/tree`); `.c` glue next to
   the recipe is built and linked in too. `libs='...'` adds static libraries to the link (DOOM
   links `build/ports/sdl2/root/usr/lib/libSDL2.a`; say so in the Makefile, see its doom line).
2. Ports are PIE, linked against `/lib/libc.so` and started by `/lib/ld.so` (DESIGN.md, How M21 works).
   Changing the recipe's version fetches again; changing anything in `ports/<name>/` rebuilds it.
   A change of mlibc (or of `kernel/core/syscall.h`) does not: ports link `libc.so` and get it at run
   time. Delete `build/ports/<name>/installed` to rebuild one anyway.
   Installed scripts starting `#!/bin/sh`, `#! /usr/bin/env sh` or `#!/bin/bash` get `#!/bin/dash` when packed:
   VEL OS's `/bin/sh` only starts dash, and there is no bash.
   Every port is also a package (`tools/pack.sh`, DESIGN.md, How M25 works): raise the `-N`
   revision when what it installs changes but the upstream version doesn't, so `vpkg update` sees it.
3. Add a `run_capture` check to `test_ports` in `user/test.c`, unless it can only be checked by hand.
4. Not there yet for ports: `ioctl` beyond terminals and `/dev/input` (DESIGN.md, How M26d works), shared anonymous `mmap` (but `SYS_SHM`), `*at()` calls other
   than with `AT_FDCWD`, and `O_NONBLOCK` except on pipes (accepted, ignored).

A port with its own build system (configure, make) defines `build()` in its recipe instead of
`src`/`skip`/`cflags` (`ports/make/recipe`, `ports/dash/recipe`). It runs in
`build/ports/<name>/build`, kept between builds, with `$tree` the sources, `$ports` a copy of the recipe's
directory and `$JOBS` the host's cores, and installs into `$DESTDIR`, which is copied over the root
filesystem: `/usr/bin/make`, `/bin/dash`. `tools/` is on its `PATH`, so it builds with `CC=velos-cc`
(`velos-c++` for C++): clang for VEL OS with mlibc's headers, linking a PIE against `libc.so`.
Configure scripts take `--host=x86_64-elf`, which they don't know but accept as cross compiling.
`PORTS_DIR=/some/linux/dir make` keeps sources and builds outside `build/` (on WSL, off `/mnt/c`:
big ports build many times faster there).

### Make an app bundle

`tools/velapp STAGING OUT.app ID NAME VERSION EXEC [TYPES]` makes one from what a build installed; `velimg make OUT.velimg
Name.app SEED` (on VEL OS) packs and signs it. In `Name.app/`:

- `Info`: `id=`, `name=`, `version=`, `exec=`, `types=` (extensions it opens), `icon=` (default `share/icon.png`), `feed=` (where
  updates are), `permissions=`: `network` (sockets) and `files` (the user's files; without it the app gets only those chosen in
  the file dialog or opened with it). Its own files belong in `~/.config/<id>` and `~/.cache/<id>`.
- `share/background.png` (480 x 200): behind the icon in the installer's window. `share/locale/LANG/vel.po`: its texts.

### Write a program in Swift

`make test-swift` builds the Swift SDK (`ports/swift`). With it, on the build host, a Swift package becomes a VEL OS program:

```sh
S=$PWD/build/ports/swift/build
$S/tool/usr/bin/swift build --package-path user/swift/Calculator --swift-sdks-path $S/sdk --swift-sdk velos -c release
```

A program with windows depends on the package `user/swift/VelUI` (the calculator's `Package.swift` shows how). For the dock and
the launcher, make a bundle of it as above, from a folder with the program in `bin/`, and copy that to `/Applications`.

To have it in the image, make it a port: `ports/swift-calculator/recipe` is the pattern, which builds the package and puts the bundle into
`$DESTDIR/Applications`. An app with a repository of its own has `url=` (ending in .git) and `commit=` in the recipe and is built from `$tree`; its
`Package.swift` finds VelUI at `../VelUI`, where the recipe copies it. Add its name to `EXTRA_PORTS` and `SWIFT_PORTS` in the Makefile, a line
there with what it is built on, and to `tools/port-id.sh` and `tools/install-test.sh`. `make SWIFT_APPS=1` puts these apps into the image,
and `make repo SWIFT_APPS=1` into the repository too; without it nothing needs the Swift compiler. `PREBUILT=` has no packages of them yet.

### Write a program in Swift, on VEL OS

The compiler is a package that no image has. It needs 1.5 GB free while it installs, more than `make run`'s disk has, and an x86_64 processor with SSSE3 (`make run` has it;
in a QEMU of your own: `-cpu qemu64,+ssse3` or `-cpu max`):

```sh
make repo SWIFT_DEV=1 ROOT_MB=4096       # on the build host; an image that is there already keeps its size: delete build/vel-os.img first
make run ROOT_MB=4096
```

Then, on VEL OS:

```sh
sudo vpkg install swift-dev
swiftapp new Hello && cd Hello
edit Sources/Hello/main.swift
swiftapp run                             # builds Hello.app and starts it
swiftapp install                         # and copies it to ~/Applications, for the dock and the search
```

A Ctrl click on an error's place in the terminal opens the Editor there. `Info` is the bundle's (above), `share/` goes into it, and
`Package.swift` takes
dependencies as anywhere: from `https://` (GitHub), a git repository on this machine (`file://`) or a path. A Linux tree of one's own in `/compat/linux` is in the way if it has the same files.

### Chromium

For the sites that NetSurf can't show: Debian's Chromium, with its own sandbox (DESIGN.md, "How Linux sandboxes work"). A package that no image has;
it needs 650 MB free while it installs, so a larger disk than `make run`'s, and an x86_64 processor.

```sh
make repo CHROMIUM=1                     # on the build host, an Ubuntu or a Debian
rm build/vel-os.img && make run ROOT_MB=4096   # an image that is there already keeps its size. This one's files are lost
```

Then, on VEL OS, `sudo vpkg install chromium`, and it is among the applications; `chromium ADDRESS` in the terminal works too.

A browser has to be kept new. For the next version put a later day into `snapshot=` in `ports/chromium/recipe`; the build says which `version=` goes
with it. Then `make repo CHROMIUM=1` again, and `sudo vpkg update` on VEL OS.

## 7. Workflow

- Work milestone by milestone (DESIGN §5); a commit is one working step and
  must boot and pass `make test`.
- When a decision changes, update DESIGN.md in the same commit (or the next).
- When a new rule or "how to" appears, add it here.
