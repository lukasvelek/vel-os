# VEL OS – Design Document

Status: draft · Last updated: 2026-12-23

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
  arch/aarch64/           the same for 64-bit ARM (M44): vectors, page table format, GICv3, timer, PSCI
  mm/                     physical + virtual memory, heap
  drivers/                serial, framebuffer console, keyboard, timer, PCI + PCI drivers
  fs/                     VFS layer, ext2 (the root), FAT32 (the ESP on /boot), devfs (/dev)
  net/                    lwIP's port, the network cards as netifs, sockets
ports/<name>/             one build recipe per ported program plus its VEL OS glue (sources are fetched into build/ports);
                          a submodule, the repository vel-os-ports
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

- Compile: `-ffreestanding -fno-stack-check -fno-PIC -fstack-protector-strong -mstack-protector-guard=global -fsanitize=undefined
  -mno-red-zone -mcmodel=kernel -mno-80387 -mno-mmx -mno-sse -mno-sse2 -Wall -Wextra`
  - `-mno-red-zone`: interrupts would corrupt the red zone.
  - no SSE/FPU: their state is not saved on interrupts until we add that.
- Link: `-nostdlib -static -z max-page-size=0x1000 -T linker.ld`
- No libc in the kernel; we write `memcpy`/`memset`/`memmove`/`memcmp` ourselves
  (the compiler may emit calls to them).

## 5. Roadmap

Each milestone ends with: boots in QEMU (UEFI), committed, "done when" met.
*Proposed* rows are suggestions, not decided: make one *Planned* or delete it (M37, M45 to M47, M53d and M54c were taken up on 2026-12-13). What the big goals (a quicker UI, VMs, Swift, Steam, servers) wait on is in §11, "Goals and what they need".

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
| M19 | Open: no real PC yet | Real hardware & ports | Boot from a USB stick on a real UEFI PC; port existing software (e.g. Lua, DOOM); USB hubs (on many real PCs and laptops the keyboard and ports sit behind an internal hub) | Boots on at least one physical machine and runs a ported program, typed into with its own keyboard **Skipped: needs real hardware.** (a UEFI PC to boot from the USB stick) |
| M20 | Done | Security | Users and groups, ext2 permissions, `setuid`, `login`; NX, SMEP/SMAP, user-space ASLR; W^X in the kernel | An unprivileged user cannot read another user's files or crash the system |
| M21 | Done | Dynamic linking & ports | mlibc's dynamic linker (`ld.so`), shared libraries; a ports tree of build recipes (or a simple package format) | Ported programs link against a shared `libc.so`; a port builds from one recipe |
| M22 | Done | Self-hosting | Port clang and lld (one LLVM build, rather than GCC and binutils), make, git | VEL OS rebuilds its own kernel and boots the result |
| M23 | Done | Graphics | Input events (`/dev/input`); user-space window server/compositor on `/dev/fb0`, then virtio-gpu; SDL2 port | Several windowed apps run side by side; an SDL game runs |
| M24 | Done | Audio | Intel HDA and virtio-sound; simple PCM device; SDL audio backend | A ported game plays sound |
| M25 | Done | Packages (`vpkg`) | Binary packages (`.vpkg`: tar.gz with a `.PKGINFO`), the `vpkg` tool (`install`, `remove`, `list`, `update`), a static repository signed with ed25519 (vendored Monocypher), built by `make repo` from the ports tree (CI to run it); the graphical store comes in M28 (see §7, "How M25 works") | `vpkg install lua` on a running VEL OS downloads, verifies and installs Lua, `lua` runs, and `vpkg remove lua` deletes every file it installed; a package or index changed on the server is refused |
| M26a | Done | Kernel checks & hardening | Debug checks first, so they catch bugs in the rest of M26: UBSan handlers (`-fsanitize=undefined`), a lock-order checker for DEVELOPMENT.md §5; kernel hardening after M20: guard pages under kernel stacks, `-fstack-protector` (see §7, "How M26a works") | A kernel stack overflow panics cleanly; `make test` runs with UBSan and the lock-order checker on and neither reports anything |
| M26b | Done | Threads & timers | Threads (`clone`, real futexes, per-thread signal masks); high-resolution timers (LAPIC one-shot TSC-deadline, tickless; sleeps no longer round up to the 10 ms tick) (see §7, "How M26b works") | `pthread_create` works and SDL audio plays from its own thread; `nanosleep` of 1 ms takes about 1 ms |
| M26c | Done | Page cache & links | Shared page cache (file pages shared between processes, a bigger block cache with writeback instead of write-through), `mmap` of files mapping cache pages (writable shared mappings too) and `ld.so` mapping libraries instead of reading them; symlinks and hard links (see §7, "How M26c works") | Every process maps the same `libc.so` pages; a `MAP_SHARED` write reaches the file; `ln` and `ln -s` work |
| M26d | Done | Terminals | ptys (`/dev/ptmx`, `/dev/pts/N`) with the tty line discipline moved onto them; `setsid` and controlling terminals; `ioctl` (`TIOCGWINSZ`, termios, `/dev/input` ranges) (see §7, "How M26d works") | A program on a pty sees its window size and gets Ctrl-C |
| M26e | Done | Local sockets | AF_UNIX stream sockets (paths in the VFS) with `SCM_RIGHTS` (see §7, "How M26e works") | A client connects to a running server over AF_UNIX and receives an shm fd |
| M26f | Done | System services | USB hot plug (port change events, hubs' status endpoints, stall recovery); a small `/proc` (process list, `meminfo`, `mounts`); hashed passwords (sha512-crypt or yescrypt behind `auth.h`, before the M27 greeter); DNS server from DHCP written to `resolv.conf`, clock sync with lwIP's SNTP, `clock_settime`, a time zone for `date` (see §7, "How M26f works") | A mouse plugged in after boot works; `ps` reads `/proc`; `/etc/shadow` holds no plain-text password; `date` prints the local time after an SNTP sync |
| M26g | Done | UI library (`libvui`) | A client-side widget toolkit over the wm protocol, static `libvui.a` in `user/vui/`, installed as `<velos/vui.h>`; wm stays a pixel compositor and each app draws its own widgets into its shm buffer. A retained widget tree where every widget, built-in or the app's own, is a struct with `measure`/`layout`/`draw`/`event` ops; `vui_window_new`, vbox/hbox layout, label, button, textbox (also as a password field), checkbox, list, and `canvas` (raw pixels and events, for paint-style apps); callbacks such as `vui_button(parent, text, on_click, ctx)`; `vui_run` as the event loop (blocks in `poll` on the events fd, hit-tests pointer events, sends keys to the focused widget, Tab moves focus, redraws only invalidated widgets, then presents), with `vui_timer` and `vui_watch_fd` so apps never write their own loop; the 8x16 bitmap font Flanterm already has and a small colour theme (TrueType comes in M28); in wm: titles (`WM_REQ_TITLE`) and a `WM_FOCUS` event, with requests made tagged so later ones fit (see §7, "How M26g works") | `paint` is rebuilt on libvui with a Clear button, without a `usleep` loop; `make test` drives a test client with synthetic events and checks that a click calls the button's callback, typed keys reach the focused textbox, Tab moves focus and only the invalidated rows are presented |
| M27 | Done | Desktop session by default | Terminal emulator (flanterm in user space, drawing into a wm buffer, on a pty); graphical greeter started by init instead of `/bin/login` (reuses `auth.h`, then runs `wm panel term` as the user, restarted when wm exits); "text mode" Limine entry and fallback to the text login if wm fails; a panic redraws the console over wm; panel (app list from `/usr/share/apps`, clock, window buttons, log out / reboot / shut down); `WM_SPAWN` (later AF_UNIX) to start apps from inside the session | VEL OS boots to the greeter, the user logs in, opens a terminal and apps from the panel and shuts down, never seeing the text console |
| M28a | Done | Input | Scroll wheel (USB HID and virtio-input to a new wm event); key repeat done in wm so every client gets it; double-click in libvui; keyboard layouts as a flat table (US, then Czech, no dead keys) chosen by a setting | Holding a key repeats it in the terminal, the wheel scrolls a libvui list, and Czech characters type in a textbox |
| M28b | Done | Window management | Resize by dragging an edge, maximize/minimize/restore, Alt+Tab, cursor shapes (a request; wm draws the sprite), a `WM_RESIZE` event with libvui re-measuring, re-laying out and redrawing; every window's shm buffer is sized for the full screen up front, so a resize only changes the size in the protocol (no fd passing yet) *Since then:* a window also fills the left or right half (`maximized` says which part), by a drag to a screen edge, with an outline, or Super and an arrow. Super alone opens the vel menu on release. | A window resizes, maximizes and minimizes, Alt+Tab switches windows, and the terminal reflows when resized |
| M28c | Done | Several windows & clipboard | wm over AF_UNIX (M26e) so new windows' shm fds can be passed; several windows per program, with libvui's `the_window` global replaced by a window list; a plain-text clipboard held in wm (copy and paste requests) used by libvui's textbox | One program opens two windows, and text copied in one program pastes in another |
| M28d | Done | Fonts | TrueType (libschrift or stb_truetype) behind libvui's text functions, with a font shipped in `root/`; widths measured from the font, not fixed at 8 pixels; the terminal keeps the bitmap font | Labels and textboxes render in TrueType |
| M28e | Done | virtio-gpu | virtio-gpu with its own resources, a resolution change (wm re-creates its buffers), a hardware cursor | A setting changes the resolution without a reboot, and moving the cursor no longer redraws the screen |
| M28f | Done | Apps | Small libvui programs, each with an entry in `/usr/share/apps`, in this order: text editor, file manager, image viewer, task manager (process list from `/proc`), settings (resolution, layout, volume) *Since then:* the image viewer fits the picture to its window, zooms (wheel, + and -, 0 fits, 1 is its own size) and moves it by dragging, averages pixels when it shrinks, and steps through the folder's pictures with left and right. | Each opens from the panel and does its job |
| M28g | Done | Package store | A graphical front end over M25's `vpkg`: list, install, remove | A package installs from the store and its app then shows up in the panel |
| M29 | Partly done | Installer & laptops | Install to disk (the installer itself is M61a); ACPI battery and S3 sleep; IOMMU (VT-d) DMA protection; CPU frequency scaling; getting online: USB CDC-ECM and RNDIS Ethernet (also phone tethering) on the existing bulk transfers as a `struct nic`, and Realtek r8169 for desktops; filesystem recovery: port `e2fsck` and run it at boot when `s_state` isn't clean | Installs to and boots from a real laptop's disk and survives suspend/resume; gets online through a USB Ethernet adapter or a phone; boots cleanly after the power is cut **Skipped: needs real hardware** (a laptop: battery, S3, VT-d, frequency scaling, r8169). The installer is M61a, the disk check at boot M59a. **As built (USB Ethernet):** `kernel/drivers/usb_net.c`, adapters of the CDC-ECM class; network cards may come and go while the system runs (`net_register` after `net_init`, `NIC_GONE`). **Left without hardware to try them:** RNDIS and NCM (phones and newer adapters) |
| M30a | Done | Kernel robustness | Fix the `fd_get` use-after-free (§11, "Known bugs": fd lock plus `file_ref`/`file_unref`); `getrandom` (RDRAND/RDSEED mixed with TSC jitter) replacing the xorshift in `sys_arch.c:38` for DHCP ids, ports and TCP sequence numbers; SMP scalability: split the global `waitq_lock` and `process_lock`, and balance load beyond stealing when idle (measure with `-smp 8` first, only split what shows up); a crash screen: symbol table embedded by a second link pass, `panic` draws a symbolized backtrace on the framebuffer (real machines often have no COM1); CI runs `make test` headless on every push | A test that closes and `dup2`s fds under blocked `read`s in other threads runs 10 minutes with no panic, UBSan report or leaked file; a panic on a machine with no serial shows function names; CI is green on a push |
| M30b | Done | Syscalls for big programs | `poll` with real readiness for pipes, sockets and ptys and no 64-fd limit, then `epoll` and `eventfd`; `socketpair`; `setsockopt`/`getsockopt` (`SO_ERROR`, `TCP_NODELAY`, `SO_REUSEADDR`), `accept4` flags (shortcut `sysdeps.cpp:603`); several 4 GiB `PROT_NONE` reservations committed later, fast RW/RX `mprotect`, `madvise(DONTNEED/FREE)`; `sigaltstack`, `sched_yield`, `gettid`, `uname`, `getrlimit`/`setrlimit`, `getrusage`, `fsync`, `flock`, `statfs`, `ioctl(FIONREAD)`, `readlink("/proc/self/exe")`; QEMU with 4 GB of RAM | A test using `epoll`, `eventfd`, `socketpair` and three 4 GiB reservations passes in `make test`; an idle `epoll` loop uses no CPU. Needed by the Chromium (M34b), Python and SSH ports |
| M31a | Done | TLS & HTTPS | mbedTLS port; `fetch https://` (port 443); CA bundle at `/etc/ssl/certs/ca-certificates.crt` shipped in the image and refreshed by a vpkg package; the right clock for certificate dates (RTC, M26f's SNTP); libcurl on top of mbedTLS, and `git` rebuilt with it (today `NO_CURL`/`NO_OPENSSL`); `vpkg` may use an `https://` mirror (the ed25519 signatures stay the trust root) | `fetch https://example.com` prints the page; a wrong host name, an expired certificate and an untrusted root are each refused; `git clone https://…` works |
| M31b | Done | IPv6 & SSH | lwIP IPv6 (SLAAC and router advertisements, DNS AAAA in `getaddrinfo`); port Dropbear (small) or OpenSSH, server and client: hashed passwords (M26f) and keys in `~/.ssh`, ptys (M26d), `getrandom` (M30a) | `ssh` from the host into QEMU gives a shell where Ctrl-C works, `scp` copies a file, and `fetch` reaches an IPv6 address |
| M30c | Left | Carried over from M30/M31 | What M30a, M30b, M31a and M31b did not do, none of it needed by what ships now, each with the step that needs it. **For V8/Chromium (M34b-0):** several 4 GiB `PROT_NONE` reservations committed later and fast RW/RX `mprotect`, `sigaltstack`, `statfs`, `readlink("/proc/self/exe")`, `EPOLLET` really edge-triggered (~~`EPOLLONESHOT` one-shot~~), nested epoll, `epoll_pwait`'s signal mask, QEMU with 4 GB. **For htop (M35a):** `statfs`, ~~`<sys/sysmacros.h>`~~, `<syscall.h>`, `<sys/statfs.h>` in the sysroot. **Kernel hardening, measure first:** a panic trace on the framebuffer when there is no serial, splitting `waitq_lock`/`process_lock` (nothing measured with `-smp 8`), ~~a CI workflow (needs the ports built)~~ (M48), a 10-minute fd stress run (50 rounds run now), a test that an idle epoll loop uses no CPU. **TLS:** `git` with https (libcurl exists since the curl port, git is not rebuilt with it), a vpkg package that refreshes the CA bundle, ~~vpkg over https~~ (M48), automatic expired-certificate and wrong-name tests, ~~a read timeout in `fetch`~~. **SSH:** ~~a login from the host through QEMU port forwarding, an interactive shell with Ctrl-C, `scp`, host-key and `authorized_keys` checks~~ (M55d), a global IPv6 address and AAAA through QEMU, ~~a service that starts `dropbear` at boot~~ (M55d) | Each item is struck when it is done; M30 and M31 are Done without them because what they were for (robust fds, epoll for big programs, HTTPS, IPv6, SSH) works and is tested |
| M32a | Partly done | Sound server | A user-space mixer owning `/dev/dsp` (§11, "Sound mixing"; shortcut `SDL_velosaudio.c:6`): clients over AF_UNIX (M26e), per-client volume and a master volume, an SDL backend and an OSS-style fallback; resampling to the card's rate | *Left:* nobody has listened to the mix (the SDL driver compiles and its test plays through soundd). Two programs (DOOM and a media player) play at once without interleaving; the master volume changes both |
| M32b | Partly done | Desktop integration | libvui additions: menus, context menus, tabs, scroll areas, tooltips, message boxes and a file open/save dialog; file associations ("open with", a table in `/usr/share`); drag and drop between windows (new wm requests); rich clipboard (MIME types, images) on M28c's; trash in the file manager; notifications (a wm overlay request); panel applets (volume, network, battery) | *Left:* a battery applet (needs M29's ACPI), no conversion between clipboard types, and a hand test of the Actions menu, drags and the panel volume buttons. Double-clicking a `.png` in the file manager opens the image viewer; an image copied in one app pastes into another; the editor's Save As uses the dialog |
| M32c | Partly done | Session polish | Settings gain themes (light/dark), a scale factor for HiDPI, wallpaper, time zone, network; a lock screen (the greeter, started after an idle time or on a hotkey); a screenshot tool (PrtSc to PNG); per-user `~/.config`; autostart entries *Since then:* a fixed address is kept: `netconf` writes it to `/etc/network` and the service `network` sets it again at boot; Settings starts with what the card has now. | *Left:* the scale is pixel repeating, and wm itself and SDL apps ignore it; the wallpaper picture is decoded again only when its path changes; a fixed address (Settings, network) is IPv4 only, set through the setuid `netconf` and gone at reboot. Done: themes, wallpaper colour and picture (`~/.config/wallpaper-image`), network page, time zone, lock screen, Print Screen, `~/.config`, autostart. Dark mode and 2x scale apply to every libvui app without a restart; an idle session locks and only the right password unlocks it |
| M33a | Planned | Laptop input & buttons | I2C-HID touchpads and keyboards through ACPI (Intel LPSS/DesignWare I2C), PS/2 touchpads (Synaptics/ELAN) as a fallback; tap to click and two-finger scroll; backlight (ACPI `_BCM`, Intel PWM); lid switch, Fn and brightness keys; the battery applet from M29. Needs the real laptop M19 is waiting for: write against it, not against QEMU | The laptop's own touchpad moves the cursor and scrolls, the lid closes into suspend, brightness keys work **Skipped: needs real hardware.** |
| M33b | Planned | Wi-Fi | Pick the chipset from the laptop that exists (USB dongles with Realtek or MediaTek chips are the easy start; Intel `iwlwifi` is the hardest); a small `wlan` layer under `struct nic` (scan, association, WPA2-PSK, then WPA3-SAE), firmware blobs in `/lib/firmware` (check redistribution licences), `wpa_supplicant` ported or a minimal WPA2 supplicant; an applet to choose a network | The settings panel joins a WPA2 network and `fetch https://` works over it **Skipped: needs real hardware.** (a Wi-Fi card or dongle; QEMU emulates none) |
| M34a-1 | Done | Browser: libcurl | The `curl` port: libcurl and the `curl` tool, HTTP(S) and FTP, TLS from the mbedtls port (roots in `/etc/ssl/certs/ca-certificates.crt`), zlib; static, DNS without threads, no IPv6. *Left:* a real transfer in the test (the smoke test only checks `curl --version` names mbedTLS; `fetch` still carries the HTTPS tests) | `curl https://example.com` prints the page |
| M34a-2 | Done | Browser: NetSurf libraries | NetSurf's own static libraries from its buildsystem, cross-built with `velos-cc`: libwapcaplet, libparserutils, libhubbub, libdom, libcss, libnsgif, libnsbmp, libnsutils, libnslog, libnspsl, libsvgtiny, plus its `nsgenbind`/`buildsystem` host tools (host `cc`, as ncurses' `tic`). Each a recipe under `ports/`; the sources and hashes come from `download.netsurf-browser.org` *As built:* one recipe (`ports/netsurf`) builds the 13 libraries out of NetSurf's own `netsurf-all` archive, not a port each: nothing else uses them; `libiconv` and `expat` are ports of their own. The test for them is the browser test of M34a-3. | all of them install; a small program that parses HTML with libdom and styles it with libcss runs in the test |
| M34a-3 | Done | Browser: NetSurf core and a wm surface | NetSurf's `framebuffer` frontend needs a libnsfb surface: write one for wm (a window on `SYS_SHM`, wm events as libnsfb input, clipboard through M28c) rather than a new frontend; fonts from M28d's TrueType code (its framebuffer frontend takes built-in fonts or freetype); no JS beyond Duktape *As built:* see §7, "How M34a works". | `netsurf-fb file:///usr/share/doc/index.html` opens a window and renders |
| M34a-4 | Done | Browser: usable | downloads through the file dialog (M32b), forms, text copy, a URL bar and tabs, the certificate check on `https://`, a launcher entry in the panel *Left:* the address bar shows no lock, and the certificate page says only that there is an error, not which (NetSurf shows details with OpenSSL only); NetSurf is not run under `SYS_FILTER` (M38a). | `https://en.wikipedia.org` articles render and links, forms and text copy work; pages that need modern JS are known not to |
| M34b-0 | Partly done | Browser: decision gate and V8 | After M34a-4, test NetSurf against a written list of the sites that matter (web mail, a map, a video page, the user's own). If it covers them, stop here and mark M34b/M34c *Dropped*. If not, cost Chromium against WPE WebKit, Servo (needs M35b's Rust) and Ladybird (a young engine, written for Linux and macOS with a Qt front end) in one page: checkout and build size, the dependencies each pulls in, the release cadence to follow. Then build **V8 alone** (`d8`) with an mlibc sysroot: it needs the hardest kernel pieces of Chromium (a 4 GB-plus `PROT_NONE` reservation, `mprotect` for JIT pages, a `SIGSEGV` handler for WebAssembly traps, many threads, futexes) at a small fraction of the build *Done:* the test against sites and the comparison (§11, "Chromium", "M34b-0"): NetSurf is enough for documents (Wikipedia, Hacker News, a search engine, documentation), not for sites that are JavaScript programs. *Decided (2026-12-23):* go on, VEL OS's browser is to run modern sites. *Done:* Ubuntu's WebKitGTK run through `linux` as the cheapest test: GitHub, OpenStreetMap, a web mail's sign-in page, seznam.cz and a video work (§11). *Left:* whether that browser is the answer, or a port (then `d8`). | `d8 -e "print(1+1)"` runs on VEL OS and a JIT-heavy script (a benchmark) finishes |
| M34b-1 | Planned | Browser: headless_shell | Build `//headless:headless_shell`, not `content_shell`: it has no Aura, Views or Ozone, and it is what `--dump-dom`, `--screenshot` and the DevTools protocol are for. Patches live in `chromium/patches/` (applied by a script, never edited in the checkout); the release is pinned to one Extended Stable tag. Flags and the build are in §11, "Chromium" | `headless_shell --no-sandbox --dump-dom http://example.com` prints the page's HTML, and `--screenshot` writes a PNG that the image viewer opens |
| M34b-2 | Replaced by M38b | Browser: a sandbox of our own | `--no-sandbox` is not acceptable for a browser that reads the web: a compromised renderer would own the user. Use the user model VEL OS has: a setuid launcher starts each renderer as a dedicated `chrome-renderer` uid (no read access to any home, an empty current directory, no `/etc/shadow`) over the `SCM_RIGHTS` socket Chromium already uses for Mojo. Weaker than seccomp-bpf and namespaces, and it should say so in the doc; a syscall filter is the later step | a renderer cannot read the user's files (a test page that tries `file:///home/...` through a deliberately exploited build, or simply the process's uid and `/proc/<pid>/fd`, shows it) |
| M34c-1 | Planned | Browser: a window without Ozone | The cheapest usable browser: a libvui app (the URL bar, tabs, back and forward are ours) that starts `headless_shell --remote-debugging-pipe` and drives it over the DevTools protocol: frames from `Page.startScreencast` (JPEG or PNG over the pipe, decoded with the stb code already in libvui) drawn into the window, mouse and keys back with `Input.dispatchMouseEvent` and `Input.dispatchKeyEvent`, the clipboard and file dialog from M28c and M32b, downloads through `Browser.setDownloadBehavior`. No Ozone platform, no Aura, no new graphics code in Chromium. Measure the frame rate first: if scrolling and video are bad, that is what justifies M34c-2 | a modern JS site (a web mail or map) is usable in a wm window; links, tabs and typing work |
| M34c-2 | Planned | Browser: Ozone, sound, full chrome | Only if M34c-1's speed is the complaint: an Ozone platform for wm (start from Ozone's `headless` platform: windows on `SYS_SHM`, `/dev/input`, cursors, clipboard), software rendering (`--disable-gpu`), an `AudioManager` that writes to soundd (M32a), then `content_shell` and the full `chrome` binary. A browser that stops getting Chromium's security releases is a risk: ship it only with a plan to follow them (a rebase of the patch queue every 8 weeks, a day or three each), else keep NetSurf as the default | the same site with sound in a wm window at a usable frame rate |
| M35a | Done | Ports: command line | `nano`, `less`, `tmux` (on ncurses 6.5 with its terminals built in, and libevent), `tar`, `gzip`, `xz`, `zstd`: recipes in the ports tree, in the image, with a smoke test (compress/unpack/list/page, version lines). *Added since:* `vim` (normal features, no GUI or scripting; runtime without doc/spell/tutor), `rsync` (no compression or checksum libraries), `tree`. *Added after that:* `wget` (http and ftp, no TLS), `file` (its magic database compiled by a native `file`), `mandoc` (`man`, `mandoc`; configure's per-feature run is skipped, a test that links counts as passed; no man pages of the ports yet, no `makewhatis`). *And:* `htop`, with a platform of its own (`ports/htop/*.c`) reading `/proc/stat` and `/proc/PID/status`, for which the kernel counts each process's and cpu's time (also `getrusage` and `CLOCK_PROCESS_CPUTIME_ID`). *Left:* gzip's `gunzip`/`zcat` are shell wrappers; tmux is patched past its UTF-8 locale check (mlibc has no locales) and starts, but a split and Ctrl-C are not tried by hand; `xz -c f | xz -dc` was seen to die of SIGPIPE (wait status 13) in about half the test runs, cause not found (the test only checks `xz --version`); `openat`/`unlinkat` relative to a directory fd work only for directories opened by the same program (mlibc keeps their paths); xz and zstd are programs only, no libraries; a `.vpkg` per port comes from `make repo` as for the others | `vpkg install tmux` gives a working session with a split and Ctrl-C |
| M35b | Partly done | Ports: languages | *Done:* CPython 3.12.3 (`ports/python`, a native build first, then the cross build; one `/usr/bin/python3` with the standard library as .py files in `/usr/lib/python3.12`, 54 MB; `make test` runs a script importing json, re and os). *Added:* the extension modules configure finds are built in (socket, select, struct, zlib, hashlib, subprocess, threads: tested), and Perl 5.40.0 with perl-cross (`ports/perl`, static, no dynamic loading, no `re` extension, no threads; `make test` runs a script with strict, warnings and List::Util). *Added after that:* Python's `ssl` on the OpenSSL port; `make test` fetches a page over https from nginx with `urllib.request`, and refuses it without the right certificate. *Left:* `dlopen` for extension modules, sqlite, ctypes and readline, no `.pyc` cache written ahead of time (startup is slow); Perl: its output to a pipe exited with status 2 once (the test now writes to a file; cause not found), `use re`, threads, XS modules from CPAN (no dlopen). *PHP:* PHP 8.5 (`ports/php`, the command line with `php -S`, and `php-fpm`, which nginx asks over FastCGI (`/etc/php/php-fpm.conf`; it runs scripts as user 65534); mbstring, openssl, curl, zlib, iconv, pcntl, phar, the XML extensions on the libxml2 port, GD with PNG, JPEG, WebP and FreeType, and drivers for SQLite, PostgreSQL and MySQL (no MySQL server here); `make test` runs them, MySQL's only as far as a refused connection). *Left:* `xsl`, `sockets` (mlibc lacks the packet socket and multicast headers), `intl`, `mb_ereg`, `dns_get_record`, and both just-in-time compilers.  *Rust:* rustc 1.90 with its std, and cargo (`ports/rust`), run on VEL OS and compile for it (target `x86_64-unknown-velos`, which counts as Linux with musl for crates; `ports/rust/patch.sh` corrects the `libc` crate's types where mlibc's differ, `shim.c` has what mlibc lacks). About 400 MB, so it is a package (`make repo RUST=1`, `vpkg install rust`) and not in the image; `make test-rust` compiles a program and a crate with a dependency there. rustc's linker is `velos-rust-cc`, a wrapper of `cc`. *Left:* crates that carry their own copy of a `libc` older or newer than 0.2.174 get Linux's types (cargo's vendored copy is the patched one), crates that make Linux system calls themselves (rustix needs `--cfg rustix_use_libc`), and a fetch from crates.io was not tried. Go and Node.js stay out until M30b/M34b have proven the syscalls | `python3 -c "import ssl, urllib.request"` fetches a page; a Rust "hello" and a crate with a dependency build on VEL OS |
| M35c | Partly done | Ports: SDL apps & games | SDL2_image (PNG, JPEG, GIF, BMP and more through its stb_image; no WebP or TIFF) and SDL2_net are static libraries in the image (built, not run). SDL2_ttf (on FreeType and HarfBuzz) builds as a static library, not used by a program yet. *Left:* Lite XL (an SDL and Lua editor, the first third-party GUI app), ioquake3 or Quake, OpenTTD, ScummVM, DOSBox-X, emulators (mGBA, FCEUX), LÖVE | Each starts from the panel or the store, with its icon, and plays with sound |
| M35d | Partly done | Ports: media & documents | libpng, libjpeg-turbo (no SIMD), libwebp and giflib build as static libraries with headers in the image. FFmpeg (`ffmpeg`, `ffprobe`, and `ffplay` as the player; no hardware or assembler code) opens films and sound from the file manager; MuPDF (`mutool`, AGPL) draws the pages of PDF, XPS, EPUB and CBZ files in the picture viewer, which turns pages and prints PDFs. *Left:* `ffplay` has no buttons, text in a document can't be selected or searched in the viewer, and moving the image viewer from its stb decoders to these libraries (its decoders work, so nothing needs it) | A PDF, a `.webp` and an `.mp4` open and play from the file manager |
| M36a | Done | Updates: install and rollback | `vupdate` (`user/vupdate.c`): `install DIR` checks an ed25519-signed manifest (the key that signs packages, `/etc/vpkg.pub`) and the kernel's SHA-512, keeps the old kernel as `kernel.old` on the ESP, writes the new one and a trial marker, and adds a "previous kernel" Limine entry; init runs `vupdate boot` first (the third boot of an unconfirmed kernel puts the old one back and reboots) and `vupdate confirm` 30 s later; `check DIR`, `status`. Tested on a scratch folder: bad signature, wrong hash, install, two boots, rollback, confirm | An update installs from a folder, and three boots without a confirmation bring the old kernel back |
| M36b | Done | Updates: fetch from the repository | `make repo` also writes `update/`: `manifest` (`version`, `date`, `kernel NAME SHA512`, `size`), `manifest.sig` and `kernel-<version>`, signed with the package key; the version is the commit count, so it needs no counter file. `vupdate fetch [URL]` (root) downloads them with the same `fetch` program `vpkg` uses (so HTTPS too), checks them as `install` does, stages them in `/var/cache/vupdate/` and installs. The repo URL is the one in `/etc/vpkg.conf`. *Done as written*, plus a `file NAME` line (the kernel file's name in the manifest; no `/`). `vupdate fetch` is tested in `make test` against a repo made by `tools/update.sh` (the same script `make repo` runs) and a copy with one changed byte. *Left:* resuming a broken download, a mirror list. See §11, "Updates and trust" | `vupdate fetch` against `make run`'s repo installs a newer kernel; a replayed older manifest and a kernel that does not match its manifest are refused |
| M36c | Done | Updates: store notice | `vupdate check URL` (no root: the files are public) prints the newer version; the panel runs it at login and every 6 hours in a child process and shows a `wm_notify`; `store` gets a header line "System update N available" with an Install button that opens its terminal running `sudo vupdate fetch`, like Install and Remove. *Done* except the upgradable-packages count (not made). The check writes its answer to `/tmp/vupdate-UID/result`, which the panel and the store read. The panel and store code compiles and the check is tested; the notice and the button were not tried by hand. | with a newer kernel in the repo the panel notifies once and the store offers it; after installing, the line is gone |
| M36d | Done | Updates: a kernel that dies early | Three kinds of failure: (1) after init starts, which M36a covers; (2) after the ESP is mounted but before init; (3) before that (memory, ACPI, PCI, the FAT driver), where nothing that runs can act. Only a boot stage that runs *before* the kernel can count and choose: a small UEFI program of ours (`vboot.efi`, freestanding C on the Simple File System protocol; ~300 lines) becomes `EFI/BOOT/BOOTX64.EFI`, increments `trying` on the ESP before each boot, on the third unconfirmed boot copies `kernel.old` back over `kernel` (no second config), and starts Limine (`LoadImage`/`StartImage`); on any error it starts Limine unchanged, so a bug in it cannot brick the boot. It makes M36a's init count redundant on UEFI (init's `confirm` stays). BIOS boots keep M36a plus the Limine menu entry. A kernel option `panic=N` (reboot after N seconds) is needed so an unattended crash loops instead of halting. In-kernel counting at the ESP mount was weighed and dropped: it covers only (2). *Done*: `boot/vboot.c` (4 KiB PE, built by `make` with clang and lld-link), `trying` holds "N v" once vboot counted, so `vupdate boot` does not count again; `panic=N` is a kernel option. *Left:* BIOS machines get M36a only; vboot is unsigned (M36f). | with a kernel that panics in `kmain`, `vboot` falls back to the old kernel on the third boot, unattended |
| M36e | Done | Updates: a broken kernel in QEMU | `make test-rollback`: a second kernel build with `-DCRASH_AT=early` (panics in `kmain`) and one with `=init` (panics when init starts), signed with a test key by `make`, installed with `vupdate install` onto a copy of the test disk, then QEMU is run up to four times on that disk with `panic=` rebooting; the test passes when the log shows the fallback and the last boot reaches the shell. Needs M36d for the early case. *Done*: `make test-rollback` builds `kernel-crash-early` and `kernel-crash-init` (`-DCRASH_AT_early/init` on kernel.c), puts the state `vupdate install` leaves on a copy of the image and boots it unattended (`tools/rollback-test.sh`); both fall back after three boots. Not signed with a test key: the install step is replaced by copying the files. | both broken kernels fall back to the good one and the machine ends up at the login prompt |
| M36f | Partly done | Secure Boot | UEFI only (BIOS machines have none). Limine's own scheme: Limine signed (`sbsign`) with our key, and `limine enroll-config` puts the checksum of `limine.conf` into the binary before signing; the config names each file with its BLAKE2B hash (`path: boot():/boot/kernel#<hash>`). A consequence: any kernel change changes the config, so a Secure Boot update is the *set* of ESP files (`BOOTX64.EFI`, `limine.conf`, `kernel`), signed offline by the vendor, and `vupdate` copies the whole set (the manifest lists several files; A/B means two sets, `vboot.efi` included and signed too). Test with OVMF and a vars file that has our keys enrolled (`virt-fw-vars` or `ovmfctl`; the keys made by `make`): the signed set boots, a changed kernel byte and an unsigned `BOOTX64.EFI` do not. Left even then: enrolling keys on a real machine (the installer, M29), `dbx` revocation, TPM measured boot, and userspace integrity (Secure Boot ends at the kernel; the root filesystem is not verified) *Done* (`make test-secureboot`, `tools/secureboot-test.sh`): a key made on the spot is platform key, KEK and db of a copy of OVMF's vars (`virt-fw-vars`); `vboot.efi` and Limine are signed (`sbsign`), Limine has the config's BLAKE2B enrolled (`limine enroll-config`) and the config names the kernel `path: boot():/boot/kernel#<hash>`. The signed set boots; a kernel with one byte changed, a changed `limine.conf` and an unsigned `BOOTX64.EFI` do not start the kernel. The tools are not in WSL's packages: `apt-get download sbsigntool efitools python3-virt-firmware` and `dpkg -x` into `$(SBTOOLS)` (default `~/sbtools/root`) works without root. **Updates of the whole set:** §7, "How M36f works". *Left:* `make` does not manage a vendor's Secure Boot key; the installation ISO is not signed; enrolling keys on a real machine (M29), `dbx`, TPM measured boot, and userspace integrity | an OVMF VM with Secure Boot on boots the signed set and refuses a modified one |
| M36g | Partly done | Disk encryption | A block layer `kernel/block/crypt.c` under `pcache` (the cache keeps plain text, so it decrypts on fill and encrypts on write-back) that wraps the root partition. AES-256-XTS with the sector number as the tweak (a stream cipher with a fixed nonce would leak on every overwrite); AES is new in the kernel (AES-NI when CPUID has it, a table version otherwise, ~200 lines); the key comes from the passphrase through Argon2id (Monocypher has `crypto_argon2`, run in the kernel after the memory manager is up, 64 MiB) and unwraps the volume key stored in a 4 KiB header at the partition start (magic, Argon2 parameters, salt, the volume key sealed with XChaCha20-Poly1305, whose tag tells a wrong passphrase). The kernel asks on the console in `mount_filesystems` when the root partition has the header's magic instead of ext2's, so the keyboard drivers must be up by then (check the order). The ESP stays plain: it holds the kernel and Limine and no secrets. `vcrypt format DEV` makes a fresh volume (the installer's job, M29); converting an existing root in place is not planned. Test: an image with an encrypted root, the passphrase given on the test kernel's command line (test builds only), boots; read from the host, the image has none of a known string. *Done as `kernel/drivers/crypt.c`, `kernel/lib/{aes,vcrypt}.c`, a range hook in `drivers/block.c` (not a separate layer) and `tools/vcrypt.c` (Argon2id 64 MiB by default, 1 MiB in the test); `make test-crypt` re-wraps the root partition of the image, refuses a wrong passphrase, boots twice with the right one (what the first boot wrote reads back) and finds no plain text in the image. Passphrase given on the kernel command line (`crypttest crypt.pass=X`, no spaces) only in that test; otherwise prompted on the console (tested over a serial line by `make test-install`). `vcrypt` on VEL OS formats, opens, closes and changes the passphrase (`vcrypt passwd`: only the 4 KiB header is written anew); up to 8 encrypted partitions may be open. AES-NI is used when the CPU has it (`kernel/lib/aes.c`); without it the table AES leaks timing and is slow. Left: encrypting an existing root in place on the target itself, TPM unlock, more than one passphrase (key slots), secure erase, SSD TRIM leaking which blocks are free, and RAM (the cache and keys are plain in memory) | the disk shows no plain text when read from Linux, and a wrong passphrase mounts nothing |
| M37a | Done | UI design: theme and window chrome | Step 1 of `docs/UI.md`, on what exists now (libvui, M28's wm), not the older plan written there: `<velos/theme.h>` with UI.md's 30 colours (dark and light palettes) and sizes, used by wm, panel and libvui instead of their own constants; wm's title bar from 18 to 30 px, the three round controls on the left (close, minimize, maximize, with × – + glyphs on hover; a click on a back window's control acts without raising it), centred title in TrueType (the bitmap font stays only in the terminal, shortcut `vui.c:150`), 1px outline, radius-8 corners from a coverage mask, the desktop colour `DESKTOP`; the optional stacked-rectangle shadow, kept only if dragging in QEMU without KVM is no slower (measure first); ship Inter (OFL) and a monospace font (JetBrains Mono or DejaVu Sans Mono) in `root/usr/share/fonts`; libvui's widgets restyled to UI.md's nine (toggle, slider, button, text field, sidebar list, settings row, tabs, status bar, thumbnail picker), with the 1px `ACCENT` focus outline *As built (part 1):* `user/vui/theme.h` (installed as `<velos/theme.h>`) holds both palettes as a struct per palette, so wm and libvui pick one from `~/.config/theme` (dark when the file is missing); wm draws the 30 px bar with the three round controls on the left, the centred DejaVu Sans title through stb_truetype, the 1 px outline and radius-8 top corners cut (not blended, `wm.c:284`; the bottom ones stay square, `wm.c:334`), and a back window's control acts without raising it; Inter is not shipped: DejaVu Sans (already there) is UI.md's "another open sans". *As built (part 2):* libvui draws UI.md's button (26 px, radius 6, the dialogs' default button `ACCENT_ON`), text field (26 px, radius 6, `CHROME`), toggle (the checkbox, right of its text, white knob with an `OUTLINE` ring in light mode) and a new slider, all with the 1 px `ACCENT` focus outline; Settings' theme is a Dark mode toggle. The sidebar list, settings row, tabs, status bar and thumbnail picker come with M37d, whose Settings and Editor are their only users. Not done (§10): the reference images (`make test` counts the theme's colours on screen instead). *As built (part 3):* corners are blended through a coverage mask (`user/vui/round.h`, shared by wm and libvui), a window's bottom ones, the dock's and the popups' too; libvui has UI.md's text sizes (11, 12, 13 px), DejaVu Sans Mono and line icons (`user/vui/icons.h`); wm draws the stacked-rectangle shadow under windows, menus and the dock (`shadow` 0 in the settings turns it off; none in high contrast). Measured while dragging a 640×384 window at 1280×800 in QEMU without KVM: 2.9 ms a frame without the shadow, 3.5 to 3.8 ms with it. | `make test` renders a fixed scene (two windows, one focused, a menu, each widget) in both palettes and compares it with reference PNGs in `tools/ui-ref/`; Dark mode in Settings switches every open window without a restart |
| M37b | Done | UI design: top panel and menus | The panel becomes UI.md's 26 px bar: vel menu (About, Settings…, Packages… with an updates badge from M36c, Recent apps, Force quit…, Lock screen, Log out…, Restart…, Shut down…), the focused app's name and its menus, sound and network icons, date and clock, a month calendar under the clock. One menu component in libvui for all of them (press-drag-release, submenus after 200 ms, arrow keys, Enter, Esc, flips at screen edges). New wm requests: `WM_REQ_MENUS` (a client's menu tree, passed to the panel; the item id comes back as an event), `WM_REQ_KILL` (Force quit, Ctrl Alt Esc). Log out, Restart and Shut down ask first and send each app a close; an app with unsaved work can cancel. The app and window buttons leave the panel for the dock (M37c) *As built (part 1):* the vel menu is libvui's existing menubar menu (no separators or submenus yet); Force quit asks about the focused window and sends the new `WM_REQ_KILL`, Lock screen sends `WM_REQ_LOCK`, Log out/Restart/Shut down ask with `vui_confirm`; the Packages item shows the update from M36c's check; Ctrl Alt Esc is not bound yet. *As built (part 2):* `WM_REQ_MENU` (one item per request, "Menu\tItem") and `WM_REQ_MENU_PICK`: libvui's menubar sends its items to wm, wm passes the focused window's to the panel as `WM_MENU` events and a pick back to the window, so every app with a menubar has its menus in the panel; Ctrl Alt Esc sends the panel `WM_FORCE_QUIT`; `WM_REQ_QUIT` now sends every window `WM_CLOSE` and ends wm when they are gone, cancelling (with a notification) if one is still open after 30 s; Edit asks before closing with unsaved changes; the date opens a month calendar (a popup, `vui_window_popup`). Edit has only a File menu until M37d rewrites it. *As built (part 3):* one menu component in libvui (`vui_menu_open`: separators, icons, check marks, shortcuts, submenus after 200 ms, press-drag-release, arrow keys) that the panel, the dock and the apps' menubars use; `WM_REQ_POPUP_AT` puts a popup by a rectangle of its window instead of at the pointer, and flips it at the screen's edges. The vel menu has Recent apps, the panel a Window menu, sound (a slider), network and input method menus with icons; below 1024 logical pixels the panel keeps the vel menu, the app's name and the clock. | Edit's File, Edit and View menus appear in the panel and work by mouse and by keyboard; Force quit ends a program that stopped reading its events; Shut down with an unsaved file in Edit asks to save |
| M37c | Done | UI design: dock | UI.md's floating dock: pinned apps from `~/.config/dock`, then running ones, Settings last; running dots, a blinking dot until the first window appears (10 s at most), a 600 ms tooltip, `TILE_PRESSED`; right-click menu with the app's windows (minimized ones muted), New window, Show all windows, Keep in dock, Open at login (writes the M32c autostart entry), Quit. wm keeps the work area between panel and dock (new windows, maximize and dragging respect it) and the auto-hide setting (bottom 2 px shows it). The dock is a second panel surface of the same `panel` process *As built:* wm's `WM_REQ_DOCK` (a second panel-like surface, centred 6 px above the bottom; `width` = 1 hides it until the pointer reaches the bottom 2 px), `WM_REQ_APP` (libvui sends each window's program name; wm sends it to the panel as `WM_APP`) and `WM_REQ_CLOSE` (the dock's Quit); maximized and new windows stay between the panel and the dock. `~/.config/dock` holds the pinned programs and `autohide` (Settings has the toggle until M37d); the panel lost its app and window buttons. Tiles show the program's name, not an icon; a minimized window is in parentheses in the right-click menu, not muted (menus are lists). *Since then:* the tiles are icons (38 px in a dock 10 px above the bottom) and a minimized window is muted. | Clicking a tile starts, raises or restores its app; pinning survives a log out; a maximized window fills exactly the space between panel and dock, and the whole screen with the dock hidden |
| M37d | Done | UI design: Settings and Editor | Settings as UI.md draws it: a 150 px sidebar with a search field (filters sections and rows), the eight sections (Display, Appearance, Keyboard, Mouse, Sound, Network, Users, About), changes applied at once; one file `~/.config/vel/settings` (`key=value`) replacing the separate `~/.config` files of M32c, read once by a shared helper, with the old files read once and moved; a `WM_REQ_RELOAD` broadcast instead of each program watching its file. New rows: key repeat delay and rate, pointer speed, double-click speed, natural scrolling, Change password, Full name. Editor: tabs with the unsaved dot, line numbers, current line, syntax colours for C, shell and Lua, find bar (Ctrl F), go to line (Ctrl G), undo and redo, the clickable status bar (indent, encoding, line ending, language), "Save changes to …?" on close. libvui's textbox gains UTF-8, selection and undo (shortcut `vui.c:715`) *As built (part 1):* `<velos/settings.h>` reads and writes `~/.config/vel/settings` (moving M32c's files into it on the first read); `WM_REQ_RELOAD` makes wm read its own (theme, desktop, lock idle, key repeat, pointer speed, natural scrolling) and send every window `WM_RELOAD`, so libvui (theme, scale, double-click time) and the panel (time zone, dock auto-hide) stop polling. Settings has the sidebar with search, the eight sections and the new rows; Change password and Full name go through a new setuid `passwd` (current password first, the new one twice on stdin). Dock pins stay in `~/.config/dock`, the autostart list in `~/.config/autostart` (lists, not settings). *As built (part 2):* Edit rewritten: tabs with the unsaved dot and ×, line numbers, the current line, C/shell/Lua colours (keywords `ACCENT`, strings `SAGE`, comments `TEXT_MUTED`, numbers `SAND`), a selection with cut/copy/paste, undo and redo (whole-buffer steps, typing coalesced), the find and go-to-line bar, a status bar whose indent, line ending and language a click changes, CRLF files kept CRLF, and Save/Don't save/Cancel on closing a tab or the window; File, Edit and View menus (in the panel too); `edit --selftest` is what `make test` runs. libvui's textbox already took UTF-8 (M28f). *As built (part 3):* Settings has the sidebar's icons, 36 px rows, the wallpaper picker, the Interface size slider and what a search finds flashes; Edit draws in DejaVu Sans Mono on 20 px lines, with menus on the status bar and the title "name — folder"; Settings also got the sections Language, Sharing and Login items from later milestones. *Since then:* the Editor shows a long line on several rows (a row starts at a byte; `row_end` breaks after the last space that fits), finds and replaces (Ctrl H), and a double click or Ctrl with the arrows goes by words, in text boxes too (`user/vui/word.h`). | Searching "repeat" in Settings shows the Keyboard row; every setting is in one file and survives a reboot; Edit opens three files in tabs, colours `hello.c`, finds text and undoes past a paste |
| M37e | Done | UX polish and accessibility | What M32c left: a real scale factor (fonts and sizes from `theme.h` multiplied, not pixels repeated; wm's own chrome and SDL apps follow it); full keyboard use (every dialog and menu reachable by keys, Tab order checked in the test client, a shortcut list under the vel menu); a high-contrast palette and a larger-text setting; the first-boot assistant is M61b; the clock's calendar; consistent dialogs (default button, Esc cancels, ellipsis rule from UI.md) *As built:* libvui draws into wm's buffer at the real scale (100, 125, 150 or 200 %, the `scale` setting; M32c's 1 and 2 still read): widgets keep logical pixels, fills and edges map to physical ones, glyphs are rendered by stb_truetype at the scaled size (sharp, not repeated), canvases are scaled nearest-neighbour; wm's bars, controls and titles follow the setting. Settings has the four steps (larger text is the 125 % step, not a separate setting) and a Theme row with Dark, Light and High contrast (`vel_theme_contrast`, black and white with saturated accents). Keys: Super or Alt+F1 opens the vel menu from anywhere (a list: arrows and Enter), which has a Keyboard shortcuts entry; in every libvui window Enter presses the default button and Esc presses Cancel or No or closes a message box; labels take several lines. The test client checks 150 % (the canvas covers 15 × 15), Enter and Esc in dialogs, Tab order and the contrast palette. The clock's calendar was M37c. | At 150 % and 200 % text is sharp in wm, panel, dock and every libvui app; the desktop can be used without a mouse from login to shut down |
| M37f | Done | Apps the desktop still lacks | Small libvui apps, each with a dock icon and a `/usr/share/apps` entry: calculator, calendar (the panel's, full size), archive manager (on the tar, gzip, xz and zstd ports), a log viewer (`/var/log`, the kernel log), disk usage, and the terminal with tabs, profiles and find; the file manager gains a sidebar of places, a list/grid toggle and thumbnails (generated by a child process, so a bad image cannot crash it) *As built:* `calc` (a keypad and the keys, precedence and brackets; since v1.1.0 = again repeats the last operation, and a switch adds powers, roots, trigonometry in degrees or radians, logarithms and factorials, where -2^2 is -4), `calendar` (the month at full size, the arrows, Page Up/Down, Today), `archive` (lists and extracts tar archives plain or with gzip, xz or zstd through the tar port, since v1.1.0 ZIP archives through libarchive's bsdtar, always into a new folder; .tar, .tgz, .gz, .xz, .zst and .zip open in it), `logs` (the kernel log from the new `/dev/kmsg`, a 64 KiB ring kept by kprintf, and /var/log, with a filter) and `diskuse` (sizes by folder, largest first). Each has a `/usr/share/apps` entry and can be pinned; Calculator and Calendar join the first dock. The terminal gained tabs (Ctrl+Shift+T/W), profiles (View menu, `term-profile`) and find (Ctrl+Shift+F); the file manager places (home and its usual folders, the trash, the disk), a List/Grid toggle and thumbnails made by the sandboxed `/bin/thumb` child. Each app has a `--selftest` that `make test` runs. GNU tar's extract needed `utimensat`/`futimens` (a new `SYS_UTIMENS` and a `settimes` vnode op for ext2) and `fchmod`/`fchown` on a descriptor (open files now keep their path). *Since then:* the file manager's rows and tiles are one widget that scrolls and selects several entries (Ctrl, Shift, Ctrl A, or a net dragged over them), with sizes and dates; cut, copy, paste, rename, new folder and dragging into folders and places. A child runs `cp -a` or renames (`mv` between disks), so the window goes on; a taken name gets a number, nothing is replaced. Since v1.1.0 Compress makes a ZIP archive of the selected entries and Extract unpacks archives, in such a child too; no passwords, and names in an old code page (ZIP archives from before UTF-8) stay as they are. A drag can end in the window it began in (wm sends it WM_DROP). Names with spaces and long paths open too (M53d: wm takes quoted commands of any length). | Each opens from the dock and does its job; a `.tar.zst` opens in the archive manager from the file manager |
| M38a | Done (vpkg left) | Sandbox: syscall filter | From *Later*. A seccomp-style filter of our own: `SYS_FILTER` installs an allow-list (a bitmap of syscall numbers plus a few argument rules: `open` read-only, `socket` none, `ioctl` only listed requests); it is inherited across `fork` and `execve`, can only get narrower, and a forbidden call kills with `SIGSYS` or returns `-EPERM`, as the filter says. A `no_new_privs` bit so a filtered process cannot gain rights through setuid. Used first where VEL OS parses untrusted data: the image viewer's and file manager's thumbnail decoders, `vpkg`'s unpacking, NetSurf (M34a). *As built:* `SYS_NO_NEW_PRIVS` and `SYS_FILTER` (filters stack, and every one must allow a call, so a later one can only narrow), first used by `/bin/thumb`, which reads the file and then decodes with only `write` and memory calls left; `vpkg` unpacks unfiltered. **Since then:** no window program has an image decoder of its own: `view`, wm's desktop picture, Settings and the file manager all ask `/bin/thumb` (`user/vui/picture.h`; at most 64 megapixels) and check what comes back; and `mutool`, which draws documents for `view`, runs under a filter that lets it read files and nothing else (it can still read the user's own). The "crafted image" in the test is the thumbnailer's own test switch that opens a file after the filter is in | A test program under a filter that calls a forbidden syscall dies with `SIGSYS`; a filtered thumbnailer fed a crafted image cannot open a file in the user's home; a setuid program run under `no_new_privs` keeps the caller's uid |
| M38b | Partly done | Sandbox: namespaces | From *Later*. The parts Chromium's sandbox and a container need, nothing more: a mount namespace with `pivot_root` (a private, read-only view of the tree), a PID namespace (the sandbox sees only its own processes in `/proc`), a network namespace with no interfaces, and user namespaces only if Chromium's sandbox cannot do without them (they are a large attack surface; prefer the setuid helper Chromium also supports). Then M34b-2's uid-based renderer sandbox is replaced by Chromium's own Linux sandbox, with the patches it needs in `chromium/patches/` | A process in new namespaces sees an empty `/home`, only its own pids and no network; Chromium runs without `--no-sandbox` and `chrome://sandbox` reports its layers **As built:** `SYS_UNSHARE` (Linux's `CLONE_NEWNS`, `CLONE_NEWPID`, `CLONE_NEWNET` values; root, or after `no_new_privs`, so a setuid program never runs in a tree someone else arranged) and `SYS_PIVOT_ROOT(dir, SYS_ROOT_RDONLY)`. A process has a root directory put in front of every path it names (cwd and fd paths read back without it); `SYS_ROOT_RDONLY` makes everything under it unchangeable (EROFS); a pid namespace is an id, and `/proc` and `kill` see only its processes (the first namespace sees all); a network namespace refuses AF_INET and AF_INET6 sockets, AF_UNIX stays. No user namespaces. **Since then (2026-12-28):** Debian's unmodified Chromium 156 runs through `linux` with its own sandbox, without `--no-sandbox`: "You are adequately sandboxed" in `chrome://sandbox` (setuid helper, pid and network namespaces, seccomp-BPF with TSYNC; Yama no). See "How Linux sandboxes work". It took the place of M34b-2. **Left:** pids from `SYS_UNSHARE`, for VEL OS programs, are not renumbered (Linux's `clone` does renumber) |
| M39a | Done | Text: Unicode and scripts | From *Later*. FreeType and HarfBuzz ports (SDL2_ttf in M35c, Qt in M41 and Chromium need them too) behind libvui's text functions instead of stb_truetype; font fallback over a Noto set (Latin, Greek, Cyrillic, CJK, Arabic, Hebrew, Devanagari, emoji), as a vpkg so the base image stays small; FriBidi for right-to-left text; UTF-8 locales in mlibc (`LC_CTYPE`, `wcwidth`) and a UTF-8 terminal with wide characters; dead keys and a Compose key in the keyboard layouts (shortcut `layout.h:4`), and more layouts as tables (German, French, Polish, Slovak, Russian) | Czech `´` and `ˇ` type á and č; a file with a Japanese name shows in the file manager and the terminal; an Arabic line renders right to left in a label and a textbox **As built:** libvui's text is FreeType (glyphs at the window's scale), HarfBuzz (shaping, so Arabic joins and Devanagari marks combine) and FriBidi (right-to-left runs), static ports linked into each libvui program; DejaVu Sans first, then the Noto fonts in `/usr/share/fonts/noto` (Latin, Arabic, Hebrew, Devanagari, Japanese; 5.5 MB in the base image rather than a vpkg, so the file manager and terminal tests can rely on them), per character. `vui_text_x` and `vui_text_covered` are new; the textbox shapes its visible line as one. mlibc already had `setlocale`, UTF-8 `mbrtowc` and `wcwidth`; the terminal keeps the wide characters Flanterm's 8x16 font lacks in an overlay per cell and draws them with libvui. `layout.h`: dead keys as combining marks, the Compose key (Menu), and German, French, Polish, Slovak and Russian tables. No emoji (NotoColorEmoji needs FreeType's PNG support) |
| M39b | Done | Text: input methods | From *Later*. An input-method protocol in wm: an IME is a client that gets keys first while it is on, sends pre-edit text (drawn underlined by the focused textbox) and a commit; a candidate window as a popup (M32b) next to the cursor; a panel indicator and a hotkey to switch. First IMEs: Unicode by hex code, then a table-driven one (pinyin from an open table), then Japanese kana-to-kanji if someone needs it (Mozc is big). Clients that do not know the protocol still get committed text as key events | Chinese typed with pinyin in Edit and in a SDL2 text field; switching the IME on and off from the panel **As built:** `wm.h` has `WM_REQ_IME` (the program whose window is the candidates), `_PREEDIT`, `_COMMIT`, `_KEY` (a key passed on), `_TOGGLE` and `WM_REQ_CARET`; events `WM_PREEDIT` and `WM_IME`. While on, wm sends presses to the input method (not modifiers, Tab, or keys with Ctrl or Alt), and places its window under the caret libvui reports. A commit is a `WM_KEY` with code 0, so programs that know nothing of input methods type it; libvui's textbox draws the pre-edit underlined at the caret, SDL gets `SDL_TEXTEDITING` and `SDL_TEXTINPUT` (SDL had no text input before). `/bin/ime` (started with the session): pinyin from a small table (`/usr/share/ime/pinyin`) and any character by its code (`u4e2d`); Ctrl+Space or the panel's EN/拼 button. No Japanese IME |
| M40a | Done | GPU: virtio-gpu 3D | From *Later*. virtio-gpu's 3D in the kernel behind `/dev/gpu` (`drivers/virtio_gpu3d.c`): a virgl context for each open, resources in shared memory, commands and transfers; a Mesa port (`ports/mesa`: gallium's virgl, and llvmpipe on the LLVM already ported) with EGL, OpenGL and OpenGL ES 3.2, which presents into wm's shared buffers; SDL2's OpenGL on it. Not done, as nothing needed it: fences, blob resources and Linux's DRM ioctls (M40d's Vulkan will want them). Too big for the default image (62 MB): `make repo MESA=1` packs it | `make test-gpu`: `gears` (SDL2 and OpenGL ES) runs in a wm window with `-device virtio-vga-gl`, about 180 frames a second against llvmpipe's 50 on the same machine |
| M40b | Planned | GPU: real hardware (Intel, AMD) | From *Later*; needs the real machine of M19. Writing our own Intel or AMD 3D drivers is years of work; Linux's DRM drivers (`i915`/`xe`, `amdgpu`) are MIT-licensed, and FreeBSD runs them through a Linux kernel API shim (LinuxKPI, `drm-kmod`). Do the same: a `kernel/linuxkpi/` layer (the structs, locks, workqueues, DMA and PCI calls those drivers use) and the drivers built against it, exposing the DRM ioctls M40a started; then Mesa's `iris` (Intel) and `radeonsi` (AMD) for GL. Native modesetting comes with it (the panel's native mode, an external monitor), which M29 and M33a need anyway. The CPU path stays the fallback | The real machine runs at its panel's native resolution with an external monitor, and `es2gears` runs on its Intel or AMD GPU **Skipped: needs real hardware.** |
| M40c | Partly done | GPU: a faster desktop | So the UI feels quick. Cheap CPU wins first, measured with M45b's profiler: a list of damaged rectangles instead of one union (`vui.c:138`), SSE2/AVX2 blits and blending, page flips through virtio-gpu (and later KMS) instead of copying into `/dev/fb0`, no full-window copies on move. Then wm composites on the GPU through GLES (M40a, M40b): each window a texture, the shadow and rounded corners as shaders, vsync from the flip, and GPU buffers that clients can render into and hand to wm (a dmabuf-like fd over the M28c socket) so GL and SDL apps skip the copy; the CPU compositor stays as the fallback | Dragging a window and scrolling a long list hold 60 frames a second at 1920×1080 in QEMU with `virtio-gpu-gl` (measured, written down), and the same on the real machine; with no GPU the CPU path is no slower than before **As built (the CPU half):** wm keeps up to 8 damaged rectangles, skips what an opaque window hides, and sends only the changed columns; the terminal repaints changed lines only; the kernel's `memcpy`, `memset` and user copies work eight bytes at a time instead of one. Measured at 1280×800 in QEMU without KVM: a frame while dragging a window went from about 36 ms to 2.3 ms, one while typing from 29 ms to 0.3 ms. **Left:** the GPU half (needs M40b), page flips (the screen still gets a copy, with no vsync), 1920×1080 numbers. **Since then:** libvui keeps up to 4 rectangles of its own and tells wm about each (`user/areas.h`), so two widgets far apart no longer redraw what is between them; Qt and SDL programs still send whole rows |
| M40d | Planned: QEMU half first, the rest needs real hardware | GPU: Vulkan | Needed by most current games, Proton (M50d) and Steam's own client. Mesa's Vulkan drivers on the same DRM interface: `venus` on virtio-gpu for testing in QEMU, then `anv` (Intel) and `radv` (AMD) on M40b; the Vulkan loader; SDL2's Vulkan support | `vkcube` runs in a wm window in QEMU (venus) and on the real GPU |
| M41 | Done | Toolkit port: Qt | From *Later*. Qt 6, not GTK: Qt has a documented platform plug-in interface (QPA) and so needs no X11 or Wayland, while GTK's GDK has no backend that fits. A QPA plug-in for wm (windows on `SYS_SHM`, `/dev/input` events through wm, clipboard and drag and drop from M28c and M32b, cursors, `WM_REQ_MENUS` for the global menu of M37b); qtbase with Widgets, then qtsvg and qtimageformats; FreeType and HarfBuzz from M39a; OpenGL off until M40a. Then a short list of real apps from the catalogue, chosen by what VEL OS lacks (an office-light editor, a PDF viewer, a music player) | A Qt Widgets app opens in a wm window with VEL OS's theme colours, its menu shows in the panel, and text copies between it and Edit **As built:** `ports/qt` builds qtbase 6.8.3 (Core, Gui, Widgets, static) with Qt's host tools first; VEL OS is a unix without an OS macro (a line in `qsystemdetection.h`), CMake sees Linux for its defaults, with the Linux-only storage source swapped for the unix one and large-file calls off. The QPA plug-in `velos/velos.cpp`: wm windows (fds 3-6, then `wm_open_window`), events through a `QSocketNotifier`, FreeType fonts from `/usr/share/fonts`, the theme's palette (Fusion style), the menu bar sent to the panel, libvui's text clipboard. The SDK (headers, libraries, CMake files) stays in the port's build directory; the image gets `/usr/bin/qttest`. qtsvg, qtimageformats and the real apps (an editor, a PDF viewer, a music player) are left for when someone wants one: each is a port on this SDK |
| M42a | Planned | Bluetooth: core and HID | From *Later*. USB HCI transport (on xHCI's bulk and interrupt endpoints), the HCI core, L2CAP, SMP pairing with Secure Simple Pairing and stored link keys (`/var/lib/bluetooth`, root only), then HID over Bluetooth into `/dev/input`; a Bluetooth page in Settings (scan, pair, forget) and a panel icon. Tested with a real dongle passed through to QEMU (`-device usb-host`), since QEMU no longer emulates one | A Bluetooth mouse and keyboard pair from Settings, work after a reboot without pairing again, and can be forgotten **Skipped: needs real hardware.** QEMU emulates no Bluetooth controller, so the HCI transport, L2CAP, pairing and HID can only be built and tested with a real USB dongle passed through (`-device usb-host`); not done here |
| M42b | Planned | Bluetooth: audio | From *Later*. A2DP sink support for headphones: AVDTP, the SBC codec (mandatory; AAC and others left out), and a soundd output that sends the mix to the headset, chosen in Settings' output device list; volume through AVRCP | DOOM's sound plays through Bluetooth headphones and the panel volume changes it **Skipped: needs real hardware** (M42a's dongle, and headphones) |
| M43 | Done | Printing | From *Later*. Driverless printing only, not CUPS: IPP Everywhere and AirPrint printers take PDF or PWG raster over IPP on port 631, so a small IPP client (`lp`, `lpstat`) and a print dialog in libvui cover most printers in use; printers found through DNS-SD (a small mDNS responder and browser) or typed as `ipp://`; PDF made by a small writer for text and images (MuPDF from M35d for documents). CUPS with cups-filters and Ghostscript only if a needed printer is not driverless | Edit and the image viewer print to `ippeveprinter` running on the host (reached through QEMU's network), and `lpstat` lists the job until it is done **As built:** `user/ipp.h` is the IPP client (Print-Job, Get-Jobs over HTTP, a printer is an `ipp://` URI, the default `$PRINTER` or `/etc/printer`); `lp` and `lpstat` use it, and `user/pdf.h` makes the PDF: text in Courier on A4 pages, or one picture fitted to a page. libvui has `vui_print_dialog`; Edit's File > Print… and the image viewer's Ctrl+P print through it (`--print PRINTER FILE` does the same without a window). make test's printer is `tools/ipp-printer.py` at 10.0.2.101:631 (a guestfwd), not `ippeveprinter` (the host has no CUPS and no root to install it); `tools/check-pdf.py` checks the PDFs it got. **Discovery:** `lpfind` (`user/mdns.h`) asks 224.0.0.251 one-shot DNS-SD questions for `_ipp._tcp` from an ordinary port, so the answers come to it alone and no multicast group is needed; the firewall lets answers from port 5353 in after such a question. Printers that take PDF are listed in the print dialog. Tested against a responder on the loopback, not a real printer. **Left:** `ipps://`, and PDFs beyond ASCII text and plain pictures |
| M44 | Partly done | aarch64 port | From *Later*. The kernel is already split under `kernel/arch/x86_64`: add `kernel/arch/aarch64` (exception levels and vectors, GICv3, the generic timer, PSCI for SMP, the MMU with 4 KiB pages), UEFI boot through Limine as now, ACPI through uACPI (QEMU `virt` and servers) with a device-tree path left for boards, PCIe virtio as on x86; mlibc sysdeps for aarch64; ports cross-built by the same recipes with a second target. Target QEMU `virt` first; a real board (Raspberry Pi 4/5 with UEFI firmware, or an ARM laptop) only after | `make ARCH=aarch64 test` boots in QEMU `virt` with UEFI and passes the same tests as on x86_64; then the desktop session starts **As built:** `make ARCH=aarch64 build/aarch64/vel-os.img` builds the whole system for aarch64 from the same sources: the shared kernel over `kernel/arch/aarch64`, mlibc, every program of `user/` with the desktop, and the ports in `aarch64.mk`'s list (dash, toybox, e2fsprogs, dropbear, git, vim, SDL2, Python, NetSurf, Qt and more). `make test-aarch64` boots it on QEMU `virt` and runs groups of `/bin/test`; `make run-aarch64` opens it in a window. See "How M44 works". **Left:** clang and lld (only LLVM's C++ libraries are built), Perl, cmake, the databases and media ports; `/dev/kvm`; Linux programs; device trees (ACPI only) and GICv2, so no Raspberry Pi yet; a real machine has not been tried |
| M45a | Done | Kernel: POSIX gaps | Shortcuts that programs will hit next (§10): close-on-exec everywhere (`O_CLOEXEC`, `FD_CLOEXEC`, `SOCK_CLOEXEC`, `accept4`; today every fd leaks into every program started, setuid ones too, `socket.c:83`); job control (stopped processes, `SIGTSTP`/`SIGCONT`/`SIGTTIN`, Ctrl-Z, `fg`/`bg` in dash, `tty.c:95` and `process.c:1072`); `SIGSEGV` and `SIGBUS` delivered to handlers (`idt.c:124`, needed by V8 in M34b-0) and `-EFAULT` from syscalls through an exception table (`idt.c:156`); `SA_SIGINFO` with a `ucontext_t`; `SIGPIPE` on sockets; `O_NONBLOCK` on every file; `fcntl` record locks; supplementary groups and `setgroups`; `MSG_PEEK` and `SOCK_DGRAM` on AF_UNIX; `SA_RESTART` (read, write, waitpid, open, accept, recv/send, ioctl and lock waits go on after the handler; libuv in cmake relies on it) | `make test` checks that an fd opened without `O_CLOEXEC` is not seen after `execve` of a setuid program when it is closed-on-exec; `sleep 100`, Ctrl-Z, `bg`, `fg` works in the terminal; a program catches its own `SIGSEGV` and goes on |
| M45b | Done (numbers left) | Kernel: memory and speed | Measure first with a small profiler (timer-interrupt sampling of RIP per CPU into `/proc/profile`, symbolized with the table from M30a), then: a slab allocator for the kernel heap (`heap.c:12`, first-fit O(n)); ELF pages mapped from the page cache on first touch instead of read at `execve` (`elf.c:72`); 2 MiB pages for the direct map and big mappings (`vmm.c:110`); bootloader memory reclaimed (`pmm.c:57`); page-cache eviction under pressure and an OOM killer that picks the biggest user process instead of failing the allocation that happened to come last; IRQs spread over CPUs (`apic.c:315`); shared anonymous memory (`MAP_SHARED` with `MAP_ANONYMOUS`, `shm_open`, SysV `shmget`; today only `SYS_SHM`, `uspace.c:294`), which PostgreSQL, Wine, QEMU and Steam need. All of it is in; the before-and-after boot and `make -j` times were not written down (the profiler is there for when they matter) | Boot-to-desktop time and a `make -j` of the kernel on VEL OS are written down before and after; a program that allocates past RAM is killed while the desktop keeps working |
| M45c | Done | Filesystems: journal and tmpfs | ext2 survives a power cut only through M29's `e2fsck`: add ext3/ext4's journal (jbd2 format, metadata journalling; replay at mount), then extents and 64-bit block numbers so images made by today's `mkfs.ext4` mount read-write; `tmpfs` for `/tmp` and `/run`; exFAT for USB sticks and SD cards (read-write) | A test cuts the power (QEMU killed) in the middle of a write loop and the next boot mounts cleanly without a full check; an image made by Linux `mkfs.ext4` with default options mounts read-write and Linux's `e2fsck -f` finds it clean afterwards **As built:** jbd2 metadata journal with replay at mount (`make test-powercut`), many operations to a transaction (committed when half full, by `fsync` and `sync`, and every 5 s, so that is what a cut can cost; 12 → 450 small files a second in QEMU), each commit waiting for the write-back block cache (M26c) between its steps, blocks freed in a transaction not given out before it is committed, and ext3's orphan list for files unlinked while open; ext4 extents, 64-bit, checksums and flex_bg read-write (kernel/fs/ext2.c); tmpfs on `/tmp` and `/run`; exFAT read-write (kernel/fs/exfat.c, `tools/mkexfat.py` makes and checks test images; with exfatprogs' `mkfs.exfat` and `fsck.exfat` on PATH, `tools/fs-test-disk.sh` makes the exFAT partition with `mkfs.exfat` and has `fsck.exfat` check it too, both clean on 2026-12-15 with exfatprogs 1.2.9); a third test disk with an ext4 and an exFAT partition, auto-mounted under `/media`. readdir keeps its place while entries are removed (rm -rf) on ext2, FAT, exFAT and tmpfs |
| M46a | Partly done | Security: kernel | KASLR (Limine loads a relocatable kernel at a random base; the symbol table of M30a works on offsets); hide kernel pointers from user space (`/proc`, panics shown to non-root); stack guard pages for user threads (`thread.cpp:31`); a decision on KPTI and Spectre mitigations (`-mretpoline`, IBRS/STIBP from CPUID), each written down with what it costs in M45b's measurements; the M12 fuzzer run in CI for an hour a night, plus a coverage-guided syscall fuzzer (a small KCOV of our own) | The kernel's base differs across two boots; no address from the kernel shows in `/proc` to a normal user; the nightly fuzz run is green for a week **As built:** the kernel is a PIE (`-fPIE`, `ld -pie -z text`, a `PT_DYNAMIC` segment in `linker.ld`); Limine applies its relative relocations at a random base in the top 2 GiB, the kernel logs the slide (`kaslr:`), and `make test` fails if both of its boots used the same one. Panics print link-time addresses (they work with `addr2line` and give the base away to no one), and `/dev/kmsg` is 0600 as with Linux's `dmesg_restrict`; `/proc` never printed kernel addresses, which a uid 1000 check now holds. mlibc's thread stacks get a `PROT_NONE` guard page (`thread.cpp`); a thread recursing forever dies of SIGSEGV. **KPTI and Spectre, decided:** none for now. KPTI only matters on CPUs with Meltdown (Intel before Whiskey Lake), where it costs a CR3 switch (and TLB refill without PCID) on every system call and interrupt; retpolines cost an indirect call each (VFS ops, drivers); IBRS/STIBP slow whatever runs beside them. VEL OS is a one-person desktop with no untrusted users sharing the machine, and these were not measured with M45b's tools: that measurement comes with turning any of them on. **Coverage-guided fuzzing:** a second kernel (`build/kernel-kcov.elf`, `-DKCOV`, `-fsanitize-coverage=trace-pc`) notes which blocks a program's system calls reach (`/dev/kcov`); `fuzz -c SECONDS` keeps the programs that reach new ones and changes them further. `make test-fuzz` runs it on two machines for a minute, CI every night for an hour on four; a panic prints the program, which `fuzz -r` runs again. **Left:** the nightly run needs the first CI run on GitHub (M48), then a green week |
| M46b | Done | Security: system | From §11's trust model: a separate update key and package key under an offline root key, with rotation and revocation shipped as signed updates, and the panel showing when the last update check succeeded (freeze detection); the firewall of M56; login and `sudo` rate limits and an `/etc/sudoers`-style rule file with a timestamp; an auth log in `/var/log/auth.log`; `vpkg` writes a journal before files so a power cut cannot leave orphans (`vpkg.c:514`) | A package signed with a revoked key is refused after the revocation update; an unlisted inbound TCP port gets no answer; five wrong passwords at the greeter delay the next try **As built (part 1, keys):** `build/vpkg-root.key` is the root key (offline in a real release: only its public half, `/etc/vpkg.root`, is in the image); it signs `/etc/vpkg.keys`, lines `serial`, `package` (signs the index), `update` (signs update manifests) and `revoked`, made by `tools/keys.sh`. vpkg and vupdate read it through `user/keys.h` (an image without a list falls back to `/etc/vpkg.pub`). An update folder may carry `keys` and `keys.sig`: `vupdate install`/`fetch` take a list the root key signed with a higher serial before checking the manifest, so an update can rotate either key; `vupdate keys URL|DIR` takes only the list. An older or unsigned list is refused, and an index signed by a revoked key is refused by name. The firewall is M56's **As built (part 2, system):** `auth.h` counts wrong passwords per user (`/var/lib/auth/<name>`): after five, each try waits 30 s more (up to 5 minutes), for login, the greeter and sudo alike, and every try goes to `/var/log/auth.log` (0600). sudo reads `/etc/sudoers` (`name ALL` or `%group ALL`; the image has `%wheel ALL`) and remembers a typed password for five minutes per user and session (`sudo -k` forgets it). vpkg writes a journal of the files it is about to put down before writing any, so files a power cut leaves are the package's and the next install takes them over. The panel's Packages item says when the last check worked, and the panel warns when the newest signed update is over a month old (freeze detection: `vupdate check` passes the manifest's date on). The firewall: M56, §7 |
| M47a | Done (bash left) | Ports: base userland | `/bin` has no `cp`, `mv`, `grep`, `sed`, `awk`, `find`, `xargs`, `sort`, `head`, `tail`, `chmod`, `chown`, `kill`, `mount`, `diff` or `patch` yet. Port toybox (0BSD, so no new licence questions; Android's userland) as one binary with links, keeping VEL OS's own programs where they do more; GNU `bash` as an optional vpkg | A POSIX shell script that copies, finds, greps, sorts and patches files runs unchanged; the ports tree's recipes that run on VEL OS (`selfhost`) use these instead of workarounds |
| M47b | Done | Ports: build tools | So more ports build on VEL OS itself and from common recipes: `pkgconf`, `ninja`, `cmake`, `m4`/`autoconf`/`automake`/`libtool`, Perl (left in M35b; OpenSSL-style builds and many configure scripts want it), `meson` on the Python of M35b, `sqlite` (also for Python's module) | A CMake project and an autotools project each build and run on VEL OS from a one-line recipe |
| M48 | Partly done | Releases and project | The licence (MIT, `LICENSE`) and a third-party notice file in the image for the GPL programs; CI (left in M30c) that runs `make test` on every push and builds the ports once a day with a cached tree; versioned releases: a tag builds an ISO and a raw USB image, a changelog from the milestone rows, and the update manifest of M36b from the same build; man pages for VEL OS's own commands (mandoc, M35a) | A pushed tag produces a release with an ISO, a USB image, a changelog and signed update files, without a manual step **As built:** §7, "How M48 works". **Left:** the workflows have not run on GitHub yet (they need a push, and the signing secrets for a release); man pages for the older commands |
| M49a | Done | Swift: cross-compiled programs | A Swift SDK for the build host (`ports/swift`): Swift 6.2's standard library, concurrency, regular expressions, Synchronization, `libdispatch` and Foundation with `URLSession`, built from source against mlibc by the prebuilt Linux compiler, all static. *Left:* `FoundationXML` (needs libxml2), signal sources of Dispatch (no `signalfd`), `Host` addresses (no `getifaddrs`) | `make test-swift`: a package built on the host with `swift build --swift-sdk velos` uses Foundation (files, JSON, dates, processes, `URLSession` over https), a C target and async/await, and runs on VEL OS |
| M49b | Partly done | Swift: native toolchain and apps | *Done:* a Swift package `VelUI` over libvui (`user/swift/VelUI`: windows, widgets and keys with closures in place of a callback and a pointer; the C functions stay in reach), and the calculator of M37f rewritten in Swift as the proof (`user/swift/Calculator`), which is also a port that ships as a bundle (`ports/swift-calculator`, in the image with `make SWIFT_APPS=1`). And the compiler on VEL OS, as an optional package: `ports/swift-dev` (`vpkg install swift-dev`) is the prebuilt compiler and SwiftPM for Linux on the Linux layer (M50a), with a command `swiftapp` that makes, builds, runs and installs an app; the Editor colours Swift, and a Ctrl click on `main.swift:3:5` in the terminal opens it there. *Left:* packages of these ports from the ports' CI and in a release's repository. A native compiler (Swift's own LLVM fork, then the compiler, about the size of the Rust port) isn't needed for this any more | `make test-swift` builds the Swift calculator and checks its arithmetic on VEL OS; by hand, its bundle opens and shows in the dock. `make test-swift-dev`: on VEL OS, `swiftapp` builds an app and a package with a dependency from git |
| M50a | Partly done | Linux binaries: 64-bit ABI | Steam and Linux games are glibc programs built for Linux; recompiling them is not possible. A Linux personality in the kernel, like FreeBSD's Linuxulator (which runs Steam): ELF binaries with a Linux ABI note (or under `/compat/linux`) get Linux's syscall numbers, structs, errno values and signal layout; a Linux root in `/compat/linux` with glibc and `ld-linux-x86-64.so.2` from a distribution; `/proc` and `/sys` with what glibc, SDL and Mesa read (`/proc/self/maps`, `/proc/cpuinfo`, `/sys/devices/system/cpu`); `futex_waitv`, `memfd_create`, `timerfd`, `signalfd`, `inotify`, `prctl`, `clone3`. Needs M45a and M45b's shared anonymous memory | An unmodified Linux build of a SDL2 game and of `python3` from a distribution run from `/compat/linux` **As built (inotify, pulled forward for M53d and M54a):** `kernel/fs/inotify.c`: `inotify_init1`, `inotify_add_watch`, `inotify_rm_watch` with Linux's masks and `struct inotify_event` (mlibc's copy needs its whole Linux option, so VEL OS has its own `<sys/inotify.h>` and `user/mlibc/inotify.cpp`). The VFS reports create, delete, a paired move (one cookie), attribute changes, writes and the close after a write; the directory hears them with the name, the file itself without. Works with poll and epoll. **As built (the ABI):** `kernel/core/linux.c`, see "How M50a works": unmodified glibc programs, dynamic and static, run with their files in `/compat/linux`: python3 (threads, sockets, asyncio, subprocess), bash, coreutils, tar and git from Ubuntu (`make test-linux`). **Added with M50b and M50c:** an unmodified SDL game (sopwith), `memfd_create` with seals, `timerfd`, the itimers, `timer_create`, `/dev/shm`, one-shot epoll, `SO_PEERCRED`, `statfs` with real sizes, `shmctl(IPC_STAT)`. **Added for Go programs:** real edge-triggered epoll, `signalfd`, `sendfile`, `waitid`, `statx`, `fchmodat2`, `mincore`, `madvise` that gives memory back, `getcpu`, `preadv2`, `pwritev2`, `mount` of FUSE; Docker's own client (static, Go 1.26) runs unchanged and starts a container on a Docker engine over TCP. **Left:** `splice`, `seccomp`, `ptrace`, `copy_file_range`, `pidfd_*`, `clone3` and `rseq` (they answer ENOSYS, the kernel log names each once, and C libraries fall back where they can); untried: Rust programs, musl |
| M50b | Partly done | Linux binaries: 32-bit and desktop services | 32-bit x86 code: the Steam client for Linux has long needed 32-bit libraries, and older games are 32-bit (check what Valve ships when this starts). Compatibility mode in the kernel (a 32-bit code segment in the GDT, `int 0x80` and `sysenter` entries, a compat syscall table with 32-bit structs, 32-bit signal frames, addresses below 4 GiB); `/compat/linux` gets the i386 libraries. Then what Linux desktop programs expect around them: evdev-compatible `/dev/input/event*` (Linux `input_event`, `EVIOC*` ioctls, gamepads through USB HID) with a `libudev` that enumerates them, a PulseAudio-compatible server in front of soundd (or PipeWire's pulse server), D-Bus | A 32-bit Linux program runs; a USB gamepad works in a Linux SDL2 game with sound. **As built:** 32-bit programs (see "How M50b works"), sound through `/bin/pulsed`, which speaks PulseAudio's protocol, and a D-Bus session bus (the distribution's own dbus-daemon). **Left, needs real hardware:** gamepads, and with them `/dev/input/event*` and `libudev`: QEMU has no gamepad to test with. Untried: a 32-bit program with a window (its libraries were not in the test tree) |
| M50c | Partly done | Linux binaries: X11 for compatibility | §7 keeps X11 and Wayland out of VEL OS's own desktop; for Linux programs there is no way around it, since Steam and nearly every game open an X11 or Wayland window. A rootless X server as a wm client (each X window a wm window, as XQuartz does on macOS) from Xorg's server code, with GLX and Vulkan's X11 surface on the M40 drivers; Wayland (Xwayland inside a small compositor in a wm window) only if X11 is not enough. It lives in `/compat/linux` and nothing of VEL OS uses it | A Linux X11 program and a Vulkan game from `/compat/linux` open as ordinary wm windows with the clipboard shared. **As built:** `linux PROGRAM`, see "How M50c works": GTK 3 and 4, SDL and X11 programs from Ubuntu as wm windows, with the clipboard and sound. Not Xorg's server code as planned: the distribution's Xwayland runs as it is, in front of a small compositor that Wayland programs use directly. **Left, needs real hardware:** 3D on a GPU and the Vulkan game (M40b, M40d); programs draw with the CPU |
| M50d | Needs real hardware | Steam | The Steam client in `/compat/linux`. Its runtime (pressure-vessel) starts games in a container made with bubblewrap, which needs user and mount namespaces (M38b); Proton (Wine) wants `futex_waitv` or `/dev/ntsync`, Vulkan (M40d), shared memory and 32-bit (M50b) for older games. Games with kernel anti-cheat will not run, and Valve does not support the platform: say so. Real hardware with an Intel or AMD GPU (M40b) is required; QEMU with venus is only for bring-up | Steam installs, logs in and updates; a native Linux game and a Windows game through Proton start and play with sound and a gamepad |
| M51a | Done | Server: services and headless | Running without a desktop and without a person: the service manager of M53a (dependencies, restarts, timers instead of cron, logs with rotation), a headless boot (serial console, no framebuffer needed, the Limine "text mode" entry as default for servers), a watchdog (the hardware's or QEMU's `i6300esb`) that reboots a hung machine, `dropbear` started as a service (M30c). Server installs use M29's installer with a "server" choice | A server image boots with no screen attached, starts its services in order, restarts a killed one, and is managed only over SSH (`vsvc`) **As built:** §7, "How M51a works". The installer's "server" choice is M61a's |
| M51b | Partly done | Server: network at load | lwIP inside the kernel with one tcpip thread was made for small devices: measure it first (`wrk` against a server on VEL OS, many connections, 1 Gbit/s and more) and decide between tuning lwIP (bigger windows, more PCBs, `sendfile` without copies, `SO_REUSEPORT`) and a network stack of our own per CPU. Multi-queue virtio-net, the r8169 of M29, Intel `igb`/`ixgbe` for server NICs; the firewall of M56; a bridge and tap devices (VMs in M52 need them) | A static file server on VEL OS fills a 1 Gbit/s link and holds 10 000 open connections without errors (numbers written down) **As built:** §7, "How M51b works": lwIP stays, tuned; 10 000 connections held without an error; 0.94 Gbit/s sent by a machine whose CPU is emulated. **Left:** the numbers on real hardware (receiving was slower, 0.28 Gbit/s emulated), `sendfile` without copies, `SO_REUSEPORT`, `igb`/`ixgbe` and the r8169 of M29. No multi-queue virtio-net: lwIP does one packet at a time, so a second queue would only wait |
| M51c | Partly done | Server: ports and storage | The programs people run on servers: nginx (web), an ACME client on mbedTLS for Let's Encrypt certificates, SFTP through Dropbear, an NFS or SMB server (Samba is large; an NFSv4 server in user space is smaller), rsync as a daemon, PostgreSQL and Redis (both need M45b's shared memory and M45a's signals), sqlite; for disks: a mirror (RAID 1) block layer under pcache, disk quotas, S.M.A.R.T. checks, and the journal of M45c **As built:** the mirror (RAID 1). `mirror create` makes one disk, `/dev/md0`, of two partitions or disks (kernel/drivers/mirror.c, under the block cache, so filesystems, swap and partitions work on it); it goes on when one is lost, `mirror add` copies to a new one while it is in use, a member that was away is known by its header and gets a new copy, and the root may be on one. `mirror` or `/proc/mirrors` shows the state. S.M.A.R.T. (M59a), the journal (M45c), SFTP (M55d) and rsync are there as well. nginx (https with OpenSSL, FastCGI, `rewrite` with PCRE2), PostgreSQL (TLS; tested through a crash and its recovery) and Redis are ports with tests. Missing: ACME, NFS or SMB, quotas, and making a mirrored root in the installer | A VEL OS server serves a site over https with a certificate it renewed itself, shares a folder that Windows or Linux mounts, and keeps working after one of its two mirrored disks is pulled |
| M52a | Done | Virtual machines: QEMU | Running VMs starts with a port, not a hypervisor: QEMU with its own emulator (TCG, slow but complete) needs glib, pixman, SDL2 for the display (exists), threads and M45b's shared memory; user-mode networking (slirp) needs nothing from the kernel. A small libvui VM manager (create a disk, pick an ISO, memory and CPUs, start, stop) | A Linux ISO and a VEL OS ISO boot in QEMU on VEL OS, slowly, with the network working |
| M52b | Partly done | Virtual machines: a hypervisor | Hardware virtualization in the kernel: Intel VT-x (VMXON, a VMCS per vCPU, EPT, VPID) and then AMD-V (SVM, NPT); exposed as a subset of Linux's `/dev/kvm` ioctls (`KVM_CREATE_VM`, `KVM_CREATE_VCPU`, `KVM_SET_USER_MEMORY_REGION`, `KVM_RUN`, interrupt chip in user space first), so QEMU's KVM accelerator works with few patches. Develop under nested virtualization (QEMU with KVM in WSL2, which needs nested virtualization turned on in Windows) and test on the real machine; tap and bridge networking from M51b | The same ISOs boot in QEMU with `-accel kvm` on VEL OS at close to native speed, and a guest's crash or a bad VMCS never takes the host down **As built:** §7, "How M52b works": AMD-V, tested with guests of `make test`'s own. QEMU runs on it (`-accel kvm`) and boots Linux, on QEMU's imitation of AMD-V not every time. **Left:** real AMD-V, guests of several processors first; VT-x (needs a machine or nested virtualization to try it), an interrupt chip in the kernel, the speed on real hardware |
| M53a | Done (numbers and uids left) | Services: a service manager | One supervisor, `vsvc`, replacing init's fixed start list (soundd, DHCP, SNTP, the greeter) and M32c's autostart file. A service is a small `key=value` file in `/etc/services` (system) or `~/.config/services` (user): command, user to run as, `after=`, restart policy with back-off, environment, resource limits (`setrlimit`), a M38a syscall filter. Services start in parallel once their dependencies are up; **socket activation** (vsvc holds the listening AF_UNIX or TCP socket and starts the service on the first connection, passing the fd) keeps rarely used ones from costing boot time or memory; **timers** (`every=6h`, `at=03:00`, run once if missed while off) replace cron and the panel's own 6-hourly `vupdate check`; stdout and stderr go to `/var/log/<service>.log` with rotation; `vsvc start/stop/restart/status/log`. Each system service gets its own uid where it can *As built:* the files are in `/etc/vsvc` and `~/.config/vsvc` (`/etc/services` is libc's port-name file); init starts `vsvc`, and soundd, ntpdate and the update confirmation are service files. `files=`, `processes=` and `memory=` (MiB) set limits, and `vupdate-check` is a timer service that asks once for the whole machine (`/var/cache/vupdate-check/result`) instead of every panel. Left: per-service uids and the boot-to-greeter numbers | Boot starts every service from files, in parallel, and the boot-to-greeter time is written down before and after; a killed soundd comes back; a socket-activated service starts only when first used; `vsvc log soundd` shows its output |
| M53b | Partly done | Services: login items and background apps | A per-user vsvc instance started by the greeter at login and stopped at log out, so user services and startup programs are the same thing. Settings gets **Login items** (apps that open at login, with "hide on start", fed by the dock's Open at login of M37c) and **Allow in background** (every user service or app agent listed with what started it, each can be turned off; an app installed as a bundle (M54a) declares its agents in its `Info` file and gets this switch, never a silent entry). A notification the first time an app adds a background item, as macOS does. Session agents moved onto it: notifications (with a history panel under the clock), the clipboard (from M28c's file to wm), the vupdate check, thumbnails (M37f) | A login item opens at login and can be removed in Settings; a background agent added by an app shows a notification and stops when switched off; logging out stops every user service **As built:** init starts `vsvc --user` beside the user's wm and stops it at log out (its services go with it). vsvc watches its directory (inotify): a service file that appears starts, one removed or renamed to `NAME.off` stops. Settings has **Login items**: the programs in `~/.config/autostart` (which wm already starts) with Remove and Add, and **Allow in background**: each user service with an On/Off switch (`user/session.h`). The panel watches `~/.config/vsvc` and says once when an app adds a background item. **Left:** "hide on start", what started each item, `Info` agents of bundles (M54a), and moving notifications, the clipboard, the vupdate check and thumbnails onto user services |
| M53c | Partly done | Services: desktop daemons | The system services a desktop expects, each on M53a: **devices** (a root daemon that mounts USB sticks and SD cards read-write `nosuid,nodev` under `/media/<user>` when the console user plugs them in, with an eject button in the file manager and panel; needs M17's hot plug and M45c's exFAT), **network** (wired, the Wi-Fi of M33b, saved networks, later VPN; `netconf` folded in), **power** (battery, lid, idle dimming, lock and suspend from M29 and M33a, a low-battery warning), an **auth agent** (a graphical admin password prompt that runs one privileged action, so Settings and the store stop opening a terminal for `sudo`), a **keyring** (Wi-Fi and app passwords encrypted with a key unlocked by the login password, Monocypher), **crash reports** (a dying process's backtrace saved to `/var/crash` and shown once) | A USB stick appears in the file manager when plugged in and ejects cleanly; the store installs a package after a password dialog instead of a terminal; a crashing app leaves a report the user sees **As built (part 1):** the **auth agent** is `vauth CMD ARGS`, setuid root with sudo's rules (`/etc/sudoers`, the caller's own password, the rate limit and the auth log; `auth_sudoer` moved to `auth.h`) asking in a window, then running the command as root with a clean environment; the store runs `vpkg` and `vupdate fetch` through it instead of `sudo` in a terminal. **Crash reports**: the kernel's line for a killed program now names its pid and uid; `crashd`, a root service, follows `/dev/kmsg` and writes `/var/crash/NAME-PID.txt` for that user, and the panel says "NAME quit unexpectedly" when one appears (a `/dev/kmsg` reader that stays open now keeps getting new lines after the 64 KiB ring wraps). **Left:** devices (needs M17's hot plug in a form QEMU can drive), network (Wi-Fi is M33b), power (battery and lid need real hardware or M29: skipped, hardware), and a backtrace in reports (M62). **As built (part 2):** the **keyring** (§7, "How the keyring works") |
| M53d | Done | Services: search and backup | **Search**: an indexer service (file names, then text in documents) with a search field in the vel menu or on a hotkey, like Spotlight; needs inotify (M50a). **Backup**: snapshots to an external disk by the M53a timer, as Time Machine does: each run an rsync copy with hard links to unchanged files from the last one (`rsync --link-dest` exists, M35a), kept hourly for a day, daily for a month, then weekly; restore of a file from the file manager | A file saved a minute ago is found from the search field; a deleted file comes back from yesterday's backup **As built (part 1):** **search**: `indexd`, a user service every user's first session gets (vsvc `--user` copies `/usr/share/vsvc/user` into a new `~/.config/vsvc`), walks `$HOME` and watches each directory with inotify, keeping `~/.cache/index` (file names); `search` is a window in the vel menu whose results follow the field and open with the file's program, or `search TEXT` in a terminal. **Backup**: `backup DEST` makes `DEST/YYYY-MM-DD-HHMMSS`, hard linking each file whose size and time match the last snapshot's and copying the rest, then thins older snapshots to one an hour for a day, one a day for a month, then one a week; `backup restore DEST PATH [SNAPSHOT]` puts a file or folder back; a user vsvc timer (`every=1h`) runs it. Not rsync: a local `rsync -a` on VEL OS ends with "connection unexpectedly closed" (its receiver exits; not looked into, over ssh untested too). **Text in documents**: `doctext`, a child in a sandbox, gives the words of plain text, HTML, RTF, OpenDocument, Office and EPUB files; `indexd` keeps them in `~/.cache/index-text`, and `search` finds names first, then words, without regard to accents. **Restore**: Files has Show the backups and Restore from the backup. **The overlay**: Alt+Space (Ctrl+Space is the input method's) opens `search --overlay`, a popup in the middle of the screen, which finds programs (`user/apps.h`, shared with the panel) and settings (`settings --rows`) too, orders everything by how well its name matches, and ends with a row that opens the web search in the browser; nothing is sent before that. **Left:** text in PDFs, a window to choose the backup disk |
| M54a | Done | Apps as bundles | macOS-style apps that need no package manager: an app is one folder `Name.app` with `Info` (id like `org.example.name`, name, version, executable, icon, the file types it opens, background agents, permissions), `bin/`, `lib/` and `share/`. Installed by being copied into `/Applications` (all users, admin password through M53c) or `~/Applications` (no password); removed by moving it to the trash. Needs: `$ORIGIN` in `DT_RUNPATH` honoured by `ld.so` (check mlibc), so a bundle carries its own libraries and only uses the system's libc, libvui and the libraries VEL OS promises to keep stable (written down as a list, with versions); inotify (M50a) so the dock, panel and "open with" (M32b) see a bundle the moment it lands; an app's data in `~/.config/<id>` and `~/.cache/<id>`; a `velapp` build tool and a template in `ports/` that makes a bundle from a build. vpkg (M25) stays for the system, libraries and command-line tools; the store (M28g) can install bundles too | A bundle copied into `~/Applications` appears in the dock's app list at once, opens its file types from the file manager, runs on its own libraries, and disappears when dragged to the trash **As built (part 1):** a bundle is `Name.app/` with `Info` (key=value: `id`, `name`, `version`, `exec` (a path in the bundle), `types`), `bin/`, `lib/`, `share/`. libvui's `vui_bundles()` lists those in `/Applications` and `~/Applications`; the panel watches both with inotify and puts them in the app list and dock at once (moved to the trash, one is gone); `vui_association` gives a bundle's program for its `types` where `/usr/share/associations` names none, so the file manager opens them with it. mlibc's `ld.so` already honours `$ORIGIN` in `DT_RUNPATH` (the kernel's `AT_EXECFN` is the absolute path). `tools/velapp STAGING OUT.app ID NAME VERSION EXEC [TYPES]` makes a bundle from a build's staging directory and refuses a program with a `lib/` but no `$ORIGIN/../lib` RUNPATH; `/Applications/Hello.app` is made with it for make test. **Stable for bundles:** `/lib/ld.so`, `/lib/libc.so` (mlibc, with the empty `libm`, `libdl`, `libpthread`, `librt`) and VEL OS's system calls through it; libvui is static, so a bundle carries its copy. **Icons**: `icon=` in `Info` (`share/icon.png` without it), read in a sandboxed child, in the dock, the app list and Files. An app's own texts are in its `share/locale` (M63). **Left:** background agents from `Info`, a template in `ports/`, and the store installing bundles |
| M54b | Done | Drag-to-install images | The macOS flow: download one file, open it, drag the app onto Applications. The file is `Name.velimg`: a read-only, compressed image (a small header, the bundle as a tar.zst, an ed25519 signature) rather than a filesystem the kernel would mount, so an untrusted download never reaches the ext2 or FAT code. Double-clicking it in the file manager (file association, M32b) opens an installer window (libvui) showing the app's icon, an arrow and the Applications folder, with a background picture the developer can ship; dragging the icon onto the folder (M32b's drag and drop) unpacks it there with a progress bar, then offers to open it and to delete the downloaded file. **Trust**: the signature is checked against the developer's key, the window says who signed it; an unsigned image or an unknown key shows a warning the user must accept (Gatekeeper's "unidentified developer"), a bad signature is refused; files from the browser or `fetch` carry a "downloaded from" mark (an extended attribute: ext2 xattrs, new in the kernel) and the first launch of such an app asks once. A `velimg` tool makes and signs images | A `.velimg` downloaded with the browser opens on double-click, the app installs by dragging, opens from the dock, and an image with one byte changed is refused **As built (part 1):** `velimg`: an image is `VELIMG1\n`, the signer's ed25519 public key (zeros: unsigned), the signature and `Name.app` as a zstd-compressed USTAR tar. `velimg make OUT BUNDLE [SEED]` packs and signs (on VEL OS: tar and zstd ports, monocypher); `velimg check` names the signer from `/etc/velimg/keys` and `~/.config/velimg/keys`; `velimg install IMG DEST [--accept]` refuses a bad signature, wants `--accept` for an unknown key or none, and reads the tar itself with vpkg's rules (names inside `Name.app/`, no `.`/`..` parts, only files, folders and links to a name next to them), unpacking into a hidden folder that is renamed into place. Double-clicking a `.velimg` (associations) opens an installer window naming the signer, with a warning for unknown or unsigned ones, and Install for me (`~/Applications`) or for everyone (`/Applications`, through vauth). The kernel has the extended attributes for the mark (`kernel/fs/ext2.c`, `xattr` in a terminal). **The window** shows the app's icon to drag onto My apps or Everyone's apps over the developer's background picture, a progress bar, then Open and Move the image to the trash. `fetch` marks what it downloads (`user.xdg.origin.url`), the installed app keeps the mark, and `velrun` asks once at its first start. **Left:** the mark on NetSurf's downloads (its port needs a rebuild) |
| M54c | Done | Bundles: updates and permissions | **Updates**: an app's `Info` names a signed feed (as Sparkle does on macOS); a vsvc timer checks feeds once a day, the panel shows a badge, and an update replaces the bundle only when the app is closed, signed by the same key as the installed one. **Permissions**: bundles run under the M38a filter with the permissions their `Info` declares (network, camera, microphone, files outside `~/.config/<id>`); other files reach the app only through the file dialog, which runs outside the app and passes the chosen fd (a "powerbox", like macOS's sandbox); Settings lists each app's permissions and can take them back | An app updates from its feed only when closed; a bundle without the network permission cannot open a socket; an app opens a file in `~/Documents` only through the dialog **As built (part 1):** **updates**: `velimg` writes the signer's key into an installed bundle (`Signer`); `velimg update IMG BUNDLE` replaces it only with an image of the same app signed by that key, and not while one of its programs runs (`/proc/PID/status` got a `Path:` line, the program's path); `appupdate`, a user service every user gets (`every=1d`), reads each bundle's `feed=` (an http(s) URL through `fetch`, or a path; its first line `VERSION IMAGE`) and updates bundles to a newer version. **Permissions**: `velrun BUNDLE [ARGS]`, which the dock, the panel and file associations now start bundles through, runs only installed bundles, makes `~/.config/<id>` and `~/.cache/<id>`, sets no_new_privs and, unless `permissions=` names `network`, the M38a filter refusing sockets. The panel shows a badge and says which app to close for a waiting update. **Files**: without `files` in `permissions=` an app sees its own folder, `~/.config/<id>`, `~/.cache/<id>` and the system's programs and fonts; the kernel refuses the rest (`SYS_PATHS`), and it has its own process and network namespaces. A file reaches it from the file dialog, which `velrun` runs outside the app, or by being opened with it. wm gives such an app no other windows, clipboard types or screen. Settings lists the apps that declare `network` or `files` and can take each back. **Left:** camera and microphone (M66), and files dropped on such an app |
| M55a | Partly done | Several users at once: sessions | Today one wm owns `/dev/fb0` and `/dev/input`, so one user has the desktop (SSH logins already run side by side on ptys). A session manager (a vsvc service, M53a, like logind): each login is a session with an id, a user, a seat or none (remote), an active/background state and its processes (a session id inherited across `fork`, so log out can end every process of it, and `vsvc` user instances are per session). **wm gets a headless backend**: it draws into memory and has no screen or input of its own unless the session manager gives it the seat's fb and input fds; switching users hands them over (the old wm stops presenting and keeps running), giving **fast user switching** from the vel menu and the greeter. Per-session pieces: `/run/user/<uid>` (tmpfs, M45c) for sockets, soundd per session or one soundd that mixes only the active seat's session, the clipboard per session. **Fairness between users**: CPU shares per user in the scheduler (each user's threads as a group, so one user's `make -j` does not starve another), memory and process limits per user, disk quotas (M51c); `/proc` shows only your own processes unless you are root (`hidepid`) | Two users are logged in at once, each with their own desktop; switching between them from the vel menu takes under a second and keeps both sessions' apps running; one user's CPU-bound job leaves the other's desktop responsive; logging one out ends all its processes and nothing of the other's **As built (part 1):** **login sessions** in the kernel: each process has a login id, inherited across `fork` and kept across `setsid`; `SYS_LOGIN` (root only) makes one, joins it or signals every process of it, and `/proc/PID/status` shows it (`Login:`). init gives the desktop session one (vsvc `--user` and wm join it), makes `/run/user/<uid>` (`XDG_RUNTIME_DIR`), and at log out sends SIGTERM, then SIGKILL two seconds later, to every process of it, also those that left wm's tree, and removes `/run/user/<uid>`. **`/proc` hides other users' processes** from everyone but root (Linux's `hidepid=2`; what `kill` may signal is unchanged). **As built (part 3):** a headless wm and fast user switching (§7, "How M55a works"). **Left:** at the machine soundd mixes the sessions in the background too (a session over the network has its own), and disk quotas (M51c first). **As built (part 2):** **limits** (`SYS_RLIMIT`): descriptors, processes of a user (200 unless root raises it, so a fork bomb leaves root room) and address space, inherited; **users take turns** on each cpu: the next thread is one of another user if one waits, here or at another cpu (24 busy programs of one user against 4 of another on 4 cpus: about 60 to 40). Left there: memory per user rather than per process, and weights |
| M55b | Done | Remote desktop: VNC | A remote session is a headless wm (M55a) whose screen is sent over the network instead of to `/dev/fb0`. First VNC (the RFB protocol: simple, open, clients for every system): an RFB server inside wm or beside it, fed by wm's changed rectangles (M40c) with raw, ZRLE and Tight (JPEG via libjpeg-turbo, M35d) encodings, keyboard and pointer back as input events, the clipboard, the remote window's size set by the client. A connection lands at a **greeter** (the user logs in with their password, so VNC's weak passwords are never used), then gets a new session or **reconnects to the user's disconnected one**, as on a Windows server; sessions survive a dropped connection. Not exposed to the network by default: reached through an SSH tunnel (M55d) or allowed in the firewall (M56) by choice | A VNC client on Windows connects through `ssh -L`, logs in at the greeter, works on a desktop while another user uses the machine's screen, disconnects, reconnects and finds its windows as it left them **As built:** §7, "How M55b works". Checked with a client of our own (`tools/rfb.py`), not yet with one on Windows |
| M55c | Partly done | Remote desktop: RDP | RDP for Windows' built-in Remote Desktop client (`mstsc`) and good compression: FreeRDP's server library (Apache 2.0) on the same headless wm, or a server of our own for its core if FreeRDP's dependencies (OpenSSL; check its mbedTLS support) cost too much; TLS with a certificate made at install, login at the greeter (as M55b) rather than NLA/CredSSP at first; graphics through RemoteFX/GFX codecs, clipboard, sound redirection from soundd, dynamic resolution, several monitors; a **Settings → Sharing** page (Remote desktop on/off, who may connect, the port) | `mstsc` from Windows logs into VEL OS, plays sound, copies text both ways, resizes with its window, and three users work at once in their own sessions **As built:** a server of our own (§7, "How M55c works"), checked with a client of our own (`tools/rdp.py`). **Left:** a try with `mstsc` itself, RemoteFX or H.264, several monitors, choosing who may connect |
| M55d | Partly done | Remote login: SSH | Finish what M30c left for SSH and make it a normal service: Dropbear started by vsvc, host keys made at install (shown in Settings so the first connection can be checked), `~/.ssh/authorized_keys`, interactive shells with Ctrl-C, `scp`, and SFTP (Dropbear has no `sftp-server`: OpenSSH's one is used with it, or move to OpenSSH, which builds without OpenSSL); safe defaults: key login only, no root login, a login rate limit (M46b); port forwarding for M55b's tunnel; an `ssh-agent` on the keyring (M53c); **Settings → Sharing → Remote login** on/off, which also opens or closes the port in the firewall (M56) | From the Windows host, `ssh` with a key gets a shell where Ctrl-C works, `scp` and `sftp` copy files, a password login is refused, and turning Remote login off closes port 22 **As built:** §7, "How M55d works". **Left:** an `ssh-agent` on the keyring |
| M56 | Partly done | Network: firewall and ports | One filter for inbound and outbound traffic, in the kernel, since sockets and lwIP both live there: lwIP's IP input and output hooks for packets, and checks at `bind`, `connect`, `listen` and `accept`, where the kernel knows **which uid and program** owns each socket (a user-level firewall on Linux has to guess that). Rules: **inbound** denied by default except replies to connections we made, ICMP echo and DHCP; a port opens only while a service that declares it is enabled (`listen=tcp/22` in a M53a service file, or a M54a bundle's permission), so ports follow services instead of a list kept by hand; **outbound** allowed by default, with per-user and per-app rules (a bundle without the network permission cannot connect, M54c; an optional prompt on an app's first connection, like Little Snitch); ports under 1024 opened by vsvc and passed to the service (socket activation), so no service needs root to listen; rate limits on new connections; logs of what was refused. Forwarding and NAT for VMs and containers (M52, M38b), since lwIP has no NAT. Tools: `vfw` (rules, a list of open ports and of which program holds each socket, like `ss -tulpn` from `/proc/net`) and a **Settings → Firewall** page | A port opened by a test server is unreachable from the host until its service declares it; turning off Remote login closes 22; a program run as a user with an outbound rule against it cannot connect; `vfw ports` lists every listening socket with its program and user; a VM behind NAT reaches the internet **As built:** §7, "How M56 works", NAT for virtual machines included. **Left:** a prompt on an app's first connection, bundles that declare a port; sockets opened by vsvc for ports under 1024 (services start as root for now) |
| M57a | Partly done | Cluster: nodes and jobs | Several VEL OS machines that trust each other and take work. Not a single system image (one kernel spread over machines, as MOSIX or Kerrighed tried): sharing RAM over a network is a hundred times slower than local RAM and one machine's crash takes the rest with it, so work moves to where the memory is instead. A node agent (a vsvc service, M53a) on each machine: membership by explicit join (an admin adds a node's ed25519 key; mutual TLS with mbedTLS between agents, or SSH from M55d), discovery on the LAN through mDNS (M43), each node's CPUs, free RAM, disk and load reported from `/proc`; jobs (a command, its input files by hash, the toolchain it needs, CPU and memory it asks for) placed on the least busy node that has room, outputs returned and cached by hash; a node that disappears has its jobs run again elsewhere. `vcluster nodes/run/status` and a page in Task manager | `vcluster run` on four machines spreads 100 jobs over them, a node pulled from the network mid-run has its jobs redone elsewhere, and an unjoined machine's agent is refused **As built:** §7, "How M57 works"; `make test-cluster` does this with five virtual machines. **Left:** finding machines on the network through mDNS (the line that joins them is carried by hand) |
| M57b | Partly done | Cluster: distributed builds | `make repo` (all of VEL OS and its ports) on the cluster, two levels: **whole ports** on different nodes (the graph from each recipe's `#depends=` lines; LLVM, Python and the rest are independent until they install), and **single compiles** of the big ports through distcc or icecream (icecream also ships the toolchain to the nodes); a content-addressed cache (inputs' hashes → the built `.vpkg`), so an unchanged port is never built again by any node. Needs **reproducible builds** first (fixed timestamps with `SOURCE_DATE_EPOCH`, sorted tar entries, no build paths in binaries), so two nodes produce the same bytes and a cache hit can be trusted; the build machine's own sysroot hash is part of every job. Works with WSL hosts as nodes too | `make repo` on four machines is at least three times faster than on one, written down; building twice on different nodes gives byte-identical packages; a second run with nothing changed takes minutes **As built:** §7, "How M57 works": `make repo CLUSTER=1`. Six ports built by two nodes are byte for byte the same (`make test-cluster-local`: 33 s, and 1 s from the cache). **Left:** the time of a whole `make repo` on four machines, which needs four machines |
| M57c | Proposed | Cluster: general computing | For other work than builds: MPI (MPICH or Open MPI port) for programs written for clusters, and a batch queue on M57a (submit a script with its CPU and memory needs, it runs when room is free); remote memory and process migration stay out | An MPI example program runs on all nodes; a queued job waits until a node has the memory it asked for |
| M58a | Done | Cluster storage: prerequisites | What any shared storage needs on each node: **FUSE** in the kernel (user-space filesystems: sshfs, a cluster filesystem's client; a `/dev/fuse` device and the FUSE protocol, so existing FUSE programs port unchanged), the NFS and SMB servers and an NFS client (M51c), M45c's journal, the mirror block layer (M51c), extended attributes (M54b), and a **Go** port or the Linux ABI (M50a), since most modern storage software (SeaweedFS, MinIO) is written in Go (Go binaries are static, so `GOOS=linux` builds run under M50a without porting Go itself) | `sshfs` mounts another VEL OS machine's folder; a Linux Go binary runs. **As built:** `/dev/fuse` (`kernel/fs/fuse.c`, protocol 7.31), `user/fuse.h` for filesystems of our own, `sshfs` (tested against a second SSH server on the same machine, not yet between two), Go through M50a, `nfsd` (NFS 3) and `smbd` (SMB 2.1), both tried with Linux's own clients, not yet with Windows and macOS |
| M58b | Done | Cluster storage: replicated files | Files spread over the nodes' disks, every piece on at least two machines, one namespace for all. Two ways, to choose after M58a: **port** SeaweedFS (Apache 2.0, Go, small, file and S3 access, FUSE mount) through M50a, or GlusterFS (C, FUSE); or **write** a small one: a content-addressed chunk store on each node, a metadata service replicated with Raft (three nodes, so one can fail), N-way replication with repair when a node is gone, exported over NFS, SMB and an S3-style HTTP API. Writing it is more work but stays in C and in VEL OS's trust model; porting gets a proven system sooner. Ceph is out (far too large) | Files written through the mount are readable from every node; pulling the power from any one node loses nothing and the missing copies are rebuilt; Windows mounts the same files over SMB **As built:** the second way, `vstore` (`user/vstore.c`), without an HTTP API; exported by `nfsd` and `smbd` like any folder. `make test-cluster` pulls one of three machines |
| M59a | Partly done | Disks: partitioning and formatting | M14 reads GPT; writing it is new. Kernel: partitions as their own block devices (`/dev/nvme0n1p2`-style names, which M29's installer needs too), re-reading a disk's table while running (`BLKRRPART`), hot-plugged disks appearing (M53c). Tools: a GPT editor (`vpart`: list, create, delete, resize, set type; or `sfdisk`/`gdisk` ports), `mke2fs` and `resize2fs` from e2fsprogs (M29 brings `e2fsck` from it), `mkfs.fat`, exFAT tools. A **Disk utility** app (libvui, like macOS's): disks and partitions drawn to scale, format, resize, check (fsck), mount and eject, S.M.A.R.T. health (M51c), encrypt with M36g, make and restore disk images; the installer uses the same code | A blank second disk is partitioned, formatted ext2 and FAT, mounted and used from Disk utility without a reboot; a partition grows into free space with its files intact **As built:** §7, "How M59a works". **Left:** exFAT tools on VEL OS, making partitions smaller |
| M59b | Done | Disks: TRIM and fragmentation | On SSDs the work is **TRIM**, not defragmentation: tell the drive which blocks are free so it keeps its speed and wear even (NVMe Dataset Management deallocate, ATA DATA SET MANAGEMENT through AHCI, virtio-blk discard), a weekly `fstrim` timer (M53a). On hard disks, **prevent fragmentation** rather than repair it: ext2's allocator keeps a file's blocks in its group and next to each other (preallocation for growing files), extents (M45c) describe long runs cheaply; `filefrag`/`e2freefrag` reports; an online defragmenter (ext4's `e4defrag`, moving extents) only if the reports show a need | `fstrim /` frees the blocks of a deleted 1 GiB file on a virtio disk with discard (the image file shrinks on the host); a disk filled and emptied many times shows little fragmentation in the report |
| M60a | Done | Containers: native | Isolation for VEL OS's own programs, lighter than a VM: M38b's namespaces plus what Docker-style containers add, **resource groups** (a cgroups-like tree: CPU shares and limits, memory limit with its own OOM, process count, disk I/O limit in bytes a second; M55a's per-user fairness is the same mechanism), an **overlay filesystem** (read-only image layers plus a writable top, as overlayfs does), **an address for each container** (instead of veth pairs and a bridge: there is one network stack, so its programs are kept to their own address), and a small runtime (`vrun`, C, following the OCI runtime spec: a `config.json` and a root folder) pulling OCI images from a registry (HTTPS, layers as tar). Images hold VEL OS binaries; Linux images need M60b or M60c. Not yet: `vrun exec`, logins at registries | A VEL OS nginx image runs in a container with its own network address, a memory limit that kills only it, and a read-only base layer shared by two containers |
| M60b | Partly done | Containers: Docker through a Linux VM | What macOS and Windows do: Docker images are Linux programs, so run them in a small Linux VM (M52b's hypervisor, an Alpine-based image with dockerd) with the `docker` CLI on VEL OS talking to it over a virtio-vsock socket, folders shared through virtio-fs or 9p, published ports forwarded through M56. The CLI is a static Go binary, so it runs through M50a without a Go port. The quickest way to real Docker, and Docker Compose comes with it | `docker run -p 8080:80 nginx` on VEL OS serves a page reachable from the host, and `docker compose up` starts a two-container app with a shared folder **As built:** `dockervm`, with 9P and QEMU's own network instead of vsock and M56; both sentences hold when it runs on Linux. On VEL OS (itself emulated, so an emulator inside an emulator: 23 minutes until Docker answers) `docker import`, `run`, a folder shared both ways and a published port have been seen, with an image of our own; not yet nginx or Compose. It runs on `/dev/kvm` now where there is AMD-V (M52b). **Left:** Docker itself tried on that, nginx and Compose on VEL OS, and a package with the image (`tools/dockervm-image.sh`, not run yet) |
| M60c | Proposed | Containers: Docker without a VM | Only if M60b's VM is the complaint: Linux containers directly on the Linux ABI of M50a, with namespaces (M38b), resource groups and overlay (M60a) exposed as Linux expects them (`/sys/fs/cgroup`, `clone` flags, `mount -t overlay`, netlink for the network setup) so `runc` and `dockerd` run unchanged. FreeBSD has not got this far with its Linux layer: expect a long tail of missing pieces | `runc` starts an Alpine container on VEL OS without a VM |
| M61a | Partly done | Installation | Takes over M29's "install to disk". **Live system**: the USB stick or ISO boots into a working desktop without touching the disk (the root as a read-only image with a tmpfs overlay (M45c, M60a's overlay), since the kernel reads no ISO 9660 today), so the machine can be tried and its Wi-Fi, sound and screen checked first. An **Installer** app (libvui; a text-mode version for servers): language and keyboard first (to type the rest); a disk: **erase and use the whole disk**, **install into free space** next to another system (reusing an existing ESP, Limine chainloads Windows Boot Manager), or **custom** through Disk utility (M59a); encryption with a passphrase (M36g); the layout written by the same code as Disk utility (ESP FAT32 512 MiB, root ext2 or ext4 from M45c), files copied from the image with a progress bar and checked against their hashes, `vboot.efi` and Limine installed, Secure Boot keys if M36f is on; a **UEFI boot entry** through runtime services (`SetVariable`: new in the kernel, which today does not call UEFI after boot) with the fallback path `EFI/BOOT/BOOTX64.EFI` kept; per-machine secrets made on the target (SSH host keys, the random seed, a machine id), never copied from the image. **Unattended install** from an answer file on the stick (disk, user, network, services; for servers and cluster nodes, M51a and M57a); an **OEM mode** (install now, the buyer meets onboarding at first boot); a **Recovery** Limine entry that reinstalls the system and keeps `/home` | In QEMU and on the real machine: installs from the USB image onto an empty disk, and next to Windows on a disk with free space (both still boot from the Limine menu); an encrypted install asks for its passphrase at boot; an answer file installs with no keys pressed; Recovery reinstalls and the user's files are still there **As built (part 1: live system, text installer, answer file):** §7, "How M61a works". **As built (part 2: the Installer app, beside another system, encryption, the firmware's boot entry, OEM mode, Recovery):** same section. **Left:** an installation disk that itself starts with Secure Boot on. **The real-machine half is skipped: needs real hardware** |
| M61b | Partly done | First-boot onboarding | On the first boot after M61a (or after OEM mode), the greeter runs a **Welcome** assistant instead of the login screen, one step per page, back and forward, each step skippable and each one changeable later in Settings, because it writes the same `~/.config/vel/settings` and system files through the same code (M37d), with no separate path. Steps: **accessibility** from the first page (larger text, high contrast, keyboard only, as macOS offers; the screen reader once M64 is there); **language and region** (the languages M63 has translations for; country → suggested time zone, keyboard, date and number formats); **keyboard** with a field to try it; **network** (wired is automatic, Wi-Fi from M33b, can be skipped); **date and time** (set automatically by SNTP on or off, time zone from a list or a map, 24-hour clock); **location** only with consent (a time zone guess from the IP, nothing stored otherwise); **account** (full name, a username derived from it and editable, password with a strength hint and a confirmation, a picture, "log in automatically" off by default, the first account is an admin); **appearance** (dark or light, wallpaper from the picker, interface size); **privacy and updates** (check for updates, send crash reports, remote login: all shown, the last two off by default); **restore** from a backup (M53d) or skip; then the desktop with a short optional tour (vel menu, dock, store). The system part runs once; a new user made later gets only the personal steps (appearance, picture, privacy) at their first login | A fresh install boots into the assistant, every step's choice shows up in Settings afterwards, skipping all optional steps still leaves a working account, and a second user created later sees only the personal steps **As built:** see "How M61b works". **Left:** the network, location and privacy pages (a wired network needs none, and nothing here sends data), the user picture (nothing shows one yet), the tour, and OEM mode as an installer option of its own |
| M62 | Done | Debugging on VEL OS | Today a program is debugged from outside, with gdb on QEMU's stub, or with prints. **Kernel**: `ptrace` with Linux's requests and numbers (attach, seize, continue, single step, registers and FPU state, memory, stops on signals, system calls, `fork`, `execve` and new threads), so ports need few patches; only a process of the same uid that is not setuid may be traced, root any, and never across a pid namespace (M38b) or out of a system call filter (M38a). `/proc/PID/maps` and `/proc/PID/mem` under the same rule. **Ports**: `strace` with VEL OS's own system call table, then `gdb` (needs GMP and MPFR, and Python from M35b is optional) with threads through mlibc; LLDB from the LLVM port only if gdb does not fit. **Crash reports** (M53c): user programs and ports built with frame pointers (`-fno-omit-frame-pointer`, as the kernel is), the kernel walks the dying thread's frames with checked user reads and writes module and offset for each, `crashd` turns them into function names with the symbols that are there. Core dumps for gdb to `/var/crash`, off by default (they hold the program's memory, passwords too), readable only by the program's user | `strace ls` lists its system calls; gdb on VEL OS sets a breakpoint in a threaded program, steps, prints a variable and attaches to a running one; a user cannot trace another user's process or a setuid program; the report of a crashing test program names the functions that led to the crash **As built:** §7, "How M62 works" |
| M63 | Done | Translations | The interface is English only, though text in any script draws (M39a) and M61b asks for a language. `gettext`-style catalogs: `_("text")` in VEL OS's own programs and libvui (its dialogs and menus), one compiled `.mo` file per program and language in `/usr/share/locale`, or in a bundle's `share/locale` (M54a); check first whether mlibc's `gettext` is enough, else a small reader in libvui. Plural forms; English is the fallback for a missing text. The language is a key in `~/.config/vel/settings` (M37d), set in Settings and by M61b, and exported as `LANG` to the session so ports follow it; dates, numbers and the first day of the week by region (`LC_TIME`, `LC_NUMERIC` in mlibc). Layouts must take longer texts, and mirror for right-to-left languages. The build collects the texts (`xgettext`) and reports what each language lacks. Czech first, then one right-to-left language to prove the mirroring | With Czech chosen in Settings, the panel, dock, greeter, Settings, Files and Editor are in Czech after the next login, with Czech dates and plurals; a text without a translation shows in English; `make test` finds no label cut off in Czech; a right-to-left language mirrors Settings **As built:** see "How M63 works". All of VEL OS's windows are in Czech (Hebrew, which proved the mirroring, was removed again); the week starts on Sunday in Israel and the US, Czech has a decimal comma. **Left:** what command-line programs print, and month and weekday names of `strftime` |
| M64 | Done | Screen reader | For users who cannot see the screen; M37e and M61b cover larger text, contrast and the keyboard only. **Accessibility tree**: libvui gives each widget a role, a name, a value and a state (the built-in widgets by themselves, a program's own through a new optional op, and a label for a picture-only button), and sends focus and change events over AF_UNIX; only the reader of the same session may read the tree, since it shows what every window holds, and password boxes give no text. wm, the panel, dock and menus report themselves too. **Speech**: a port of eSpeak NG (GPLv3, so a program of its own; small, many languages, Czech too) playing through soundd (M32a). **Reader**: a user service (M53b) that speaks the focus, typed keys, menus and notifications, reads a text by line, word and letter, and stops at a key; on and off by a hotkey, in Settings, and at the greeter and on M61b's first page, before anyone has logged in. Then Qt's accessibility bridge (M41), and the terminal's new output. Braille displays are left out. Every widget must first work by keyboard alone | With the screen off, a user logs in at the greeter, opens Settings, changes the volume, and writes and saves a file in Editor by keyboard and speech alone; a password is never spoken; `make test` walks the tree of each built-in widget and finds a role and a name **As built:** see "How M64 works". The terminal's new output is said, and Qt's widgets through its accessibility interface. **Left:** SDL and NetSurf windows, the screen of a full-screen terminal program, Braille, and word by word reading |
| M65 | Partly done | Swap | Today memory pressure drops clean page-cache pages, then the OOM killer ends the biggest program (M45b). Swap gives idle anonymous pages somewhere to go, for machines with little RAM and builds the size of LLVM. **Kernel**: a swap entry in a not-present PTE, a map of slots with counts (pages shared after `fork`), a reclaim thread that picks pages by their accessed bit and balances them against the page cache, TLB shootdown before a page is written, read back on a fault with a few neighbours; kernel memory and DMA pages never go out, and neither do pages locked with `mlock` (new, for keys and passwords). **Where**: a swap partition (its GPT type, made by M59a's tools and M61a's installer), later a file. **Always encrypted** with a random key made at each boot (`crypt.c` from M36g, which must learn a second volume, and wants AES-NI first), so a pulled disk shows nothing. `swapon`, `swapoff`, and used swap in Task manager; the OOM killer acts when swap is full too, or when the machine only swaps. Measure compressed swap in RAM (as zram) before writing to a disk. No hibernation: that would need a kept key and is a separate step | In a VM with 512 MiB of RAM, a program that touches 1 GiB finishes with the right contents and the desktop still answers; without swap the OOM killer ends it as before; the swap partition read from the host has none of a known string; `swapoff` brings everything back **As built:** see "How M65 works". `mlock`, a swap file and compressed swap came later (measured there). **Left:** pages shared since a fork, a few neighbours read with each page, noticing a machine that only swaps |
| M66 | Planned | Camera | M54c lists a camera permission, but there is no camera to guard. USB webcams through the **USB Video Class** (UVC), which built-in laptop cameras mostly are too: xHCI gains isochronous transfers (it has none today; USB headsets need them as well), then a UVC driver (formats and sizes, probe and commit, MJPEG and YUY2 frames, brightness and exposure) as `/dev/video0` with the part of V4L2's ioctls that programs use (list formats, `mmap` buffers, stream on and off), so ports work unchanged. MJPEG is decoded in user space with libjpeg-turbo (M35d). **Privacy**: the device is root's; a program gets it from a small camera service that checks M54c's permission, asks the first time, and has the panel show a dot and the program's name while the camera is on. A **Camera** app (libvui): live picture, photo, choice of camera. The microphone, for M54c's other permission, needs recording in the sound drivers and soundd (M24 left it out) and goes behind the same service and question. MIPI cameras of newer laptops (Intel IPU6) are left out. QEMU emulates no webcam: tested with a real one passed through (`-device usb-host`) | A USB webcam passed through to QEMU shows a live picture in the Camera app and takes a photo; a bundle without the camera permission cannot open it; the panel shows which program uses the camera, and stops showing it when that program ends **Skipped: needs real hardware.** (a USB webcam; QEMU emulates none) |
| Later | — | Unscheduled | (empty: its items became M38 to M44 on 2026-12-13) | |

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
  clients need AF_UNIX, and the UI library (M26g); then the smallest session that replaces the console (M27:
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
- **M26 in seven parts (M26a–M26g),** each one testable on its own. The debug checks and
  stack guards come first (M26a), so every later part runs under them. Threads and
  high-resolution timers (M26b) come next: SDL audio, and many ports, need threads,
  and threaded programs make the timers matter. The page cache and links (M26c) are
  the biggest kernel change and stand alone. Terminals (M26d) and AF_UNIX (M26e) are
  what M27's terminal and late clients need. M26f gathers small, independent pieces
  (hot plug, `/proc`, hashed passwords, DNS and time) that only have to land before
  M27. M26d–M26f don't depend on each other and can go in any order. M26g is user space and needs
  only M23: the UI library comes before M27 because the greeter (a password box, a button) and the
  panel are its first real users, so they aren't written against raw pixels and rewritten later.
- **M28 in seven parts (M28a–M28g),** each testable on its own. Input (a), window management (b)
  and fonts (d) don't depend on each other and can go in any order; a gives the quickest visible
  gains (repeat and Czech in the terminal). Several windows and the clipboard (c) need b's protocol
  changes, and virtio-gpu (e) needs b's resize. The apps (f) come once a, c, d and e are there, and
  the package store (g) last. b changes the wm protocol the most, so it touches paint, term, SDL's
  driver and the `make test` clients; c is the biggest libvui change (the one-window global).
  Shortcuts: full-size buffers instead of fd passing for resize, a text-only clipboard, a flat
  Czech key table.
- **Packages first (M25).** The command-line part needs only M21 (shared libraries) and
  `fetch`, so nothing holds it back, and from then on new ports can reach a running system without
  a new image. An installed system (M29) has no other way to update itself. Signed indexes rather
  than TLS keep it off the TLS work (M31a). How many ports it can offer grows with M26 (threads,
  symlinks, ptys, AF_UNIX); the graphical store comes in M28, built on M26g's UI library.
- **Installer and laptops last (M29).** What gets installed should be the finished system: it
  boots to the desktop (M27–M28), keeps hashed passwords (M26f) and updates itself with `vpkg`
  (M25). The laptop work also builds on M26: S3 resume has to restore M26b's one-shot LAPIC
  timers, so it is written once against them; a USB Ethernet adapter or a phone is usually plugged
  in after boot (M26f's hot plug); and `e2fsck` at boot matters most once M26c's block cache writes
  back instead of through.
- **After M29: the internet, then the apps (M30–M36).** Order by what blocks what:
  - **M30 first.** The `fd_get` use-after-free and the weak random source are bugs in what
    everything else stands on, and TLS, SSH and a browser all need `getrandom`; M30b's `epoll`,
    `socketpair` and big `PROT_NONE` reservations are what Chromium, Python and SSH stop on.
  - **M31 before any browser.** A browser that cannot do https is a toy. TLS also unblocks
    `git clone`, a secure `vpkg` mirror and M36. IPv6 and SSH (31b) are independent of the rest.
  - **Browser in two tiers (M34).** NetSurf (34a) needs only M31a, M28c and M28d, so it can be
    pulled in front of M32 and M33 and gives a working browser early. Chromium (34b, 34c) is a
    separate bet: a 100+ GB cross-build, patches to rebase on every release, and a security duty
    to follow it. 34a ends with a decision gate: is NetSurf enough, or is the Chromium upkeep
    worth it? Alternatives to cost are WPE WebKit and Servo.
  - **Desktop services (M32) before big GUI ports.** The apps in M35 want a file dialog, a mixer
    and file associations; without them each port patches in its own.
  - **Laptop polish (M33) needs the hardware.** M19 is still open. Touchpad, backlight and Wi-Fi are
    written against the real machine, not QEMU; if there is none, skip M33 and do M35/M36 first.
  - **Ports (M35) are ordered by what they prove,** not by popularity: command-line tools shake out
    ptys and signals, Python the threads and `dlopen`, SDL apps the graphics and audio, media the
    sound server and codecs.
  - **Updates and trust last (M36).** Updating a system makes sense once the system is finished and
    https exists. Secure Boot and disk encryption want the installer (M29) to carry them.
  - **Dependencies:** M30 → M31 → M34a; M30b → M34b → M34c; M28c + M28d → M34a; M32a → M34c, M35c, M35d;
    M32b → M35; M29 + real hardware → M33; M31a + M29 → M36.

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
  with the kernel. `drivers/uacpi_port.c` is its kernel API and the only file that includes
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
  M26f added `clock_settime` and a time zone (see "How M26f works").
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
  offset. Renaming over a file puts the new one into the name's entry in one write, so a power cut leaves the old file or
  the new one (`vupdate` replaces the kernel so). FAT12/16 are not supported. The FSInfo free count is set to unknown on mount.
- **Locking.** Each mounted filesystem has one sleeping mutex (`struct mutex`, `core/sched.h`),
  held across its disk I/O. A waiter first spins, for 100 µs at most, while the holder is on a cpu, and an unlock wakes
  one waiter. *Measured* (4 cpus in QEMU without KVM, four processes at once, operations a second before → after that and
  the page cache's own lock for lookups): page faults on a cached file 259 → 1131, create and delete on tmpfs 2189 → 4016,
  open and read 3166 → 4405, create and delete on ext2 726 → 794. The kernel heap's lock cost 3 % of one cpu at most.
  What is left: one process alone still opens files faster (12000) than four together, since each filesystem has one lock;
  and four forking processes wait for `vmm_lock`, held while a fork copies its page tables (1.7 of 4 cpus).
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
- **Not done:** hubs (M19 added them), hot plug and stall recovery (M26f added them), key repeat (wm does it, M28a),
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
  legacy descriptors, 32 each way) and the original e1000 (82540EM, and VMware's 82545EM), added after M24 to the same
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
  kernel in 100 ms `lwip_poll` slices (`poll` and `epoll` since M51b do not), so a signal (Ctrl-C, SIGKILL) ends any wait. lwIP's own waits
  can't be cut short. `poll` works on sockets; other files count as ready. Not there yet:
  `setsockopt`/`getsockopt`, `sendmsg`/`recvmsg`, SIGPIPE, close-on-exec, IPv6.
- **Names.** mlibc resolves them itself: `/etc/hosts`, then DNS to the server in
  `/etc/resolv.conf` (since M26f a link to `/proc/net/resolv.conf`: the server DHCP gave). mlibc also needs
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
  At first only what was plugged in at boot; M26f polls the hub's status endpoint (hot plug).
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
- **Root only:** `reboot`, raw sockets (`ping` is setuid root for that), signalling other users' processes (Linux's
  rule: the sender's real or effective uid must match the target's real or saved uid).
  `kill(-1)` signals every process the caller may signal but init and itself.
- **sudo.** `/bin/sudo` (setuid root, 4755) runs a command fully as root for members of group
  `wheel` (`/etc/group`; `user` is one) who type their own password; so `sudo shutdown`.
- **Login.** init (root) runs `/bin/login`, which checks `/etc/passwd` and `/etc/shadow` (0600,
  sha512-crypt hashes since M26f), hands `/dev/fb0`, `/dev/kbd` and `/dev/mouse` (root's, 0600, at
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
- **Ports:** GNU make (`/usr/bin/make`), dash (`/bin/dash`, the shell for scripts, make and
  typing: VEL OS's own `/bin/sh`, the login shell, greets and starts it), zlib (a static library for git) and git (`/usr/bin/git`
  alone: its built-in commands need no other files; no threads or Perl; `git-remote-http` came with M49b).
- **Self-hosting.** The kernel build lives in `kernel.mk`, which the Makefile includes and which
  needs only make, a shell, clang and ld.lld (no `find`: make's wildcard lists the sources). Every
  image carries it with `kernel/` and `linker.ld` in `/usr/src/vel-os`; `/bin/selfhost` (a dash
  script) runs `make -f kernel.mk -j4` there and writes `build/kernel.elf` over Limine's
  `/boot/kernel` on the ESP (`/boot/boot/kernel` in VEL OS, which mounts the ESP on `/boot`), so
  the next boot runs the kernel VEL OS built. make's `-j` needs no `pselect` (it is built without:
  SIGCHLD interrupts its read instead) and no named pipes (`--jobserver-style=pipe`). The root filesystem grew to 1 GiB for it (1.5 since `base`, M25).
- **Not done:** threads (`pthread_create` fails; M26b added them), symlinks and hard links (M26c), `setsid`, writable
  shared mappings (M26c), `statvfs`, file mappings that share pages (each `mmap` copies; M26c), message catalogs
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
  `EV_ABS` `ABS_X/Y`, then `EV_SYN`. PS/2 keyboards and mice (`arch/x86_64/keyboard.c`: one
  handler and lock for both, as they share the i8042's data port; a wheel, but only a mouse that is there at
  boot) and USB boot keyboards and mice feed it, and USB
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
- **The boot logo** (issue 30): `console_init` draws it over the empty console, and until something ends it the text
  only goes into the grid, as above (the serial line and `/dev/kmsg` have it all the same). What ends it: Esc
  (`tty_input`), a read of the console's terminal (the passphrase of an encrypted disk, the text login), a panic, and the
  first write to `/dev/fb0`. With `text` or a test on the kernel command line there is none.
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
- **Shortcuts:** a panic while wm runs isn't drawn (the console is paused); one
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
  SDL had no threads here, so the video driver's `PumpEvents` ran the program's audio callback. Since
  M26b SDL uses pthreads and its own audio thread: the driver's `PlayDevice` is a blocking write to
  `/dev/dsp`, as in SDL's other OSS-style drivers.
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

- **The sound server (M32a, `user/soundd.c`, protocol in `user/sound.h`).** init starts `soundd` as
  root; it owns `/dev/dsp` (the session no longer chowns it to the user) and listens on `/tmp/sound`
  (AF_UNIX, mode 0666). A client sends frames of an 8-byte header (type, length) and a payload: PCM in
  the card's format, a client volume or the master volume (percent). Each client has a 16 KiB buffer
  and soundd stops reading a full one, so its write blocks at the card's pace. Every round soundd takes
  up to 4 KiB from each client, adds them with their volumes, scales by the master volume, clips, and
  writes the result to the card; it opens the card for the first sound and closes it after 200 ms
  without any. A closed client's buffered audio still plays. The SDL driver connects to soundd and
  falls back to `/dev/dsp` when it isn't running; `soundd master N` and Settings' volume buttons set
  the master volume. `make test` runs soundd, plays a second from one client and from two at once (the
  two take under 1.4 times as long, not twice), checks a bad frame ends the connection and the
  master volume is accepted.
  Not done: resampling (clients send 48 kHz stereo; SDL converts), SDL setting a per-client volume,
  reading the volume back (Settings shows no level, only buttons), a mix whose output was never
  listened to or recorded (the test checks timing, not the samples), the SDL change itself (the SDL
  port isn't built in the test environment: written, not compiled), DOOM plus a media player (no
  player yet), and a sound-server socket the session's user can't be raced to in `/tmp`.

- **How M32b works (partly done; `user/vui/vui.c`, "desktop integration").** libvui gained
  `vui_file_dialog(title, save, dir, cb, ctx)`: a window with the folder's entries, a name box and Open or
  Save and Cancel; a double click on a file or Enter in the name calls `cb` with the full path and closes
  it (it keeps its own directory, so the program's working directory doesn't move). `vui_message_box`
  is a text and an OK button. File associations are the table `/usr/share/associations` (lines
  "extension program", the file manager's old hard-coded image list, now data; `edit` when nothing
  matches); `vui_open_file` starts the program through wm, and the file manager uses it. The clipboard
  holds an image besides the text (`/tmp/clipboard-image-<uid>`: width, height, pixels): the viewer's
  Ctrl+C copies the picture it shows and paint's Ctrl+V pastes it at the top left. The editor's Open and
  Save As use the dialog (and a failed one shows a message box). `make test` checks the image round trip,
  the table, a message box and a dialog driven by keys (name, Enter, the callback's path).
  Menus and trash (added later): `vui_menu(title, items, count, cb, ctx)` is a **popup**: wm's
  `WM_REQ_POPUP` (before the first present) makes the window bar-less, shown at the pointer (kept on
  the screen), above the other windows and the panel, and it gets the pointer; a click anywhere else
  (which goes on to what is under it) or Escape sends it `WM_CLOSE`; one popup at a time. A click or
  Enter on an item calls `cb` with its index and closes it. (M37b's `vui_menu_open` has submenus, separators, icons and shortcuts, and opens by a widget.) The
  file manager's Actions button opens one: move the selected entry to the trash, empty the trash, show
  it (`user/trash.h`: `~/.trash`, a rename, so within one filesystem; a taken name gets .1, .2;
  emptying deletes folders recursively; restore is below).
  **Drag and drop**: `WM_REQ_DRAG` (while the left button is down in the sender's window) makes a label follow the
  pointer; when the button goes up over another window it gets `WM_DROP` with the position in it. The
  payload is a string in `/tmp/drag-<uid>` (`vui_drag_start`, `vui_drop_payload`, `vui_on_drop`); a
  list can report a row dragged out (`vui_list_on_drag`). The file manager drags a file's path and the
  editor opens what is dropped on it. The dock takes drops too: an app's payload is `app:` and its file in
  `/usr/share/apps` (or its bundle's path), from a dock tile, the search or the file manager's Applications;
  while it is over the dock wm sends `WM_DROP` with c = 1, for the mark between the tiles. `make test` checks the trash functions, a menu driven by keys,
  and, with a wm fed pointer events through `/dev/input`, a drop landing at the right place in the
  other window (and not in the first), a popup at the pointer receiving it, and a popup closed by a
  click elsewhere and by Escape.
  **Tabs, scroll areas, tooltips, notifications and the volume applet** (the rest of M32b's widgets).
  libvui widgets can be `VUI_HIDDEN` (not measured, placed, drawn, hit or focused) or `VUI_CLIP` (what
  is under them is drawn only inside their box). `vui_tabs` is a row of buttons over pages (the shown
  tab is in brackets, 16 at most). `vui_scroll(parent, height)` returns a taller box to fill; the
  wheel scrolls it and a thumb shows where it is (the whole window is laid out and drawn again on each
  step). `vui_tooltip(widget, text)` shows a line by the pointer after 600 ms on the widget or
  inside it, drawn over the window's widgets, in a fixed pale yellow. Notifications are the
  panel's (`user/notify.h`, below), and Print Screen says with one that it saved a PNG. The panel has `-` and `+` beside a "vol N%" label: they
  change soundd's master volume by 10 and notify. soundd answers `SOUND_GET_MASTER` with the volume;
  frames on different connections are handled in no fixed order, so the panel sets and reads on one
  connection (`sound_set_master`). `make test` checks the tabs' pages and the tab shown, a scroll
  area's steps and its end, a tooltip appearing after the delay and going away, the soundd query, and,
  with a wm fed key events, a notification's pixels on the screen and the PNG that Print Screen writes.
  A list can also report a right click (`vui_list_on_context`: the row is selected, then the callback; the
  file manager opens its Actions popup there). Not done:
  a battery applet (needs M29's ACPI), drags of
  folders and of text, a drag cursor, and tab and scroll keys (the wheel and clicks only).
  The Actions button, the drag from the file
  manager, the panel applet and a double click in the file manager were not tried by hand; the drag
  payload file round trip is not in `make test`.
  Trash restore: `trash_move` records `name<TAB>original path` in `~/.trash/.index` (hidden in the file manager); Actions, Restore from the trash, puts the selected entry of the open trash back, and fails rather than overwrite what is now at the old place.
  Modal dialogs: while a message box, `vui_confirm` (the action's name and Cancel, the default) or file dialog is open, the program's other windows
  get no pointer, key, wheel or drop events (`vui_modal_window`; they are not raised over it). Save As asks before
  it chooses a file that exists, and the file manager asks before it empties the trash. `make test` covers the
  blocking, the action and Cancel, and the overwrite question.
Menu bars: `vui_menubar` is a row of buttons, each opening a `vui_menu` (a popup at the pointer, so under the click) under its button of a static item array (one that starts with "-" has a separator above it, a tab starts its shortcut); the left and right arrows walk along the bar.

- **How M32c works (partly done).** Themes: the word in `~/.config/theme` (`light`, the default, or
  `dark`; per-user config) is read when a libvui window is created, and every window checks the file's
  time once a second and draws its program's windows again when it changed, so a running app follows
  Settings' Light and Dark buttons without a restart (`vui_theme_set` applies it at once in the program
  that sets it). Screenshots: Print Screen in wm writes the picture wm last drew (with the pointer when
  wm draws it) to `~/screenshot-TIME.png` (or `/tmp`), through `user/png.h`, a PNG writer with stored
  (uncompressed) deflate blocks, so a 1280x800 shot is about 3 MB. It is in wm because a separate
  program opening `/dev/fb0` would reset the screen mode when it closed it. `make test` checks that
  the theme changes and is saved, that the window is presented again, and the layout of a small PNG; a
  PNG of 200x150 and one of 6x4 were decoded on the host with zlib (CRCs and Adler-32 checked).
  **The lock screen** is `lock` (`user/lock.c`), a setuid-root program like sudo (it reads `/etc/shadow`)
  that checks the password of whoever runs wm. wm starts it on Ctrl+Alt+L or after the seconds in
  `~/.config/lock-idle` (Settings: Never, 1, 5 or 15 min; no file means never, which is also what the
  greeter's wm has). While wm is locked it draws the wallpaper and only that one window, centred,
  and gives only it the keys and the pointer; Alt+Tab, raising and the panel do nothing. The right
  password makes `lock` send `WM_REQ_UNLOCK` and exit. wm decides which client is the lock screen (the
  program it started, not one that asks), so another program cannot take the part, and if `lock` is
  killed instead (a setuid program can still be signalled by the user who ran it) wm starts another, at
  most one a second, and shows only the wallpaper meanwhile. Ctrl+Alt+Backspace still ends wm, and with it the
  session, which returns to the greeter and its password. To test it `/dev/input` now accepts writes
  (`input_inject`): events join the queue as if a device had sent them, for the device's owner. `make
  test` runs a wm with a client that types Ctrl+Alt+L, checks the window lost the keys and is not
  on the screen, types a wrong and then the right root password, checks none of the typing reached
  the window and that it has the keys again, and a second wm whose idle time is 2 s.
  Not done: a wallpaper picture, a network
  settings page, a lock
  screen on a pointer-only click path (the password box has the focus; the pointer is not tested), and
  locking on suspend or lid close (no power management yet).
  **Desktop colour and autostart** (M32c): wm reads `~/.config/wallpaper` (a hex colour, default 204060, read
  again every 5 s) and `~/.config/autostart` (one command line per line, `#` comments, started after the
  session's programs); Settings has four colour buttons. Checked by a wm run with both files set (colour
  pixels on screen, the autostarted program's file). Not done: a wallpaper picture and the scale factor;
  autostart has no editor.
  **File filter, clipboard types and resampling** (M32b/M32a): `vui_file_dialog` takes a `filter` of suffixes
  (".png .jpg", case-insensitive; folders always show; `vui_filter_match` is the test). The clipboard keeps any
  MIME type with `vui_clipboard_set_data`/`get_data` (a file per type in `/tmp/clipboard-<uid>-<type>`, `/` as `_`,
  `..` refused); the text and image calls keep their own files and nothing converts between types. soundd takes
  `SOUND_RATE` (8000 to 192000 Hz) and resamples that client's stereo PCM to 48 kHz by linear interpolation
  (aliasing when going down is not filtered; mono and 8-bit are not handled). `make test` checks the types, the
  filter, and that 24 kHz bytes take twice as long to play as 48 kHz ones.
  **Scale** (M32c): `~/.config/scale` holds 1 or 2 (Settings: 1x, 2x; `vui_scale_set`). At 2 a libvui window draws
  into a buffer of its own at half the size and each present repeats every pixel 2x2 into wm's buffer, so every
  widget, font and image is twice as big, the pointer and resize events are divided by two, and the window grows
  to fit its content again. Every window of every program checks the file once a second (with the theme), so
  running apps follow without a restart. Fonts are repeated pixels, not drawn again at the larger size (blocky);
  non-whole scales are not done. `make test` shows a 10x10 canvas as 400 screen pixels at 2x and 100 at 1x.
  Programs that don't use libvui (the terminal's own drawing, SDL games, wm's bars and menus) ignore it.
  **Time zone and network address** (M32c): Settings has UTC, Prague, London and New York buttons that write a POSIX
  TZ string (`CET-1CEST,M3.5.0,M10.5.0/3`) to `~/.config/timezone`; the panel sets `TZ` for
  itself, so its clock follows. *Since then* every program does (`vel_zone_apply`): a session starts with the user's zone
  (wm, the user's services, a text login), wm gives a new one to what it starts later, and libvui's programs change over
  while they run. A shell that is running keeps the old one, and the system's services have `/etc/localtime`.
  A new file `/proc/net/status` (`net_format_status`) lists each card as `name address/prefix gateway` or `name none`;
  the panel shows the first address, and re-reads the volume every 5 s so its label follows Settings. `make test`
  checks a TZ string's rules for New York and Prague in summer and the status line. There is still no page to
  set an address by hand: DHCP only.

### How M25 works

- **Format.** `name-version.vpkg` is a gzipped USTAR tar. It starts with `.PKGINFO`, `key = value`
  lines: `name`, `version` (upstream version plus a `-N` package revision), `depends` (one line per
  package, names only, no version ranges) and `desc`; the rest are the files, relative to `/`, owned
  by root, 0755 under `bin`, `lib`, `usr/bin`, `usr/sbin` and `usr/libexec` and 0644 elsewhere, as in the image.
  Only empty directories (vpkg makes the others) and no install scripts: a port that needs setup ships the result.
- **Building.** Each recipe has `version=`, `desc=` and optionally `depends=` (`sdl_mixer` needs
  `sdl2`). After `tools/port.sh` builds a port, `tools/pack.sh` packs its `build/ports/<name>/root`
  into `build/ports/<name>/pkg` (the `.vpkg`, its `.PKGINFO` and its file list), as part of every
  `make`. Packing is a separate step rather than `PKG=1` in `port.sh` (the plan), whose `build()`
  ports end inside the recipe. The port's licence texts are in its package too (`tools/licences.sh`).
- **An image from packages.** `make PREBUILT=ADDRESS` (`tools/prebuilt.sh`) unpacks a port's package from a repository
  where it would build the port, and the rest of the build does not know the difference: an image without a single port
  compiled takes half a minute. `build` in `.PKGINFO` is a hash of what the port was built from (`tools/port-id.sh`: the
  recipe's directory, the build scripts, VEL OS's headers it takes); a package is taken only if that is what is here, and
  if every port it is built on was taken too, since static libraries end up in it. The others are built, and with them the
  few ports whose build (not package) they read: LLVM for its libc++, autoconf, m4. The index's signature and the package's
  SHA-512 are checked as `vpkg` does. A change of mlibc rebuilds no port, taken or built. `PREBUILT=release` is the repository that the ports' own
  CI made of the commit of `ports/` that is here ("How M48 works").
- **Repository.** Static files, no server code: the packages, an `index` with one entry per package
  (its `.PKGINFO` plus `size` and `sha512`, entries separated by empty lines) and `index.sig`, the
  index's raw 64-byte ed25519 signature. `make repo` (`tools/repo.sh`) makes it in `build/repo` and
  signs with OpenSSL (`openssl pkeyutl -sign -rawin`) using `VPKG_KEY`: `build/vpkg.key`, made on the
  first build, unless the builder passes its own. Every image trusts the public half of the key it
  was built with (`/etc/vpkg.pub`, 64 hex digits) and gets `VPKG_REPO` in `/etc/vpkg.conf` (`repo =
  URL`). The default is `http://10.0.2.100/repo`, which QEMU's guestfwd sends to
  `tools/http-test.sh`, which serves `build/repo`: `make repo` then `make run` and `vpkg install`
  works against the host's own packages. The public one is made with each release and lies on GitHub Pages
  ("How M48 works"); released systems have its address.
- **Trust.** `vpkg install` and `vpkg update` fetch `index` and `index.sig` (through `/bin/fetch`,
  HTTP or HTTPS) into `/var/cache/vpkg` and keep the index only if the signature checks against
  `/etc/vpkg.pub`; there is no fallback to an older index. A downloaded package must have the size
  and SHA-512 the index gives (SHA-512 rather than the plan's SHA-256: Monocypher's ed25519 needs it
  anyway, so there is nothing more to vendor), and its `.PKGINFO` must name the same package and
  version. Monocypher 4.0.2 (BSD/CC0, `monocypher.c` plus the optional `monocypher-ed25519.c` for
  RFC 8032 signatures) is vendored in `user/monocypher`; gzip is the zlib port's `libz.a`, linked
  into the static `/bin/vpkg`.
- **Installing.** `install` resolves `depends` from the index (depth first, a cycle is an error) and
  installs whatever isn't installed in the index's version, dependencies first; an installed one in
  another version is upgraded. A first pass over the tar checks every name (relative, no `.` or `..`
  parts, files and directories only, setuid (but for `base` and Chromium's helper) and group or other write bits dropped) and refuses a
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
- **The system itself is the package `base`** (`tools/base.sh`): what no port brought, so VEL OS's own programs, libc and
  `ld.so`, the C headers, the kernel's sources and the CA certificates, 67 MB. The image has its record like any port's;
  `make repo` packs the files from the image, without debug information. Its version is the commit count, the same number as
  the kernel's in `update/`, and `/boot/boot/version` says which kernel is installed (the image and the installer write
  it). Only `base` may bring setuid programs, and it can't be removed. The rest of `/etc` is not in it: that is the user's.
- **What fits together.** A repository is one release's: its ports were built with its libc, and its programs with its
  kernel's system calls. So `install` and `update` put a newer `base` before anything else, and refuse to do anything while
  the kernel is older than that `base` or still on trial (going back to the old kernel must find the old programs). A whole
  system update is `vupdate fetch`, a restart, and `vupdate fetch` again a minute later, which then runs `vpkg update`;
  `vupdate check`, the panel and the store say "update available" until both are done. An older `base` is never installed.
  A package is refused before its first file if the disk has not room for all of it (the image's root is 1.5 GiB for that).
  *Left:* a system installed before `base` existed has no record of it and must be reinstalled once; and the user is not
  told that the second step waits, except by the notice.
- **Sets and other roots.** `vpkg install @NAME` installs the packages that `/usr/share/vpkg/NAME` lists. `vpkg --root DIR` works on
  the system in DIR with the running one's repository and keys, and refuses a repository with a newer `base`, whose kernel it
  could not bring. `vpkg plan` says how much an install would download. `vpkg index` fetches the index and nothing else.
- **App store, in M28.** A graphical front end over `vpkg` (list, search, install, remove).
  Packages with a GUI app ship an entry in `/usr/share/apps`, the list M27's panel reads, so
  installed apps appear there without extra steps.
- **Not done:** version ranges and conflicts, install scripts, several repositories, third-party
  uploads (the repository holds only packages built from this tree), delta updates, and a check that
  a package suits the system's libc: the public repository is the newest release's, also for older systems.
- **Testing.** `make test` first runs `tools/test-repo.sh`, which signs three repositories in
  `build/test-repo` with the build's key: `good` (the lua package plus made-up `deptest`, which
  depends on `deplib`, and `clash`, which holds `/etc/motd`), `bad-pkg` (a package changed after
  signing) and `bad-index` (the index changed). `user/test.c` checks that `vpkg list` shows the
  image's ports, that a user can't remove one, that `vpkg remove lua` deletes `/bin/lua` and `vpkg
  install lua` brings it back from the repository and it runs, a dependency pulled in, a package
  others need kept, removal leaving no directories behind, `/etc/motd` not overwritten, and the
  changed package and index refused.

### How M26a works

- **UBSan.** The kernel is always built with `-fsanitize=undefined`, vendored code included: one
  build, so `make run` and `make test` run the same kernel. `kernel/core/checks.c` has the handlers
  the compiler calls (null and misaligned pointers, overflow, shifts, bounds, invalid bools and enums,
  ...); each panics with the check and its source location, as any kernel bug does.
- **Stack protector.** `-fstack-protector-strong -mstack-protector-guard=global`: the canary is
  the global `__stack_chk_guard`, not `%fs:0x28`, since FS holds the user's TLS pointer in the
  kernel. `kmain` sets it from `random_u64()` first thing (with a zero low byte) and isn't itself
  protected; `__stack_chk_fail` panics naming the thread.
- **Guard pages.** Kernel thread stacks moved off the heap into slots of their own at
  `0xffffe00000000000`: an unmapped 4 KiB guard page, then the 16 KiB stack. Running off the bottom
  faults on the guard page; the CPU can't push the fault's frame there either, so it becomes a double
  fault, which runs on IST1, and the handler sees CR2 in a guard page and panics with
  `kernel stack overflow in thread <name>`. Freed stacks stay mapped on a free list and are reused:
  threads are freed inside `schedule()`, holding a run queue lock, where unmapping (a TLB shootdown,
  `vmm_lock`) breaks the lock order. `make test`'s leak check counts stack pages as free, like the
  heap's. kmain's and the APs' idle stacks are still Limine's, without a guard.
- **Lock-order checker.** Each `spinlock_t` has a level (`LOCK_ANY`, `WAITQ`, `RUNQ`, `HEAP`, `VMM`,
  `TLB`, `PMM`, `LEAF`: kprintf's lock and the console's), and each CPU counts the locks it holds per level (`struct cpu`; locks are
  only held with interrupts off, so a CPU's locks are those of the code running on it). `spin_lock`
  panics if this CPU holds a lock of a higher level, a second run queue lock (only `spin_trylock`
  may take one), or has interrupts on; `schedule()` panics if anything but its run queue lock is
  held, which is how sleeping with a lock held shows up. The order in DEVELOPMENT.md §5 changed to
  what the code does: `heap_lock` maps pages (`vmm_lock`), and freeing an exited thread's address
  space takes `vmm_lock` under a run queue lock, so the heap and `vmm_lock` come after the
  scheduler's locks, not before. A level checker rather than Linux's lockdep (which learns the order
  of every pair of locks): subsystem locks share `LOCK_ANY`, so an ABBA between two of them is not
  caught.
- **What they found.** UBSan: `virtio_snd.c`'s `pcm_info` read with 8-byte loads at a 4-byte
  aligned address (now packed), and vendored lwIP calling `netif_poll` through a `tcpip_callback_fn`
  (vendored code is built with `-fno-sanitize=function`). The slower kernel also made an old
  scheduling hang common: `timer_sleep_ms` waited with `hlt`, so its CPU never looked idle, and a CPU
  whose only runnable thread kept yielding never stole work, so the SMP stress test (which needs a
  checker on every CPU) could spin forever. `timer_sleep_ms` now sleeps in a wait queue, and
  `schedule()` steals another CPU's waiting thread before running the one that just yielded again.
  `make test` takes about twice as long under UBSan; its timeout went from 300 s to 900 s.
- **Testing.** Every `make test` runs with all four on, and any finding panics, which fails it. Then
  the test disk boots a second time with cmdline `overflow`: right after the 1-second sleep a kernel
  thread recurses until it hits its guard page, and the run passes only if QEMU exits with the
  panic status and the serial log (`build/serial.log`) says `kernel stack overflow`.

### How M26b works

- **Threads.** A process has a list of threads (`p->threads`, `nthreads`); each has a small
  `struct thread_user` with its tid, signal mask and pending signals. `SYS_CLONE` (stack, TLS,
  entry) starts one sharing everything; the first thread's tid is the pid. mlibc's `Clone` sysdep
  (`user/mlibc/thread.cpp`, `thread.S`) puts the entry, TCB and argument on the new stack for
  `__velos_clone`'s child half, which calls `__mlibc_thread_trampoline`. `SYS_THREAD_EXIT` ends one
  thread (the last one ends the process with status 0). The address space is shared by reference
  count (the PML4's page refcount: `vmm_ref/put_address_space`), and a shared one shoots down TLBs on
  every CPU instead of only the current one. Each thread being reaped puts its reference.
- **Exit and exec with threads.** `exit`, a fatal signal and `execve` "zap" the other threads: each
  is woken with a kill flag and leaves at its next return to user space (`signal_deliver`), and the
  zapper waits until `threads_left` is 0. The address space is then the caller's alone; after
  `execve` the calling thread's tid is the pid, as on Linux.
- **Futexes.** `SYS_FUTEX` WAIT/WAKE: 64 buckets keyed by the word's physical address, so a futex in
  shared memory works across processes. WAIT compares the value under the uspace lock and the
  bucket's spinlock (a WAKE in between can't be missed), and takes a timeout. mlibc's mutexes,
  condition variables and `pthread_join` use them. A WAKE wakes everyone who waits for the word, but
  not the others in its bucket. An mlibc mutex goes to the kernel only when someone waits for it
  (`tools/mlibc-patch.sh`; it used to on every unlock, which kept QEMU's timer loop from ever catching up).
- **Signals per thread.** Each thread has its own mask (`sigprocmask` and the handler frame's
  saved mask are the thread's) and its own pending set for `SYS_TGKILL`; a signal sent to the process
  is taken by the first thread that doesn't block it, claimed with an atomic bit clear so two threads
  can't both run its handler.
- **User memory under threads.** `struct uspace` has a mutex: mmap, munmap, mprotect, brk and the
  fault handler take it. A page fault that finds the page already mapped (another thread faulted it
  in first) only flushes the stale TLB entry. A fault inside a system call on a user address (`AC`
  set) goes to the same handler; one outside every area can't fail back to the call, so the process
  is killed (shortcut).
- **Tickless timers.** The LAPIC timer runs one-shot: with the TSC-deadline MSR when the CPU has it
  (CPUID.1:ECX[24]; QEMU's TCG doesn't), otherwise the LAPIC count-down calibrated against the TSC.
  `schedule()` arms it for the earlier of the next sleeper's deadline (`timed_earliest`, every CPU's
  timed sleepers) and the end of the running thread's slice; an idle CPU arms only the deadline and
  `hlt`s until it or an interrupt. Each timer interrupt wakes every expired sleeper. `nanosleep` and
  futex timeouts sleep until an exact deadline (`wait_on_until`) instead of rounding up to the
  10 ms tick. Without an HPET to calibrate the TSC, every CPU still ticks (shortcut). Idle threads
  run `sched_idle()` (`cli; schedule(); sti; hlt`), so a thread woken by an interrupt just before
  `hlt` is never left waiting for a tick that doesn't come any more.
- **A scheduler race the threads found.** A thread falling asleep that sees it was already woken
  queues itself; another CPU could steal it (changing `t->cpu`) before the waker got the old queue's
  lock, and the waker then queued it a second time, so it ran on two CPUs. `make_runnable` now
  checks `t->cpu` again once it holds that queue's lock, and `schedule()` and `make_runnable` panic
  if a thread is ever picked or queued while running.
- **Testing.** `make test`'s `test_threads`: a mutex-protected counter from several threads, a
  condition variable hand-off, `gettid`, 100 threads that `pthread_exit`, `pthread_kill` reaching the
  right thread with per-thread masks, `exit` from a thread ending the others, `execve` and `SIGKILL`
  with threads running, and 20 sleeps of 1 ms taking 20–60 ms. `sdltest` checks that SDL's audio
  callback runs on a thread of its own and makes about a second of sound in a second.

### How M26c works

- **Page cache** (`kernel/fs/pcache.c`). Each vnode can have a cache of whole pages of its file
  (`v->cache`, hashed by page index). `pcache_get` returns a page with a reference for the caller,
  reading it in on a miss without the cache lock held (filesystems take their own lock, then this
  one, never the other way round); a `changes` counter makes it read again if a write or truncate
  raced the fill. `vfs_write` copies what it wrote into cached pages (`pcache_update`), `vfs_read`
  overlays cached pages on what the filesystem returned (`pcache_overlay`: a mapping's writes not yet
  written back), and truncate drops the pages past the end. The cache goes with the vnode
  (`pcache_free` from the filesystems' put); a mapped page lives on with its mappings' references.
- **File mappings.** A file `mmap` makes a file-backed area (file, offset, shared) and maps nothing:
  the fault handler maps the cache's page, copy-on-write for `MAP_PRIVATE` (the first write copies it,
  as after fork) and as is for `MAP_SHARED`. A shared mapping is writable only through an `O_RDWR`
  fd (otherwise `-EACCES`, from `mmap` or a later `mprotect`). Dirty shared pages (the CPU's dirty
  bit) are written to the file at `munmap`, `exit` and `execve` (`uspace_unmap_all`), and at
  Linux programs' `msync` (mlibc's programs have none yet). Areas split on partial `munmap` and `mprotect`, keeping their file and offset.
- **ld.so maps libraries.** mlibc is built with `MLIBC_MAP_DSO_SEGMENTS`, so `ld.so` maps each
  segment of `libc.so` and the other libraries from the file instead of reading it into anonymous
  memory: every process shares the cache's pages of their text. The kernel's own ELF loader still
  reads the program in (shortcut in `elf.c`).
- **Block cache with writeback** (`kernel/drivers/block.c`). 2048 sector entries (8 MiB) in 512 hash
  chains with clock replacement. A write only fills entries and marks them dirty; the block-flush
  thread writes them out after a second (sooner when half the cache is dirty), runs of neighbouring
  sectors coalesced into one command, and `block_sync()` writes everything (`SYS_SYNC`, `fsync`,
  unmount at shutdown). A dirty entry is never evicted.
- **Links.** `VFS_LINK` vnodes and three new ops: `link`, `symlink`, `readlink`. Lookups follow
  symlinks iteratively (at most 8 per path, then it fails as missing): the link's directory, its
  target and the rest of the path make a new path that is walked from the root. `lstat`, `readlink`
  and the last name of `unlink`, `rename`, `link` and `symlink` don't follow. ext2 has both: fast
  symlinks (targets under 60 bytes in the inode) and long ones in a block; hard links count in
  `i_links_count` (at most 65000). FAT has neither (`-EPERM`). New syscalls `SYS_SYMLINK`,
  `SYS_LINK`, `SYS_READLINK`, `SYS_LSTAT`, `SYS_SYNC`; `readdir` and `lstat` report links as
  `SYS_STAT_LINK`. mlibc's `link`, `symlink`, `readlink`, `lstat` and `fsync` use them, and `/bin/ln`
  (`ln [-s] target name`) is new.
- **Testing.** `make test` writes through a `MAP_SHARED` mapping and checks that `read()` sees it,
  that `write()` shows in the mapping, and that the change is in the file after `munmap` and `close`;
  it refuses writable shared mappings of read-only fds. It runs `ln` and `ln -s` and checks
  `readlink`, `lstat`, link counts, a long target, a symlink inside a path, a loop,
  `EEXIST`/`EPERM`/`EXDEV`, and dangling links. For the shared pages it runs two `/bin/dynpage`
  (`user/dynamic/`, linked against `libc.so`) at once; each prints the physical address of the page
  holding `printf` (`SYS_PAGE_PHYS`, root only, for this test), and they must match. Linux's fsck
  checks the disk afterwards as before, which also covers the block cache having written everything
  out at shutdown.

### How M26d works

- **One line discipline for every terminal** (`kernel/drivers/tty.c`). A `struct tty` holds Linux's
  termios (`c_iflag`, `c_oflag`, `c_lflag`, `c_cc` with Linux's values), a window size, the session
  it controls and its foreground process group, the canonical line being typed and a ring of what
  readers get. `tty_input` is the typing side: `ICRNL`, `ISIG` (`VINTR` → SIGINT, `VQUIT` →
  SIGQUIT to the foreground group, the input flushed), canonical editing (`VERASE`, `VKILL`, `VEOF`)
  and echo (`ECHO`, `ECHOE`, `ECHOK`; a pty's output goes through `OPOST`/`ONLCR`). Other flags are
  stored and read back but do nothing yet. `tty_read` gives whole lines in canonical mode and bytes at once in raw mode
  (`VMIN`/`VTIME` simplified, see the shortcut). The console is one tty (`console_tty`, typed by the
  PS/2 and USB keyboards, echoed on flanterm); each pty is another.
- **ptys** (`kernel/drivers/pty.c`). Opening `/dev/ptmx` makes a pty: a tty, the master file, and a
  slave node `/dev/pts/N` (a directory `pty_dir` lists and looks up; a node exists while its master
  is open). The master's writes are `tty_input`; output written to the slave and the echo go through
  `OPOST` into a 4 KiB ring the master reads. Slaves start locked (`TIOCSPTLCK`, `unlockpt`);
  `TIOCGPTN` gives N. When the last slave closes the master reads `EIO`; when the master closes the
  tty is hung up (slave reads end, writes get `EIO`) and the session gets SIGHUP.
- **Sessions and controlling terminals.** Processes have `sid` and `ctty` (a tty reference, copied
  by fork). `setsid` makes a new session (`EPERM` for a group leader) and drops the terminal; a
  session leader without one that opens a tty without `O_NOCTTY` gets it as its controlling terminal
  (or with `TIOCSCTTY`), its group in the foreground. `/dev/tty` opens the caller's controlling
  terminal (the console if it has none, for init's children). init starts the console's session at
  boot. When a session leader exits, its terminal is let go and the foreground group gets SIGHUP.
- **`ioctl`** (`SYS_IOCTL`, Linux's request numbers). Terminals: `TCGETS`, `TCSETS`/`TCSETSW`/
  `TCSETSF`, `TIOCGWINSZ`, `TIOCSWINSZ` (SIGWINCH to the foreground group on change; ignored by
  default), `TIOCGPGRP`/`TIOCSPGRP`, `TIOCSCTTY`, `TIOCNOTTY`, `FIONREAD`, `TCFLSH`; on the master
  `TIOCGPTN` and `TIOCSPTLCK`. `/dev/input`: `EVIOCGABS` gives an absolute axis's range (the screen in
  pixels). Anything else is `-ENOTTY`. mlibc's `ioctl`, `tcgetattr`/`tcsetattr`, `tcgetwinsize`,
  `tcflush`, `posix_openpt`/`unlockpt`/`ptsname`, `ttyname`, `setsid` and `getsid` use them
  (`SYS_SETSID`, `SYS_GETSID`).
- **Testing.** `make test` opens a pty, sets 30×100 with `TIOCSWINSZ` and runs `/bin/test
  --pty-child` on the slave in a new session. The child reports its window size and that `/dev/tty`
  is the pty; the parent types a line with a DEL in it and checks the echo and the edited line, then
  switches the child to raw mode and checks a byte arrives at once without echo, then types Ctrl-C and
  checks the child got SIGINT, and finally that the master reads `EIO` once the child is gone. A
  group leader's `setsid` must fail with `EPERM`.

### How M26e works

- **AF_UNIX stream sockets** (`kernel/net/unix.c`). `socket(AF_UNIX, SOCK_STREAM)` makes a file of
  type `SYS_STAT_SOCKET` whose `ops` are unix.c's (lwIP's sockets keep theirs: `socket.c`'s poll
  tells them apart by `ops`, the syscalls by `unix_is`). Each connected end has a 64 KiB ring for
  what its peer sent; reads and writes copy through a kernel chunk outside the one `unix_lock`, so a
  fault on a user buffer never happens with it held. `read`/`write`, `send`/`recv`, `shutdown`,
  `getsockname`/`getpeername`, `poll` and `O_NONBLOCK`/`MSG_DONTWAIT` all work; closing an end makes
  the peer read the end and get `EPIPE` on writes.
- **Names in the VFS.** `bind` makes a socket node (`VFS_SOCK`; on ext2 an `S_IFSOCK` inode with the
  `FT_SOCK` entry type) with the umask applied; an existing name is `EADDRINUSE`, and the node stays
  after close until it is unlinked, as on Linux. `connect` looks the path up, needs write permission
  on the node, and finds the listener bound to that node by (dev, ino); with none it is
  `ECONNREFUSED`. Opening a socket node is `ENXIO`; `stat` and `readdir` report `SYS_STAT_SOCKET`.
  `connect` makes the server's end at once and queues it on the listener's backlog, so it succeeds
  before the server calls `accept`. `socketpair` makes a connected pair.
- **SCM_RIGHTS.** `SYS_SENDMSG`/`SYS_RECVMSG` take Linux's `msghdr` (mlibc's 32-bit lengths).
  Files sent in `SOL_SOCKET`/`SCM_RIGHTS` records travel with a reference each and are tied to the
  stream offset of the message's first byte; a read never goes past the next message that carries
  files, so they come out with their own bytes. The receiver gets new fds (`MSG_CMSG_CLOEXEC`
  honoured); ones that don't fit its control buffer are closed and `MSG_CTRUNC` is set. Files still
  in flight when a socket goes are closed. AF_UNIX sockets can be sent too, within the limits `rights_queue` (unix.c) keeps
  against one sent through itself, which would never be freed; an epoll can't (`EINVAL`). A message's iovecs are one datagram;
  mlibc's `sendmsg`, `recvmsg` and `socketpair` use them.
- **Testing.** `make test` binds `/tmp/velos-sock`, checks the socket node, `EADDRINUSE` and
  `ENXIO`, then forks a server that accepts, fills `SYS_SHM` memory with a greeting and sends its fd.
  The client connects, checks `getpeername`, receives the fd, maps it, reads the greeting and writes
  a reply the server must see in the same memory; then the end of stream after the server exits,
  a `socketpair` round trip with EOF and `EPIPE` after a close, and `ENOENT` for a missing path.

### How M26f works

- **USB hot plug** (`kernel/drivers/xhci.c`). The `usb-hotplug` thread sleeps until a port
  changes. Root ports report through Port Status Change events (the interrupt handler wakes the
  thread, which reads every port's connect-change bit); each hub's status change endpoint is
  polled (`usb_poll`) and its report names the ports that changed. A new connection is debounced
  (100 ms), reset and enumerated as at boot; a gone device (and everything behind it, for a hub)
  is detached: its transfers fail at once (ones already waiting end with an error) and its slot
  is disabled and its pages freed (the class driver isn't told, see the shortcut). A port that was
  unplugged and plugged in again between two looks is detached and enumerated afresh. The change
  bits are cleared at boot, so the first later change makes an event.
  Commands now take a per-controller mutex, since the hotplug thread and drivers' threads both
  issue them.
- **Stall recovery.** A transfer that ends with STALL (or another error that halts the endpoint:
  a transaction error, babble) resets the endpoint (Reset Endpoint), moves
  its dequeue pointer past the failed TD (Set TR Dequeue Pointer) and, for anything but endpoint 0,
  clears the device's halt (`CLEAR_FEATURE(ENDPOINT_HALT)`); the transfer returns `-EIO` and the
  next one works. Before, a request a device refused left endpoint 0 halted for good.
- **`/proc`** (`kernel/fs/procfs.c`, mounted at boot). `/proc/<pid>/status` (Linux's `Name:`,
  `State:`, `Pid:`, `PPid:`, `Pgid:`, `Sid:`, `Uid:`, `Threads:` lines, from `process_snapshot`;
  `/proc/self` is the caller's, a directory rather than Linux's link, and has no `exe` yet),
  `/proc/meminfo` (`MemTotal`, `MemFree`), `/proc/mounts` (source, mount point, type, as Linux's)
  and `/proc/net/resolv.conf`. Text is made at each read (`ksnprintf`, new). `/bin/ps` lists
  `/proc`.
- **Hashed passwords.** `/etc/shadow` holds sha512-crypt hashes (`$6$salt$...`, what
  `openssl passwd -6` makes); `user/crypt.h` implements SHA-crypt over Monocypher's SHA-512 and
  `auth.h` (login, sudo) compares the hash of what was typed. mlibc has no `crypt()`, so programs
  that check passwords link Monocypher (the Makefile's `CRYPT_OBJS`).
- **DNS from DHCP.** lwIP's DNS client is on only so DHCP asks for and keeps the DNS servers;
  `/proc/net/resolv.conf` lists them as `nameserver` lines and the image's `/etc/resolv.conf` is a
  symlink to it, so mlibc's resolver always reads what DHCP gave.
- **Time.** `SYS_CLOCK_SET` (root only) sets `CLOCK_REALTIME`; mlibc's `clock_settime` uses it.
  `/bin/ntpdate [server [port]]` (default `pool.ntp.org`) asks an SNTP server over a UDP socket
  (through lwIP), checks the answer is a server's to this request, and sets the clock; init runs it
  once, quietly, 5 s after boot. lwIP's own SNTP app isn't in the vendored lwIP, and a user program
  needs nothing new in the kernel. `/etc/localtime` is the build machine's
  `/usr/share/zoneinfo/Europe/Prague` (mlibc reads tzfiles), and `date` prints local time with the
  zone's name.
- **Testing.** `tools/test-host.py` runs beside make test's QEMU: an SNTP server on the host's UDP
  port 12300 (the guest's 10.0.2.2:12300) that always answers 2030-07-01 10:00:00 UTC, and a QMP
  client. `/bin/test` checks `ps` and the `/proc` files, `resolv.conf` (10.0.2.3 from QEMU's DHCP),
  the SHA-crypt reference hashes and that `/etc/shadow` holds a hash; it runs `ntpdate` as a user
  (refused) and as root, then `date` must print `Mon Jul  1 12:00:0x CEST 2030`, and the clock is
  set back. Then it prints `test: plug a mouse in`; the helper plugs a `usb-mouse` into root port 4
  over QMP and moves it with `input-send-event` until the test has read a relative motion event
  from `/dev/input`. make test runs `/bin/test` twice; the second time the helper unplugs the mouse
  (`device_del`) before plugging it in again, so the detach path runs too.

### How M26g works

- **libvui** (`user/vui/vui.c`, `vui.h`, `font8x16.h`) is a client-side widget toolkit: wm stays a
  pixel compositor and each program draws its own widgets into its window buffer. `make` builds
  `libvui.a` and installs it and `vui.h` in the sysroot (`<velos/vui.h>`); a program links it ahead of
  libc (`VUI_BINS` in the Makefile). One file, no dependency beyond mlibc and `<velos/wm.h>`.
- **Widgets.** A retained tree. Every widget, built in or the program's own, is a struct that
  starts with a `vui_widget` and has `struct vui_ops`: `measure` (preferred size), `layout` (place the
  children), `draw` and `event` (and `destroy`). Layout is two passes: measure bottom up, then
  place top down. A box (`vui_vbox`, `vui_hbox`; the window's `vui_root` is a vbox) gives each child
  its preferred size along its axis and the full width or height across it, and shares what is left
  among children marked `vui_expand`. Built in: label, button, checkbox, textbox (also a password
  field), list (scrolls, up/down/Home/End/PageUp/PageDown) and canvas (its own `width x height`
  pixels, to draw into, and raw pointer and key events relative to it). `vui_button(parent, text,
  on_click, ctx)` and the others take a callback and a context. The drawing calls a `draw` op
  uses (`vui_fill`, `vui_frame`, `vui_text`) are public, and `vui_theme` holds the colours.
- **Text** is the 8x16 font Flanterm's console has (`font8x16.h` is a copy of its table, which wm
  also uses for titles), bytes without UTF-8; TrueType comes in M28 behind these text functions.
- **Events and focus.** `vui_run` blocks in `poll` on wm's events fd, the descriptors given to
  `vui_watch_fd` and the earliest `vui_timer`, so a program never writes its own loop. wm's events
  become `struct vui_event`s: a pointer event goes to the widget under the pointer (hit test), and
  a button press makes that widget the one that gets the pointer until the button is up (a button
  released outside doesn't click; a canvas keeps getting a drag that leaves it) and gives the
  nearest focusable widget the keys. Keys go to the focused widget; Tab and Shift+Tab move the
  focus through the focusable widgets in tree order (the window handles them, widgets never see
  Tab); a key no widget used goes to `vui_on_key` (paint's Escape). Key codes become characters
  with a US layout table, tracking Shift, Ctrl, Alt and Caps Lock from the press and release events.
  `WM_FOCUS` tells the window whether it is on top: a window that isn't draws no focus rings or
  cursor.
- **Drawing only what changed.** Changing a widget invalidates the rectangle it covers
  (`vui_invalidate`; `vui_changed` first measures it again and lays everything out if its preferred
  size changed). The window keeps one dirty rectangle, the union of what was invalidated;
  `vui_update` clips the drawing to it, draws the widgets that touch it (parents paint their
  background first, so nothing is erased), and presents just its rows.
- **The wm protocol changed to carry that.** Requests on fd 5 are now one tagged struct
  (`struct wm_request`): `WM_REQ_PRESENT` has `y0`/`y1`, the rows that changed since the last present
  of the same size, and wm copies and redraws only those (a new size, or `y0 >= y1`, is everything);
  `WM_REQ_TITLE` sets the title wm draws in the bar (a program's name until it sets one; no ack).
  wm ignores kinds it doesn't know, so later requests fit; the new event `WM_FOCUS` (`a` = 1 the
  window is on top and gets the keys, 0 it lost them) is sent when the top window changes and once
  when a window opens, and clients that don't know it ignore it (SDL's driver does). `wm_present` is
  unchanged for programs (SDL); `wm_present_rows` and `wm_set_title` are new.
- **paint** is rebuilt on libvui: a canvas the left button paints on, a Clear button,
  keys 1-5 for the colour, Escape to quit, with no `usleep` loop. Later: a pencil, a brush, a marker and an eraser in three
  sizes, sixteen colours and a mixed one, and undo (20 steps, each only the rectangle that changed). It opens what `thumb` decodes,
  up to 24 megapixels, and scrolls it; saves PNG and exports JPEG (libjpeg-turbo), written beside the file and renamed over it.
  Save asks for a new name when the file would lose something: it was not a PNG, or had transparency.
- **Testing.** `vui_handle_event` and `vui_update` are the pieces of `vui_run`, so a test can drive
  the toolkit with synthetic events. `make test` runs `wm /bin/test --vui-client`: widgets in a
  window; a click on the button (down, then up) calls its callback and one released elsewhere
  doesn't; typed keys reach the focused textbox and not the button; Tab and Shift+Tab move the focus;
  an update with nothing invalid presents nothing; the first present is the whole window and the one
  after a button press is only the button's rows. wm's side of that is checked too: the test leaves
  a marker pixel in a row that was not presented and one in a row that was, and only the second
  reaches the screen. The existing `wm-client` test now expects a `WM_FOCUS` event when its window
  opens. The toolkit was also run on the build machine against a fake wm (a shared buffer and pipes)
  under AddressSanitizer and UBSan, with a longer script (list, checkbox, canvas drag outside the
  canvas, timers, a watched descriptor, the close box).

### How M27 works

- **init runs a session loop.** `init` starts `wm greeter` as root; the greeter checks the name and
  password with `auth.h` and writes the user name to a pipe (its fd is an argument). init then runs
  `wm panel + term` as that user. When the session's wm exits, init goes back to the greeter; the wm
  exit status is the answer (10 reboots, 11 shuts down). If wm or the greeter fails to start, init
  falls back to the text `/bin/login`. The Limine entry with `cmdline: text` (read from the new
  `/proc/cmdline`) skips the desktop; `default_entry` is the normal entry.
- **wm grew a panel and spawn.** New requests `WM_REQ_PANEL` (the window docks along the top and is
  not placed like a window), `WM_REQ_SPAWN` (wm starts a program), `WM_REQ_RAISE`, `WM_REQ_QUIT` (with
  an exit status); new event `WM_WINDOW` tells the panel when a window opens, closes or changes title
  or focus. wm also sends a pointer-leave event, so a hover clears.
- **panel** has a button per file in `/usr/share/apps` (`Name=` and `Exec=` lines), a button per open
  window (the focused one marked `>`), a clock, and Log out, Restart and Shut down.
- **term** is Flanterm running in user space inside a libvui custom widget (`vui_blit`), with
  `/bin/sh` on a pty; it exits when the shell does.
- **A panic redraws the console.** `panic()` calls `console_panic()`, which draws the text console
  over what wm left on the framebuffer, then `screen_panic_flush()` pushes it to virtio-gpu by
  polling, without locks, since the other cpus are stopped.
- **Testing.** Checked by booting the image in QEMU: the greeter, a login, a typed `ls` in the
  terminal, Paint launched from the panel, and Log out back to the greeter. `make test` has no new
  M27 checks.

### How M28 works

- **M28a, input.** The kernel reports the wheel as `REL_WHEEL` on `/dev/input` (boot mice with a
  4th report byte, and report-protocol pointers like QEMU's usb-tablet through their descriptor).
  wm turns it into `WM_SCROLL` for the window under the pointer, repeats a held key itself (after
  400 ms, then every 35 ms, to the window that has the keys; modifiers never repeat), and types with
  a layout: `user/layout.h` has US and Czech (QWERTZ, the diacritics on the number row, a few AltGr
  symbols), and `WM_KEY` carries the UTF-8 text in `text` with `c = 1`. The layout is `/etc/keymap`
  at start or `WM_REQ_LAYOUT`. libvui uses that text for `vui_event.ch` (a code point; its own US
  table remains for events a program makes up), counts double clicks (`clicks` = 2 on the second
  press within 400 ms and 4 pixels), scrolls lists with the wheel (`VUI_SCROLL`) and calls a list's
  `vui_list_on_activate` on a double click or Enter. The terminal sends UTF-8 to its shell.
  Checked: `make test` (libvui: layout text, double click, wheel) and by hand in QEMU (Czech `y` types
  `z`, a held key repeats). The wheel was not checked end to end: no app has a list yet.
- **M28b, window management.** A window now has a 3-pixel frame beside and below its picture, and
  three boxes in the bar: minimize, maximize and close. Dragging the right edge, the bottom edge or
  the corner resizes it: wm sends `WM_RESIZE` (the size it wants) and the program redraws and presents
  at that size, which is when the window changes (one that ignores the event, like an SDL program,
  just keeps its size). The buffer was always the size of the screen, so a resize needs no new shared
  memory. Maximizing (the box, a double click on the bar, or `WM_REQ_MAXIMIZE`) asks for the screen
  below the panel and remembers the old place and size; minimizing takes the window out of the
  stack (`WM_REQ_MINIMIZE`, panel only; the panel marks it `(title)` and a click brings it back, and
  a click on the focused window's button minimizes it). Alt+Tab raises the window at the bottom, so
  they take turns (minimized ones are skipped). The pointer has shapes (`WM_REQ_CURSOR`: arrow or
  text, which libvui sets from the widget under the pointer, and wm's own resize arrows). libvui lays
  everything out again on `WM_RESIZE`; the terminal fits as many cells as the widget has and tells its
  program (`TIOCSWINSZ`), by starting a new Flanterm screen and playing the last 64 KiB of output into
  it. Checked: `make test` (a window asks for maximize and restore and gets `WM_RESIZE`; libvui
  re-lays out at a new size) and by hand in QEMU (maximize, drag the corner, minimize and restore
  from the panel, Alt+Tab).
- **M28c, several windows and the clipboard.** wm listens on a socket, `/tmp/wm-<pid>.sock` (mode 0600),
  and puts its path in `$WM_SOCKET` for the programs it starts. `wm_open_window()` (wm.h) connects, and
  wm answers with the four descriptors of a new window, one message each with `SCM_RIGHTS`: the shm
  buffer, the events pipe, the requests pipe and the acks pipe. Everything in wm.h now has a form that
  takes a `struct wm_window` (`wm_window_present_rows`, `wm_window_send`, `wm_window_event`) and the old
  names are the first window's (fds 3-6), so SDL's driver and old programs are unchanged. A window
  opened this way has no process behind it for wm: it lives until the program closes its descriptors
  (`wm_close_window`) or exits. libvui drops its one-window global: `vui_window_new` again makes the
  program's next window (up to 8), `vui_run(win)` serves all of them (events, timers, watched
  descriptors) and returns when `win` quits; the close box of another window closes just that window
  (`vui_window_close` does it from code). The clipboard is a plain-text file, `/tmp/clipboard-<uid>`
  (`vui_clipboard_set/get`); the textbox now has a selection (Shift with the arrows, dragging, Ctrl+A)
  and Ctrl+C, Ctrl+X, Ctrl+V. Checked: `make test` (a program opens a second window and both are on
  the screen; libvui opens and closes a second window and copies, pastes and cuts through a textbox).
  Not checked: a real two-window app (the apps of M28f will be the first).
- **M28d, fonts.** libvui draws UTF-8 text in TrueType: `stb_truetype.h` (vendored in `user/vui/`, in
  its own translation unit `stb.c` built without warnings) renders DejaVu Sans (`/usr/share/fonts/`,
  with its licence next to it) at 14 pixels; each glyph is rendered once into a coverage bitmap (a
  512-entry cache) and blended into the window. A line is still `VUI_FONT_H` = 16 pixels, so no
  layout changed, but widths are measured from the font (`vui_text_width`, in pixels). Without the
  font file libvui falls back to the 8x16 bitmap font (ASCII). The textbox is now UTF-8 and
  proportional: the cursor, selection, scrolling and mouse position use glyph widths, and the cursor
  keys and Backspace step over whole characters. wm's bars and the terminal keep the bitmap font.
  Checked: `make test` (a two-byte character types and is deleted as one) and by hand in QEMU (Czech
  `ěščřžý` typed with the `cz` layout shows in the greeter's field). The font is 740 KB in the repo.
- **M28e, virtio-gpu.** Two new devices. `/dev/fbmode` reads `WxH BOOTWxBOOTH` and a write of `WxH`
  changes what the host shows: virtio-gpu's scanout is set to the top left rectangle of the same resource, so
  the console and `/dev/fb0` keep the boot framebuffer's memory and pitch, and `/dev/fbinfo` and the tablet's
  scaling follow the new size. It lasts while a program has `fb0` open: the boot mode comes back when wm
  exits. `/dev/fbcursor` drives the host's pointer through the cursor queue (queue 1): a 12-byte write
  moves or hides it, an 8 + 16 KiB write gives it a 64x64 ARGB image and a hot spot (its own resource,
  with a four-page backing). All control commands come from the flush thread, which the others ask
  (a mode, a new image); moves use the cursor queue directly and, when the device is busy, the flush
  thread repeats the last position. wm renders its shapes (arrow, text, resize arrows) as cursor images
  and stops drawing the pointer itself, so moving it no longer redraws rows; if either device is
  missing or refuses, it draws the pointer as before. `WM_REQ_RESOLUTION` (`wm_resolution("1024x768")`)
  asks wm for a mode; the panel and maximized windows get `WM_RESIZE`, and the others are kept on
  the screen. Windows' buffers are sized for the boot mode, so any smaller mode fits. Checked: `make
  test` (the mode changes and comes back; the kernel log says `hardware cursor`) and by eye (the
  software pointer is gone from the screen). Not checked: a visible pointer (QEMU's screendump leaves the
  host cursor out), a real GPU.
- **M28f, apps.** Five small libvui programs, each with a file in `/usr/share/apps` (the panel lists
  them): `edit` (a multi-line UTF-8 text widget of its own: arrows, Home/End, wheel, click to place the
  cursor, a file name box with Open and Save), `files` (a folder in a list, Enter or a double click opens
  a folder, an image in `view`, anything else in `edit`), `view` (PNG, JPEG, BMP and GIF through
  `stb_image` in the sandboxed `thumb`, shrunk to at most 640x480), `taskman` (the processes from
  `/proc`, refreshed every second, End task sends SIGTERM) and `settings` (the screen modes the boot mode
  allows, through `wm_resolution`, and the keyboard layout through `wm_layout`). `/usr/share/images/gradient.png`
  is a sample. Checked by hand in QEMU: each opens from the panel, the editor takes text and moves the
  cursor, Files walks `/` to a PNG and the viewer shows it, a mode button changes the screen live. Not
  checked: Save and Open in the editor, End task, the wheel in a list, and the editor with long lines.
  Shortcuts: no copy/move/delete, no zoom, and no
  volume yet (`/dev/dsp` has no mixer before M32a). The panel is wider than 1024 pixels with all the
  buttons, so a smaller mode clips its right end.
- **M28g, package store.** (v1.1.0: the service `vpkg-index` fetches the signed index with `vpkg index` 35 seconds after
  the start and every 6 hours and installs nothing, so the Store has its list without a password; an updated system gets
  no new services (`tools/base.sh`), so there Reload fetches it.) `store` lists the packages of the last index (`/var/cache/vpkg/index`, which
  `vpkg update` fetched) with `[x]` on the installed ones (`/var/lib/vpkg/<name>` exists), refreshed every
  2 seconds. Install, Remove and Update Index open a terminal running `store --run <verb> <name>`, which runs
  `sudo vpkg ...` (vpkg needs root, and sudo asks for the password there), says Done or Failed and waits for
  Enter. The panel now watches `/usr/share/apps`'s modification time once a second and rebuilds its app
  buttons, so a package that ships a file there shows up in the panel without a new login. Checked in QEMU:
  the store opens, Update Index opens the terminal and sudo asks for the password, vpkg runs and reports
  its failure (this run had no repository to fetch from), and a file added to `/usr/share/apps` appears as a
  panel button within a second. Not checked: an install or remove from the store itself (vpkg's own is
  covered by `make test`), and a package that ships an apps file (none does yet).
  Shortcuts: package names with spaces and a list that needs scrolling beyond 256 packages.
- **M30a, kernel robustness (part).** Done: `fd_get` now takes the process's `fd_lock` and a reference, and
  every caller drops it (`AUTO_FILE`, a cleanup attribute, so each early return does too; `sys_poll` and
  `sendmsg`'s passed files keep theirs by hand); `fd_set`, `fd_install_from`, `close` and fork's copy hold the
  lock. A test (50 rounds) has a thread asleep in `read` while another closes or `dup2`s over its fd. `getrandom`
  and lwIP's `lwip_port_rand` use `random_u64`, which mixes RDRAND with RDSEED when the cpu has it (the TSC only
  without either). A panic prints a call trace with function names: the kernel is built with frame pointers, and
  the symbols are read from the kernel's own ELF file that Limine already keeps in memory (so no second link
  pass and no build tool, which `kernel.mk` must not need); `make test`'s overflow boot checks that a symbol
  is printed. Not done: the trace goes to serial and the console only if the console draws (the panic path
  draws it like the message), SMP lock splitting (nothing measured with `-smp 8` yet), and CI (the workflow
  needs the ports built, which this machine does not do). The 10-minute stress run was not made: the test runs 50 rounds.
  A rare `ubsan: null pointer use` panic in `syscall_dispatch` showed up in the tests (found and fixed in M30b, below).
- **M30b, syscalls for big programs (part).** Done: `FD_MAX` 1024 (the close-on-exec bits are an array);
  `poll` up to 1024 fds (kmalloc'd arrays); `epoll_create/ctl/wait` (`kernel/fs/epoll.c`) over the same readiness
  `poll` uses (`socket_poll`), so pipes, ptys, AF_UNIX and lwIP sockets work, level-triggered only, and an entry
  whose fd was closed or reused is dropped at the next wait; `eventfd` (a counter file with poll); `setsockopt` and
  `getsockopt` with Linux's numbers for `SO_REUSEADDR`, `SO_ERROR`, `SO_TYPE`, `SO_KEEPALIVE`, `SO_BROADCAST`,
  `SO_SNDBUF`, `SO_RCVBUF` and `TCP_NODELAY`/`KEEPIDLE`/`KEEPINTVL`/`KEEPCNT` (others read zero and are ignored);
  `accept4` with `SOCK_NONBLOCK`/`SOCK_CLOEXEC`; mlibc's epoll and eventfd options are on. In user space, as
  shortcuts: `madvise` (does nothing), `sched_yield`, `setrlimit` (ignored) and `getrusage`
  (zeros). `make test` checks epoll, eventfd, poll on 100 fds and the socket options. Not done: several 4 GiB `PROT_NONE`
  reservations and fast RW/RX `mprotect`, QEMU with 4 GB, an epoll inside an epoll, a signal mask for `epoll_pwait`, and a test that an
  idle `epoll` loop uses no CPU (it sleeps in the poll machinery, in 100 ms slices when a socket is watched).
  The panic in `syscall_dispatch` that M30a recorded was a real race, found with the new call trace: `this_cpu()->current` is
  two loads, and a preemption between them that moves the thread to another cpu reads that cpu's thread (maybe idle, with no
  process). `cpu_current()` reads it with one instruction.
- **M31a, TLS and HTTPS (part).** `ports/mbedtls` builds Mbed TLS 3.6.2 (static, no timing or net modules) into
  `/usr`. `fetch https://host[:port]/path` (user/fetch.c) does the handshake with `MBEDTLS_SSL_VERIFY_REQUIRED`: the
  chain must end at a root in `/etc/ssl/certs/ca-certificates.crt` (Mozilla's bundle, from curl.se, in `root/`; `$FETCH_CA`
  names another file), be valid at the clock's time, and name the host (DNS name or IP), or nothing is fetched. Entropy is
  `/dev/urandom` (new: `/dev/urandom` and `/dev/random`, both `random_u64`, never blocking). `make test` runs
  `tools/https-test.py` as a TLS server on 10.0.2.100:443 (guestfwd), with a certificate from a committed test CA
  (`tools/tls-test`, trusted only through `$FETCH_CA`) and checks both refusal and success. Not done: libcurl and git
  with https, a vpkg package that refreshes the bundle, an automatic check of the expired-certificate
  and wrong-name refusals (the code paths are mbedTLS's; only the untrusted root is tested).
- **M31b, IPv6 and SSH (part).** lwIP runs IPv4 and IPv6 (`lwipopts.h`): each card gets a link-local address and takes
  SLAAC addresses from router advertisements; no MLD, DHCPv6 or forwarding. The syscall socket address is a
  `union sys_sockaddr` (`sockaddr_in` or `sockaddr_in6`, Linux's layouts), so `AF_INET6` works for TCP, UDP and raw
  sockets; `/etc/hosts` has `::1`. `ports/dropbear` is Dropbear 2024.86 as one `dropbearmulti` (`dropbear`, `dbclient`,
  `dropbearkey`, `scp`): no zlib, PAM, agent or forwarding; passwords go through a `crypt()` over the sha512-crypt of
  `/etc/shadow` (`ports/dropbear/crypt.c`). It needed `select` (as `poll`, mask ignored), `seteuid`/`setegid` (syscalls
  91 and 92) and `setgroups` (does nothing: no supplementary groups). `make test` starts the server on 127.0.0.1 and `::1`
  and logs in with a key, over IPv6, with the password, and with a wrong password. Not done or not checked: a login from
  the host through QEMU's port forwarding, an interactive shell (a pty, Ctrl-C), `scp`, host-key and `authorized_keys`
  checks beyond Dropbear's own, a global IPv6 address and a name resolved to AAAA through QEMU (SLAAC and `fetch` to an IPv6
  address are untested), and a service that starts `dropbear` at boot.

### How M34a works

NetSurf 3.11's framebuffer front end, in a window of its own (`ports/netsurf`).

- **Surface.** `velos.c` is a libnsfb surface over the window protocol: a `SYS_SHM` buffer, wm's events as
  libnsfb's input, resize, and one present when NetSurf waits for input rather than one per plot call.
  Typed text comes as `NSFB_KEY_TEXT` plus the character, so the keyboard layout is wm's.
- **Desktop.** `velos_front.c` is the part that uses libvui: the clipboard, and the file dialog for a
  download (into `~/Downloads`; the name comes from the server's answer or the address).
- **Changes to NetSurf** are `velos.patch`: a tab strip, Ctrl+T, W, L, R, Tab and F5, an address bar that
  selects all, copies, pastes and searches for what is not an address, Noto fonts for what DejaVu lacks.
- **HTTPS** is libcurl with Mbed TLS and the system's roots; a bad certificate gets NetSurf's own page.
- **JavaScript** is Duktape (ES5 and a little more), on by default; `enable_javascript:0` in
  `~/.netsurf/Choices` turns it off. A script is stopped after 10 s, but the window does not answer meanwhile.
- **Test.** `/bin/test --wm-browser` opens a page and looks for its title, its style sheet's background and
  a box that a script wrote.
- **Host tools.** The build needs flex, bison, gperf, xxd, pkgconf and libpng's and zlib's headers.

### How M62 works

- **ptrace** (`process.c`, `syscall.c`; `<sys/ptrace.h>` in mlibc) has Linux's requests and numbers: attach, seize,
  continue, single step, registers and FPU state, memory, and stops on signals, system calls, `fork`, `execve` and new
  threads. A process may trace those of its own uid that are not setuid; root any. `/proc/PID/maps` and `/proc/PID/mem`
  follow the same rule. `strace` (`user/strace.c`) is VEL OS's own, with its own table of system calls: Linux's needs a
  port of every table it has.
- **gdb** (`ports/gdb`, on GMP, MPFR, expat, libiconv and ncurses) is configured as for Linux with musl; `make test` sets a
  breakpoint in a threaded program, steps, prints, and attaches to a running one. For it `/proc/PID` has `auxv`, `exe` and
  `task`, `tgkill` with pid -1 is Linux's `tkill`, a traced thread's end reaches the tracer's `waitpid`, and a call that a
  tracer's stop cut short is made again. mlibc has unwind tables, so backtraces go through it. `info os`, Python and
  hardware watchpoints are left out.
- **Core dumps** (`coredump.c`): `ulimit -c unlimited`, then a program that a fault or `abort` ends leaves
  `/var/crash/core/NAME-PID.core` (at most 1 GiB, mode 0600), for `gdb PROGRAM CORE`. Off by default, never for setuid or
  confined programs; written with the user's own rights in a directory like `/tmp`, so they can delete it.
- **Crash reports.** User programs and ports are built with `-fno-omit-frame-pointer`; the kernel walks the dying thread's
  frames with checked reads, and `crashd` turns module and offset into function names where there are symbols.
- A signal handler with `SA_SIGINFO` now gets the child's pid, uid and status with `SIGCHLD`, as `timeout` expects.

### How M59a works

- **Kernel.** Partitions are devices (`/dev/vda1`, `/dev/nvme0n1p2`), readable and writable by root; `BLKRRPART` re-reads a
  table while running, and refuses while something on the disk is mounted. `mount` and `umount` are system calls.
- **Tools.** `vpart` (list, new, add, delete, grow; `user/gpt.h` reads and writes the table, both copies and their
  checksums), `mount`, `umount`, and the ports `e2fsprogs` and `dosfstools`. `vpart grow` checks and grows an ext
  filesystem with its partition.
- **After a power cut**, `/etc/vsvc/disk-check` repairs filesystems without a journal that the kernel reported as not
  cleanly unmounted. The root cannot be repaired while it is in use: it has a journal when `vinstall` made it.
- Disk writes go out in chunks of up to 56 KiB on virtio (one page before); AHCI and NVMe still write 4 KiB at a time.
 (until `max_write` is set for them).
- **Encrypted partitions.** `vcrypt open vda3` asks for the passphrase and makes `/dev/vda3c`, the plain text; `vcrypt close`
  takes it away. The block layer decrypts on the way into its cache, so programs and filesystems notice nothing.
- **Disk caches.** What was written is flushed out of the disk's own cache at `fsync`, `sync` and unmount, and once a second
  otherwise. A disk that is told to do so may keep writes for itself in between, which makes many small ones much faster.
- **Health.** `vpart health /dev/sda` prints what the disk says of itself: S.M.A.R.T. of SATA disks, the health log of NVMe.
- **Disk utility** (`user/disks.c`) is a window in front of `vpart`, `mkfs`, `fsck`, `mount`, `vcrypt` and `dd`, and reads the disks
  from `vpart raw`. It stays the user's process: `user/admin.h` starts the same program once more through `vauth` (one
  password), and that one is only a root shell at the other end of a private socket. Passphrases go through that socket and a
  pipe, never on a command line that `ps` shows.

### How M61a works

- `make iso` makes `build/vel-os.iso` (BIOS and UEFI, also for a USB stick): Limine loads the root filesystem into memory
  and the kernel runs from that RAM disk, so the machine's own disk is not touched. It logs in by itself, and a terminal
  says how to install. Tested with 2.5 GiB of memory.
- The **Installer** (`user/installer.c`) starts with the live desktop and is in its menu: language and keyboard, where to install,
  encryption and recovery, the account, a summary, progress. It is a window in front of `vinstall --list` and
  `vinstall --answers -`; `sudo vinstall` asks the same questions in a terminal.
- **Ways to install.** `erase`: the whole disk. `beside`: the free space of a disk with another system, which keeps its partitions
  and files; VEL OS gets an EFI system partition of its own, and its boot menu has the other system. `reinstall`: programs
  and system settings are replaced and the users and their files stay, for repairs.
- **Layout.** A 512 MiB ESP and an ext4 root; with 16 GiB or more also swap (as large as the memory, at most 8 GiB) and a
  recovery system. Every file is read back and compared. The journal is added last, since copying with one takes several
  times as long. The kernel finds the root by its partition name, "VEL OS".
- **Encryption** (M36g): the root is formatted through `vcrypt`; the kernel asks for the passphrase at each start.
- **Recovery** is a whole second copy of the live system with its own kernel. The boot menu's "VEL OS recovery" starts it, and
  the Installer there repairs the main system. On it, as on the live system, administrators need no password: whoever sits
  there can change the disk anyway.
- **From the internet.** `make iso-net` makes `build/vel-os-net.iso`, about 310 MB: the same live system with only the ports that
  the installer and a rescue need (`keep` in `tools/iso.sh`). The Installer then has a page more: minimal, desktop
  (`/usr/share/vpkg/desktop`) or everything (`/usr/share/vpkg/all`); an answer file has `packages=`. `vinstall` first asks the
  repository what that takes (`vpkg --root / plan @desktop`), so without a network, or with another release's repository, it stops
  before the disk is touched. It copies the small system, installs the boot loader, and has `vpkg --root /run/target install`
  download the rest onto the disk, checked by its SHA-512 rather than read back. A lost connection is tried again, after the
  packages that are there; five times in a row without a new one, and the installation ends with the small system, which works,
  and says which command gets the others. A repository is one release's, so that ISO works until the next release.
- **A repair keeps packages** that the installing system does not have, so the recovery system of such an installation, which is
  as small, needs no network. It does not mend them.
- **OEM mode** makes no account: the first start is the Welcome assistant (M61b).
- **The firmware's boot menu** gets an entry "VEL OS" through UEFI runtime services: `kernel/drivers/efi.c` calls them in an
  address space of their own, `SYS_EFIVAR` is for root only, and `efiboot` lists, reorders and deletes the entries.
- A computer started in BIOS mode is refused before anything is erased (Limine puts `fw=BIOS` on the command line): the
  installed disk starts with UEFI only.
- `make iso ANSWERS=file` puts an answer file on the ISO, which then installs with no keys pressed and restarts.
  `make test-install` does that in two machines at once: an empty disk, whose system is then broken and repaired from its
  recovery; and beside a made-up Windows, encrypted, whose partitions must not change by a byte. `make test-install-net` installs
  everything from the small ISO and `build/repo` over a connection that breaks in the middle of a package, after trying without a
  network, and repairs that system without one.

### How M36f works

- **A set** is what Secure Boot has to vouch for together: Limine with its config's hash inside, that config with the
  kernel's hash, the kernel, and `vboot.efi`. `tools/bootset.sh` makes and signs one on the vendor's machine; each lies in its own
  folder on the ESP, `EFI/vel/vN`, and `EFI/vel/current` and `EFI/vel/previous` name two of them.
- **Updating.** The update's signed manifest lists the set's files with their SHA-512 (`SET=dir tools/update.sh ...`).
  `vupdate` checks them, writes the new folder, starts the trial and only then changes `current`. An update without a set is
  refused on such a machine, since its firmware would not start it.
- **Going back.** `vboot` counts the starts as in M36d; the third unconfirmed one puts `previous` into `current`. Both sets are
  complete and signed, so neither depends on the other. `vboot.efi` itself is replaced only when the new set is confirmed.
- **Installing.** `SET=dir tools/iso.sh ...` makes a live system that installs that set. The other systems of a shared disk are not in
  its boot menu (the config is signed, so it can't be written on the spot): the firmware's own menu has them.
- `make test-rollback` tries an update that crashes, with sets too, without Secure Boot; `make test-secureboot` with it.

### How M61b works

- A system installed without an account has `/etc/welcome` (`vinstall`: answer "no" to "Make your account now?", or leave
  `user=` and `password=` out of the answer file; `sudo touch /etc/welcome` does the same on a running one). init then runs
  `wm welcome FD` in place of the greeter, as root, with `HOME=/run/welcome`.
- Pages: language, screen reader, larger text and contrast; keyboard and time zone; the account; appearance. The choices go
  through `<velos/settings.h>` like Settings' own, into that temporary home; the file then becomes the new user's, and the
  language and keyboard also go to `/etc/locale` and `/etc/keymap` for the login screen. Changing the language starts the
  program again in the same window.
- The account is made by `user/account.h`, which the installer and `sudo passwd -a NAME` share. `passwd -a` leaves
  `welcome=1` in the new user's settings, so that user's first login shows the personal pages only.
- **The first desktop** (issue 29): a new user, however the account is made, starts with `wallpaper-image` set to
  `/usr/share/images/glow.jpg` (`FIRST_PICTURE` in `user/account.h`; the live system's `user` has it from `root/home/user`).
  It is written to their settings, not a default in the code, so an update changes nobody's desktop. `tools/backgrounds.c`
  draws this picture and the three others Settings offers, `ridges`, `waves` and `dunes`.

### How M63 works

- `_("text")` in a program, `N_()` for a table, `vui_trn()` for plurals. libvui looks the English text up in
  `/usr/share/locale/LANG/vel.po`, one catalogue per language for all of VEL OS's programs, read as text at start: no
  compiled files, no gettext (mlibc has none). English is the fallback.
- The `language` setting (Settings, Language) decides; wm exports `LANG` from it, and ports follow it through mlibc's
  locales. The login screen uses `/etc/locale`.
- A right-to-left language (none is translated now; `make test` tries it with `LANG=ar_EG`) mirrors the layout in `vui_place`: a program's code does not know. wm draws titles with any character.
- A bundle's own catalogue is `share/locale/LANG/vel.po` in it: `velrun` sets `VELAPP`. `vui_week_sunday` and `vui_decimal` are
  the region's.
- `tools/po-check.py` runs with every build: a missing or unused text, or a translation with other `%` directives, fails.

### How M64 works

- libvui's widgets describe themselves (`vui_describe`: name, role, value; a control takes its name from the label before
  it, `vui_name` gives another). It sends lines to `$XDG_RUNTIME_DIR/reader` (`user/vui/reader.h`): the window and focus,
  changed values, typed characters and the line or character moved to. A password box says "star" only. Any key stops speech.
- `/bin/reader` runs the eSpeak NG port (GPLv3, so a separate program) for each utterance and plays it through soundd. wm
  starts it: Ctrl+Alt+S (also at the login screen, where it gives up root) or Settings, Appearance. Toasts are spoken too.
- The terminal says what programs write, without escape sequences and rulers (`spoken` in `user/term.c`), after what is
  being said. Qt's plug-in (`VelosAccessibility`) turns `QAccessible` events into the same lines.
- `reader --print` writes the lines out: the test reads every built-in widget's name and role that way.

### How notifications work

- `vel_notify(title, text, urgency, open)` in `<velos/notify.h>` (`user/notify.h`, nothing to link) sends one message to
  `$XDG_RUNTIME_DIR/notify/main`, where the panel listens. Any program of the person can, their background services too. A
  desktop over the network has a panel of its own: wm puts its socket into `$NOTIFY_SOCKET`.
- The program doesn't say who it is: the panel takes the sender's process from the kernel (`SO_PEERCRED`) and finds its file
  among the apps. So an app can't send in another one's name. That is why `vel_notify` waits for the panel's answer: the
  process has to be there when it is looked up.
- `open` is a command that a click starts. That of an app without the files permission is not used, since it would run
  without the app's limits: the click then shows the app. `velrun` lets such apps see the socket's folder.
- `user/notices.h` is the panel's side. `notice_goes` alone decides what happens to a notification (nothing, center only, or
  a banner too), so a new rule, such as a focus mode that lets some apps through, goes there. What the person decided is in
  `user/notify_rules.h`, which Settings shares: silent mode and the apps turned off.
- The last 100 are in `~/.local/state/vel/notifications` (mode 0600), a line each, written half a second after a change.
- The banners are one window of the panel, which wm knows by `WM_REQ_POPUP` 3: under the panel's right end, over the windows
  and under menus, and a click elsewhere leaves it. Only the panel's program gets one.
- A live activity (`vel_activity`, `user/activities.h`) is a connection to the same socket that stays open: the app sends what
  to show, with the times to count down to, and the panel draws and counts by itself, so the app needn't wake up each second.
  The end of the connection ends it, also when the app crashes. An app whose notifications are turned off has none.
- The calendar's events (`user/events.h`) are iCalendar files in `~/.local/share/calendar`; the Calendar app writes `local.ics`,
  the panel reads all of them for its dots and shows the event that is on now as a live activity itself, so the Calendar needn't
  run. Links to calendars (`~/.config/calendar-links`, only the person can read it) and a country's public holidays
  (`user/calendar_links.h`) are downloaded into the same folder by `calendar --refresh`, once an hour from the panel; a VTIMEZONE in
  the file is followed. The holidays come from nagerholidays.com when the person picks a country, 30 days apart at least; none are in
  the image, since that project doesn't say whether its data may be passed on. Times are the wall clock's, without a zone. Of `RRULE` everything but BYWEEKNO, BYYEARDAY and hours is read.
- The Timer (`user/timer.c`) uses both: its countdowns are one activity, and one that is over sends an urgent notification,
  which also shows in silent mode. A close while one runs minimizes the window (`WM_REQ_MINIMIZE`, which a program may ask for
  its own); at a log out it asks.
- wm sends its own (a saved screenshot, a cancelled log out) the same way, without waiting; the panel translates them.

### How M65 works

- `swapon /dev/vdb2` (a partition of type swap; `vpart` makes one), `swapoff`; `swapon` alone and `/proc/meminfo` tell how
  much is used, Task manager too. At boot the `swap` service turns on the partitions whose GUIDs `/etc/swap` names; the
  installer makes one, as large as the memory up to 8 GiB, on disks of 16 GiB and more.
- `kernel/mm/swap.c`: a slot is a page of the partition, with a count of the page table entries that name it. An entry
  that is out is not present, has `PTE_SWAP`, its slot in the address bits, and keeps its permission bits.
- The reclaim thread runs below 24 MiB of free memory and stops at 40 MiB: first page cache pages nothing maps, while they
  are over a sixteenth of memory, then private pages whose accessed bit stayed clear since the last visit. It holds the
  process as a ptrace visitor does (no exit or execve meanwhile) and its `uspace.lock` while the pages are written.
- The kernel touches buffers of system calls directly, sometimes under a spinlock, so those pages must not go out:
  `user_readable` and `user_writable` pin the range until the thread's next system call. A ninth range pins the process.
- A fault that finds no memory waits for the reclaim thread; the OOM killer runs only when swap is full or nothing is idle.
- Every `swapon` makes a new random AES-256-XTS key, which never leaves memory. `xts_crypt` uses AES-NI where the cpu has
  it (2.3 GB/s on the development machine), for the encrypted root (M36g) too.
- `make test-swap`: 512 MiB of memory, a program that needs 600 MiB, checked page by page, also after a fork; another
  program must answer meanwhile; the partition must not contain a string that was in memory.
- **Compressed first:** a page that goes out is packed with LZ4 (`kernel/lib/lz4.c`) into a pool in memory, a quarter of it at
  most; what does not shrink enough, or finds the pool full, goes to the disk. Measured with `make test-swap` (512 MiB,
  emulated CPU, a 600 MiB program): 27 s to write and 47 s to read back, against 41 s and 73 s with `nozswap` on the kernel
  command line. `/proc/meminfo` has `Zswap` (the pool) and `Zswapped` (what is in it). `swapon ram` uses the pool alone,
  without a disk.
- **A swap file:** `swapon -c /var/swap 2048` makes one, `swapon /var/swap` uses it, and `/etc/swap` may name it. The kernel
  asks the filesystem once where its blocks are (`swap_file` in `fs/vfs.h`; ext2 and ext4) and then writes past it, so
  nobody else may write the file meanwhile (`ETXTBSY`); a file with holes is refused.
- **`mlock`**, `mlockall` and `munlock` keep pages in memory, up to `RLIMIT_MEMLOCK` (8 MiB; root has no limit). `keyringd`
  locks its keys.

### How M50a works

- Which programs: `elf_is_linux` (elf.c) looks for glibc's or musl's `ld.so` as the interpreter, or a GNU ABI note; anything
  under `/compat/linux` counts too. `uspace.linux_abi` then belongs to the program in memory: fork copies it, execve sets it
  anew, so Linux and VEL OS programs start each other freely.
- `syscall_dispatch` sends such a program's calls to `syscall_linux` (linux.c), which mostly renumbers them and calls
  `syscall_native`, the same switch VEL OS programs reach: flags, errno and most structures were Linux's already. Translated
  for real: `stat`, `getdents64`, `sigaction` and signal masks (Linux's bit n - 1 is signal n), times, `termios`, `select`,
  futex operations, `clone`.
- Paths: `linux_path` tries `/compat/linux` + path first and takes the real path if nothing is there, so a program sees its own
  `/usr/lib` and everybody's `/home`, `/tmp` and `/proc`. `getcwd` and `/proc/self/exe` leave the prefix out. A directory
  that exists in both shows only the Linux one's entries. The `*at` calls hand their directory to
  `copy_path_from_user` in `thread_user.at_fd`.
- Threads: `clone` writes the new tid before the thread runs and clears the same word, with a futex wake, when it exits
  (`pthread_join` waits on it). `vfork` and `posix_spawn` get a copy of the memory, not the memory itself: the caller waits
  for execve or exit, and the 2 KiB of its stack above rsp come back from a child that ended without execve, which is how glibc
  learns why a program didn't start (`struct vfork`, process.c).
- Signals: the frame has Linux's layout for every program now, since glibc unwinds through it to cancel a thread;
  `sigaltstack` works for Linux programs, and `sigsuspend`, `ppoll`, `pselect` and `epoll_pwait` swap the mask atomically
  (`process_mask_call`).
- `openat2` keeps its promises by the strictest rule: with any RESOLVE flag no `..`, no absolute path, no symlink on the way.
- A program under a system call filter starts only programs of its own system: the numbers a filter (M38a's, or seccomp's) knows mean
  something else to the other's.
- A Linux tree: `sh tools/linux-root.sh DIR python3 bash ...` on a Linux machine copies programs with their libraries; put it on
  an ext2 partition and mount that on `/compat/linux`, or copy it there. Symlinks in it must be relative: absolute ones lead
  into VEL OS's own tree.
- Go: its scheduler waits in an edge-triggered epoll. `epoll.c` counts, per descriptor, what has been told: a descriptor is told
  again only after its readiness went away and came back, or after a read, write or accept used some of it up (`epoll_used`,
  called from the system calls). A regular file can't be added (EPERM), as on Linux.
- `strace` shows VEL OS's names for the numbers, so its output for a Linux program is wrong.
- Java: Ubuntu's OpenJDK 21 runs unchanged (`linux-apps.sh DIR openjdk-21-jdk-headless`), `javac` too. It makes an
  `ArithmeticException` of a SIGFPE only if `si_code` says it was a division, so faults carry Linux's codes (`idt.c`,
  `trap.c`, `process_page_fault`); it asks a child's pipe with `FIONREAD` how much there is, which pipes and sockets answer.
  Untried: its windows, sound and OpenGL.
- `make test-linux`: `tools/linux-test/check.c` (dynamic and static: threads, cancellation, alternate stacks, masks, vfork,
  paths), `check.sh` (find, grep, tar, diff, sed, git) and `check.py`, all with the build machine's own binaries.

### How Linux sandboxes work (M38b)

What Chromium's setuid helper and its seccomp filters ask for, for Linux programs only:

- **seccomp:** `kernel/core/seccomp.c` checks and runs classic BPF. The filters hang in the same chain as M38a's (`struct sysfilter`), so
  they are inherited and only ever get stricter. All run at every call, and the strictest answer counts. `SECCOMP_RET_TRAP` sends SIGSYS with
  the call in `siginfo` and its registers in the `ucontext`, where the handler puts the result. A filter is the whole process's.
- **Pid namespace:** `clone(CLONE_NEWPID)`, root only and not nested, counts from 1. `linux.c` translates at its edge (`pid_in`, `pid_out`: the
  kernel's number less `pid_base`), so nothing below knows. Its first process takes the others with it. `/proc` shows the kernel's
  numbers. `CLONE_NEWNET` is no network at all; `CLONE_NEWUSER` stays refused, which is how Chromium comes to use its setuid helper.
- **`chroot`**, root only, sets the same root as `SYS_PIVOT_ROOT`. A symlink never leads out of a root (`lookup` in vfs.c); a directory opened
  before is good for what is below it, not for `..`. Processes made with `CLONE_FS` share root and directory: a change waits in
  `new_dirs` until the other's next system call.
- **Who sent it:** `SO_PASSCRED` puts the sender's true ids, in the reader's numbering, before the files (`SCM_CREDENTIALS`). What a program
  sends as such is ignored.
- **The package `chromium`** (`ports/chromium`; 191 MB to download, 429 MB on the disk; `make repo CHROMIUM=1`) is Debian's build with everything it
  is linked with, glibc included, in `/compat/linux/opt/chromium`, so it shares no file with `swift-dev` or a Linux tree of one's own. Only the paths of its
  loader and libraries are changed (`patchelf`, as an rpath: a setuid program takes no `LD_LIBRARY_PATH`). `snapshot=` in the recipe
  is a moment of Debian's archive, whose signatures apt checks from a key pinned by its checksum: the same recipe gives the same version, and
  a security update is a later moment, by hand. `/usr/bin/chromium` starts it, and not without its helper. It is a plain program of
  the desktop, not a bundle: `velrun` sets `no_new_privs`, with which a setuid helper gets no rights. Its window needs data that a page
  without one doesn't, and it dies without a useful word when some is missing: the keyboards (`xkb`, whose path is compiled in, so the
  recipe writes over it), and for GTK's file dialog the settings' schemas and `mime.cache`.
- **The helper's right:** `vpkg` drops setuid from every package but `base`; `chrome-sandbox` is the one other file it lets have it, by its whole path.
- `check_sandbox` in `tools/linux-test/check.c` tests each part, ways out of the jail included; `make test-chromium` the package.

### How M50b works

- `elf.c` widens a 32-bit file's headers into the 64-bit structures, so one loader serves both. `uspace.compat` marks the
  program: code, heap, mappings (from 1 GiB up) and stack lie below 4 GiB, and argv, envp and auxv are 32-bit words.
- Calls come through `int 0x80` only; there is no vDSO, and glibc then uses nothing else. `linux32.c` turns i386's numbers and
  structures into the 64-bit ones and calls `linux_call`. A structure that differs is rewritten in the program's own stack, below
  its stack pointer, where the 64-bit call checks it as it would any program's. A call that only has another number is in the
  table `same`. A 64-bit program's `int 0x80`, and `syscall` in 32-bit code, answer ENOSYS.
- Segments: 0x38 is the 32-bit code segment; three descriptors after it belong to the running thread, for `set_thread_area`
  (glibc keeps its thread pointer in gs). `struct thread_segs` is switched with the thread, only when one of the two is 32-bit.
- Signal frames have i386's two layouts (process.c); x87 and SSE registers are saved, but a handler can't look at them.
- `make test-linux` builds `check.c` for 32 bits too, dynamic, and static with 64-bit times, if the compiler can (`gcc-multilib`).

### How M50c works

- `/bin/linux PROGRAM ARGS` looks the program up in `/compat/linux`, sets the environment Linux desktop programs expect and
  execs it. The first call in a session also forks the display server: a small Wayland compositor (`user/linux.c`) on
  `$XDG_RUNTIME_DIR/wayland-0`, itself an ordinary wm client, where every Linux window is a window of wm's. It ends with wm and logs
  to `$XDG_RUNTIME_DIR/linux.log`. wm knows nothing about it, so §7's rule stands: VEL OS's own desktop speaks no Wayland or X11.
- X11: the server listens on `/tmp/.X11-unix` and starts the tree's own Xwayland, rootless, at the first connection. `user/xwm.h`
  is the X window manager that goes with it, on the bare X protocol.
  It gives windows no frame window, which Java must be told (`_JAVA_AWT_WM_NONREPARENTING`), or its menus close at once.
- The clipboard is VEL OS's (`/tmp/clipboard-UID`), offered to Wayland and X programs as text, and filled from theirs.
- Sound: `/bin/pulsed` speaks PulseAudio's native protocol (version 12) on `$XDG_RUNTIME_DIR/pulse/native` and opens one soundd
  connection a stream. ALSA programs reach it through the tree's `asound.conf`.
  A program may send more than it was asked for (ALSA's plugin does): that counts against what it is asked for next, as in
  PulseAudio, or both sides wait for each other.
  GStreamer (WebKit) wants PulseAudio protocol 22, so it needs `gstreamer1.0-alsa` and `libasound2-plugins` in the tree.
- `/bin/bwrap` stands in for bubblewrap, in which GTK's image loaders (glycin) insist on running. It is **not a sandbox**: the
  program inside can read what the user can.
- GTK 4 is told to draw with cairo: without a GPU it would compile shaders for the CPU, which takes minutes in QEMU.
- What it asked of the kernel: seals on `memfd` (a sealed file can't shrink under its reader), `/dev/shm`, timers that send signals
  (one kernel thread for all), sockets sent through sockets, epoll's one-shot mode, and private futexes keyed
  by address space and address: the physical page changes when fork's copy-on-write moves it, and sleepers were never woken.
- A tree: `sh tools/linux-apps.sh DIR PACKAGE...` on Ubuntu or Debian fetches the packages and what they need (signatures
  checked, no root needed); put DIR on an ext2 partition and mount it on `/compat/linux`. Absolute links are made relative,
  and Java gets its list of certificates.
- `make test-linux` runs `tools/linux-test/display.py` in a wm: a Wayland window with a frame, a buffer that shrinks under the
  server, and PulseAudio's handshake. X11, the clipboard, real programs and the sound itself were checked by hand.

### How M56 works

- `kernel/net/firewall.c` looks at each Ethernet frame before lwIP does. Inbound is refused unless it answers a
  connection made here, is ICMP or DHCP, or goes to an open port. Loopback is not filtered. New connections are limited
  to 5000 a second (200 before M51b); refusals are counted and logged.
- **Ports follow services:** `listen=tcp/22` in a service file opens the port while vsvc has that service enabled.
  `vfw allow tcp/8000` opens one by hand. Rules are in `/etc/vfw.conf`, loaded by the `firewall` service, and go to the
  kernel through `/proc/net/firewall`.
- **Outbound** is checked where a socket connects or sends, since the kernel knows its uid and program:
  `vfw deny-out user NAME` or `program PATH`. `vfw ports` lists sockets with their program and user (`/proc/net/sockets`).
- Ports below 1024 need root.
- **NAT** (`net/nat.c`): each open of `/dev/tap` is a network 10.77.N.0/24 with this machine as 10.77.N.1; the program that
  opened it reads and writes Ethernet frames (virtual machines, M52). What they send elsewhere leaves with this machine's
  address and a port of ours, as that program's own connection: the outbound rules hold for it. One user's networks reach
  each other, not another user's. Translation happens before lwIP sees the frame, since `ip4_forward` clears checksums.

### How M57 works

- **`vcluster`** (`user/vcluster.c`) is one program with no daemon of its own. A machine reaches another over SSH (M55d), so both
  ends' keys are checked, and the key of the one that calls may only start `vcluster serve` there, as the user "cluster".
  `vcluster init NAME ADDRESS` prints a line; `vcluster join LINE` on the other machine lets it in. Who is in the group wheel
  may give out work. It builds on Linux too, so WSL hosts can be nodes.
- **A job** (`vcluster run`) is a command, its files and what it needs. It goes to the least busy node with room, runs in an
  empty folder under limits, and its results come back. Files travel once: a node keeps them by their hash. `--cache` keeps
  results by the hash of command and files.
- **A lost node:** SSH's keepalive notices it within 15 s, the first answer has 30 s, and its jobs run elsewhere.
- **Task manager** lists the nodes on a machine that is in a cluster.
- **Ports** (`tools/cluster-port.sh`, `make repo CLUSTER=1`): a port's sources, its recipe, the sysroot and what it is built
  against go into one tar file, whose hash names the result in `~/.cache/velos-ports`. The build runs in
  `/tmp/velos-build/<port>` on each node with a fixed clock and language, so all nodes make the same bytes. Nodes must have
  the same clang as the machine that asks.
- **llvm and qt** build on the asking machine and send each compile away (`tools/cluster-cc`): the preprocessor runs where the
  headers are, the compiler where there is room. That costs about 0.1 s a file on one machine.

### How M40a works

- **`/dev/gpu`** (`drivers/gpu.h`, `<velos/gpu.h>` for programs) has six ioctls: the host's capabilities, make and free a
  resource, copy to and from the host, and submit virgl commands. The host (virglrenderer in QEMU) turns the commands into its
  own OpenGL. Every open is a context of its own, and a resource is known only to the context that made it, so programs can't
  reach each other's; the host checks boxes and offsets against the resource's memory. Closing it frees everything.
- **One queue.** The screen's thread and the programs take turns on virtio-gpu's control queue, one command at a time, each
  waiting for its answer. Without a fence that comes when virglrenderer has taken the command, and for a read when the pixels
  have arrived.
- **Mesa** thinks it talks to a rendering server: its `vtest` winsys, made for tests over a socket, already keeps resources in
  shared memory and shows pictures through a software window system. `ports/mesa/gpu.c` replaces the socket with the ioctls.
  Mesa takes VEL OS for Managarm, which has the same C library. `LIBGL_ALWAYS_SOFTWARE=1` asks for llvmpipe, which is also what
  a program gets without 3D.
- **Windows.** EGL's native window is a `struct velos_egl_window` (`<velos/egl_window.h>`): a size, and a function that gets
  each finished picture. SDL's driver copies it into the window's buffer, so wm composes on the cpu as before.
- **SDL2 programs** find `libEGL.so.1` when they ask for OpenGL, so nothing in the image depends on the port. `libGL.so.1` is
  libGLESv2 under another name: desktop OpenGL's functions come from `eglGetProcAddress`, as SDL asks for them.

### How M49a works

- **The SDK** (`build/ports/swift/build/sdk`, 200 MB) is what `swift build --swift-sdks-path DIR --swift-sdk velos` reads: a
  sysroot with mlibc, libc++, curl and the Swift libraries, and a `toolset.json`. The compiler is the prebuilt one for
  Linux with its target `x86_64-unknown-linux-musl`. Swift's own static Linux SDK can't be used: it is built for musl's
  `pthread_mutex_t` and other structures, which are smaller than mlibc's.
- **Linking.** swiftc and SwiftPM link through `sdk/bin/clang` (`ports/swift/linker.sh`), which links as `velos-cc` does and
  names every library: a static archive gives a program only what it uses. A program with Foundation is about 60 MB, half of
  it ICU's tables; one without is 6 MB.
- **What mlibc lacks** is in `ports/swift/include`: Linux's `syscall()` for futexes, `sendfile`, `ifaddrs`, `nl_types`, and
  `fts`, whose code is mandoc's. The patches replace priority-inheriting futexes with plain ones, and take the program's
  arguments from `ld.so`.
- **What Swift found in VEL OS**, now fixed for every program: `select()` cleared a whole `fd_set` even for a caller whose
  set was shorter, overwriting its neighbours in memory; an owner could not `chown` a file to themself or to one of their
  groups; `mktemp`, `clock_getres` and `pthread_getname_np` were missing; and `/proc/TID/stat` is new, with which
  libdispatch sees whether its workers are blocked.

### How M49b works

- **`swift-dev`** (`ports/swift-dev`) is 1.05 GB on the disk and 345 MB to download, so it is never in the image: `make repo SWIFT_DEV=1` puts it in
  the repository. Everything of Linux's is under `/compat/linux`: the compiler without debug symbols in `opt/swift`, the SDK of `ports/swift` in
  `opt/swift-sdk`, and of the build machine glibc, the libraries the compiler needs, a `sh` for the SDK's linker script, and glibc's headers, since a
  `Package.swift` is compiled for Linux and run. libxml2 is a stand-in that is never called. vpkg refuses to write over files that
  are not the package's, so it doesn't go on top of a Linux tree of one's own.
- **`swiftapp`** is a shell script. An app's folder has `Package.swift`, `Sources/` and `Info`, which becomes the bundle's; VelUI is
  in `/usr/share/swift/VelUI`. git is VEL OS's own, https included
  (`git-remote-http`, with libcurl and mbedTLS linked in), so SwiftPM fetches packages from GitHub.
- **Places in files.** The terminal takes the word under a Ctrl click, joined over the rows a long line fills, up to `:LINE:COLUMN`; a path that
  isn't absolute starts at the shell's `/proc/PID/cwd`. `edit FILE:LINE:COLUMN` is what it starts. This works for every compiler's messages.
- **What it asked of the kernel:** `FUTEX_LOCK_PI` and `FUTEX_UNLOCK_PI` (`linux_futex_pi`). libdispatch takes any other answer than a lock
  for a broken program and stops, which happened now and then, when two threads met. A signal doesn't end the wait, whatever
  its handler's flags say (`restart_always`), because glibc doesn't look at EINTR there.
- The compiler needs SSSE3, which QEMU's `qemu64` lacks; `make run` turns it on, and the virtual machines VEL OS starts itself have it (`-cpu max`).

### How M52a works

- **QEMU** (`ports/qemu`, 10.2.1, on glib, pixman, libslirp and SDL2) is `qemu-system-x86_64` with its own emulator and KVM, plus
  `qemu-img` and the BIOS and UEFI firmware in `/usr/share/qemu`. The recipe writes the configuration that `configure` would.
  Virtual machines and `dockervm` ask for `-accel kvm` first and get the emulator where there is no AMD-V.
- **What the recipe changes for KVM:** QEMU 10 asks for an interrupt chip in the kernel, ioeventfd, guest debugging, machine checks and a
  clock for guests, which `/dev/kvm` doesn't have. The recipe takes these demands out, and gives guests QEMU's own APIC again, which QEMU 8
  took from them (the code that delivers its interrupts is still there). With a new version of QEMU, look at these first.
- **For it the kernel got** `sigaltstack` (QEMU's coroutines start on one), `sigwait` and `sigtimedwait`; libdispatch
  (M49a) added `timerfd`, which was only for Linux programs before. glib comes without GIO, which wants a table of mounts
  written for each system.
- **Virtual machines** (`user/vms.c`) keeps each one in `~/VMs/NAME`: `config`, `disk.qcow2`, the UEFI variables, QEMU's
  `monitor` socket and `log`. A machine runs when something answers on `monitor`; Shut down presses its power button
  there, Turn off ends QEMU. wm starts programs by a short line of words, so `vms --run NAME` turns itself into QEMU.
  When QEMU ends at once, the window shows what it said.
- **Checked** by hand with `tools/iso.sh`'s disc of a cut-down VEL OS: it boots to its login with two processors, pings the
  gateway and fetches a page from the VEL OS around it. `make test` boots a tiny guest and checks the app's window.
- **How slow.** On a VEL OS that is itself in QEMU without KVM, a 245 MB VEL OS disc takes about five minutes to its first
  messages, because the boot loader reads all of it through the BIOS; the full 800 MB one did not finish in eight.
- **Not tried:** a Linux disc (none was downloaded).

### How M52b works

- **`/dev/kvm`** (`arch/x86_64/kvm.c`) speaks Linux's KVM as far as QEMU needs it with `kernel-irqchip=off`: a machine, its memory
  slots, up to 16 processors, registers, XSAVE's too, MSRs, CPUID, `KVM_INTERRUPT`, `KVM_NMI`. Without AMD-V, opening it fails with ENODEV.
- **Running:** `KVM_RUN` enters the guest (`svm_run.S`) until something ends it. Any interrupt of ours does, so the scheduler
  and signals work as for other programs. Port I/O, HLT and accesses to addresses with no memory go to user space; for the
  last, a small decoder knows the instructions compilers use on device registers.
- **Memory:** nested page tables are filled as the guest touches pages of its owner's memory. Each entry holds a reference to
  its page, so `munmap` or swap can't take it away. Taking a slot away stops the processors and starts with empty tables.
- **Safety:** the VMCB is never shared with user space, VMRUN checks what was put into it (`KVM_EXIT_FAIL_ENTRY`), and only the
  process that made a machine can run it. `/bin/fuzz` opens `/dev/kvm` too.
- **Signals:** QEMU stops a processor and hands it interrupts with a signal, so one has to end the run at once. `thread_wake` interrupts the
  cpu of a thread that is busy, and `enter()` looks for signals once more with interrupts off.
- **Every access to the APIC** ends the run and goes to QEMU, as there is no interrupt chip in the kernel. That is the next step when a guest's
  timer or its disk and network are too slow.
- **Tests:** groups `kvm` and `qemu` of `make test`, on QEMU's imitation of AMD-V (`-cpu qemu64,+svm,+npt`).
- **Seen by hand**, on the same imitation: the Linux of `dockervm` (7.0, one processor) boots to its shell in 80 to 100 seconds, in which
  the emulator got through a quarter of its messages. Not every time: of six boots one got there, two were reset on the way and three were
  still going when their time (80 seconds, several at once) was up.
- **The imitation is to blame, as far as can be seen:** QEMU 10.2.1 sometimes stays in guest mode after a run has ended. VEL OS was
  interrupted right after `cli; stgi`, and its first instruction after `vmrun` was looked up in the guest's nested tables; a kernel can cause
  neither. Real AMD-V is untested. Linux with two processors was reset within two minutes in every run (with `thread=single` one of three
  reached its shell), so `/dev/kvm` reports one processor there and QEMU takes its emulator for more. `dockervm` and `vms` ask for two or
  more, so on the imitation they run as before.

### How M51b works

- **lwIP stays**, tuned rather than replaced (`net/port/lwipopts.h`): 256 KiB windows with scaling, selective
  acknowledgements, 16 384 sockets, listen queues of 255 whose overflow leaves a SYN unanswered, the card's receive thread
  going through the stack itself, and a checksum that adds 8 bytes at a time. Its one lock stays the limit.
- **virtio-net** has 256 buffers each way; while the driver or the device is at work the other does not signal it.
- **Readiness:** lwIP tells the socket layer about each event (`on_event` in `net/socket.c`), so `poll` no longer wakes every
  100 ms, only programs that wait for that socket are woken (`struct poller`), and `epoll_wait` looks only at sockets that
  had an event, not at all of them.
- **A process** may have 65 536 descriptors: its table grows, and the limit of 1024 can be raised by root.
- A SYN that reuses the port of a connection in TIME_WAIT is accepted (RFC 6191), through lwIP's input hook.
- `make test-net-load` measures over a tap in a network namespace (no root): 10 000 connections opened in 26 s, none
  failed, each answered; 0.94 Gbit/s sent on one connection and 0.28 received, on an emulated CPU without UBSan. With the
  kernel as it is built, UBSan on: 0.47 and 0.19, against 0.10 and 0.09 before M51b.

### How extended attributes work

- `getxattr`, `setxattr`, `listxattr` and `removexattr` as on Linux, for programs of both kinds; `xattr` in a terminal.
  `user.` attributes follow the file's permissions, `trusted.` and `security.` ones are root's to set.
- ext2 and ext4 keep them in a block of the file's own (`i_file_acl`), all of a file's in one block. Those Linux puts behind
  the inode are read, and move to the block with the first change. Linux's `e2fsck` checks both forms after the tests.
  tmpfs, FAT and exFAT have none (`EOPNOTSUPP`).

### How M55d works

- `/etc/vsvc/ssh` starts Dropbear through `/usr/libexec/ssh-server`, which makes the host key on first use. It ships as
  `ssh.off`: **Settings → Sharing → Remote login** renames it, which starts the server and opens port 22 together.
- Keys only (`-s`), no root login (`-w`), local port forwarding, `scp`, and SFTP with OpenSSH's `sftp-server`
  (`ports/openssh-sftp`). Settings shows the host key's fingerprint, to compare at the first connection.

### How M55a works

- **Sessions.** `user/seat.h` starts and ends one, for init (at the screen) and vncd (over the network): a login id every
  process inherits, `/run/user/UID`, the user's services, and `/run/sessions/UID.LOGIN` while it lasts.
- **The screen's turn.** Each desktop at the machine is a wm with a socket to init (`$WM_SEAT`). **Switch user** in the vel
  menu makes init tell that wm to let go; it closes the screen and the input, stops drawing and goes on. init gives the
  devices back to root and shows the greeter; whoever logs in gets their waiting session back, or a new one (up to four).
- **No peeking.** `/dev/fb0`, `/dev/input`, `/dev/fbmode` and `/dev/fbcursor` remember which owner they were opened under:
  after a `chown` to somebody else, what was open before gives `EIO` (`devfs.c`), so a program left behind cannot read the
  next user's keys or screen.
- **Headless.** With `$WM_HEADLESS` wm draws into shared memory and gets its input over a socket (`user/remote.h`).
- `make test-seat` drives it with QEMU's keyboard, two users in turn.

### How M55b works

- `vncd` listens on 127.0.0.1:5900 only (reach it with `ssh -L 5900:127.0.0.1:5900`); it ships as `/etc/vsvc/vnc.off`, and
  **Settings → Sharing → Remote desktop** turns it on. Each connection gets a greeter in a headless wm, then the user's
  session: a new one, or the one they left. A second viewer takes over from the first. root may not log in this way.
- What reads the client's bytes (`user/rfb.h`) is a process of its own, as nobody (uid 65534), behind a system call filter.
  Encodings: Raw, ZRLE, Tight (JPEG); 64x64 tiles that differ from what was sent. The desktop takes the client window's
  size (ExtendedDesktopSize, up to 1920x1200). Text goes both ways through the clipboard, Latin-1 only.
- Limits: Restart and Shut down in a remote session only log out; SDL, Qt and NetSurf still ask `/dev/fbinfo` for the size.
- `make test-vnc` does all of this from the host through an SSH tunnel.

### How M55c works

- `vncd --rdp` is the same daemon with another protocol (`user/rdp.h`): the greeter, sessions that survive a connection, and
  a confined process per connection. It ships as `/etc/vsvc/rdp.off`; **Settings → Sharing** turns it on, which opens port
  3389 to everyone, since RDP is encrypted. A session belongs to the protocol it began with.
- TLS 1.2 with a certificate made at the first start (`/etc/rdp`); Settings shows its fingerprint. No NLA: the greeter asks
  for the password, with its limit on wrong ones. A client that offers no TLS is refused.
- The picture goes as bitmaps in the RDP 6 planar codec (lossless), only tiles that changed. The desktop takes the client
  window's size, also when it changes (Display Control channel). The clipboard is Unicode text.
- **Sound:** the session has a `soundd` of its own (`soundd to FD`, listening on `$SOUND_SOCKET`), whose output goes to the
  client as 48 kHz PCM, never to the machine's card. In a VNC session nobody hears it.
- `make test-rdp` does all of this from the host.

### How the keyring works

- `keyringd` (root) keeps `/var/lib/keyring/UID`: names and values encrypted with XChaCha20-Poly1305. The key is Argon2id
  (16 MiB, 3 rounds) of the login password; it is made by `secret`, so the daemon never sees a password. It checks who asks
  with `SO_PEERCRED`.
- The greeter and `login` unlock it, the end of a user's last desktop session locks it, `passwd` changes its password too.
  After a login with an SSH key: `secret unlock`. When root changed the password: `secret change`, with the old one.
- `secret set|get|delete|list NAME`, or `user/keyring.h` from C. Any program of the user can read all of it: it protects
  against other users and against whoever has the disk.

### How M60a works

`vrun` (`user/vrun.c`, root only) runs a container: a process tree with its own root, process numbers, address and limits. `vrun run` writes an OCI `config.json` and then does what `vrun bundle DIRECTORY NAME` does with one written elsewhere.

- **Resource groups** (`kernel/core/group.c`, `SYS_GROUP`): a tree of groups held by file descriptors; a process is in one and its children start there. A limit holds for everything below it. Memory is counted a page at a time where a process gets one (`add_resident`) and for tmpfs files; when a page would pass the limit, the kernel ends the biggest process *of that group* and tries again. CPU and disk are paid afterwards: a process that used more than its group may waits before it returns to user mode (`pay_group`), with 50 ms of slack. Weights order the run queue by the CPU time each group had, divided by its weight.
- **Overlay** (`kernel/fs/overlay.c`, `SYS_OVERLAY`): `top:layer:...:base` shown as one tree. A file is copied up when it is first opened for writing. Whiteouts are files named `.wh.NAME`, as in an OCI layer, so unpacking a layer with `tar` is all the work there is. The page cache looks through to the file below (`vnode_ops.real`), so ten containers of an image have its libraries in memory once.
- **Bind** (`SYS_BIND_DIR`) shows a file or directory at a second place. The container's `/proc` and device files are bound into its root from outside; `/dev/vda` is not among them. In a container `/proc`'s settings can't be written, and `reboot`, setting the clock and logging in as somebody are refused, even for its root.
- **Address** (`kernel/net/container.c`): each container has one of 10.88.0.0/24, on a loopback interface of its own in the machine's one lwIP. Its sockets bind to and send from that address only: 0.0.0.0 and 127.0.0.1 both mean it. So two containers each have a port 80, and the machine's own services on 127.0.0.1 can't be reached from inside. Card traffic never carries these addresses (`net.c`); outgoing connections use the machine's address, as with NAT. A published port (`-p`) is a relay in `vrun`.
  Known gaps: System V shared memory ids are the same for every container, and everything of `/proc` can be read.
- **Images** are in `/var/lib/vrun`: `layers/` (by digest, shared), `images/` and `containers/NAME/changes`. A layer is checked against its SHA-256 before it is unpacked. An image whose `os` isn't `velos` is refused, with the reason.

### How M60b works

- **`dockervm`** (`user/dockervm.c`) starts a small Linux in QEMU with Docker's daemon in it, one for each user, and as `docker` it does so
  when needed and then runs Docker's own command (`/compat/linux/usr/bin/docker`, through M50a). `dockervm start | stop | status | log`.
  Settings are in `~/.config/dockervm`: `memory=` (MB), `cpus=`, `disk=` (GB), `share=FOLDER` (the home directory if there is none).
- **The socket** `$XDG_RUNTIME_DIR/docker/api.sock` is only the user's. Each connection is passed to the daemon in the machine.
- **Folders** have the same path in Linux as here, so `-v ~/site:/www` just works. Each is served over 9P (9P2000.L) by a process that has the
  folder as its root and no network, so a container that breaks out into its Linux still sees only shared folders, with the user's rights.
- **Published ports** (`-p 8080:80`): dockervm follows Docker's events and has QEMU open the same ports here, on the same addresses.
- **In the machine** (`tools/dockervm/init`): a read-only system, a disk for `/var/lib/docker` that grows in `~/.local/share/dockervm`, and
  firewall rules that keep containers away from the daemon's port and the folders' servers. `host.docker.internal` is VEL OS, whose
  services on 127.0.0.1 containers can reach, as with Docker Desktop.
- What doesn't work in shared folders: `inotify` for changes made outside, `chown` (ignored), and writable `mmap`.
- **Slow machines:** the machine's `init` waits for its network card and disk, and starts containerd itself, since dockerd gives it only 15
  seconds. When Docker's daemon ends, so does the machine, and `docker` shows its log.
- `tools/dockervm-image.sh` makes the system image from Alpine's and Docker's downloads.

### How M58a works

- **FUSE** (`kernel/fs/fuse.c`): `/dev/fuse` and Linux's protocol, version 7.31, so programs written for Linux need no change.
  Opening the device makes a connection, mounting ties it to a directory, and each operation becomes a request that the
  program reads and answers. Whoever waits for an answer can be killed. When the program ends, everything answers ENOTCONN
  until it is unmounted.
- Who may: any user, on a directory of their own. Then only that user sees in, not even root, because the program decides what is
  read there and how long it takes. Setuid bits and devices don't count in it. root can open one to everybody (`-A`).
- The answers are checked like any untrusted input: lengths, names with "/", errors outside errno's range.
- `user/fuse.h`: a filesystem as a struct of functions by path, for VEL OS's own programs.
- **sshfs** (`user/sshfs.c`): SFTP version 3 through `dbclient`, which does the keys and passwords. What a file is stays known for a
  second; small writes are gathered up to 128 KiB and go out on close, or before somebody looks at the file; an error in one
  of them is reported by the next write or by close. Reads fetch 128 KiB at a time.
- Found on the way: lwIP held back an acknowledgement for up to 250 ms, which made every small write
  over SSH that slow. It is 50 ms now (`TCP_TMR_INTERVAL`, lwipopts.h).
- **nfsd** (`user/nfsd.c`, service `nfs`): NFS 3, the mount protocol and the port mapper, over TCP. `/etc/exports` has a line for each
  folder: `/srv/films 192.168.1.0/24 user ro`. Who the client says is asking is ignored: everybody from that network has that
  user's rights. Each folder is served by a process of its own with that user's rights and the folder as its root, and the one
  that talks to the network can open nothing. On Linux: `mount -t nfs -o vers=3,nolock MACHINE:/srv/films /mnt`.
- **smbd** (`user/smbd.c`, service `smb`): SMB 2.0.2 and 2.1 for Windows, macOS and Linux. `/etc/shares`: `films /srv/films anna,user ro`.
  A user needs a second password, set with `sudo smbd -p USER`: NTLM needs a hash of its own (MD4 without salt, so
  `/etc/smbpasswd` is for root only, and the password shouldn't be used elsewhere). Until the login the other side talks to a
  process without rights and files, which only passes the login on to be checked; after it the connection runs as that user, and
  every message is signed (HMAC-SHA256). SMB 1 isn't there. Nothing is encrypted: for networks one trusts.

### How M58b works

- **`vstore`** (`user/vstore.c`, service `vstore`) shows the same directory, `/cluster`, on every machine that belongs to it, through
  `user/fuse.h`. To set it up: `vcluster` first (M57a), **each machine joined with each other**; on the first `sudo vstore init`; the service
  on all of them (`sudo mv /etc/vsvc/vstore.off /etc/vsvc/vstore`); then on the first `sudo vstore add NAME` for each other. `/etc/vstore`:
  `copies=2`, `grace=300`. Three machines are the least with which one may fail.
- **Pieces.** A file is cut into pieces of 1 MiB, each named by its BLAKE2b hash. A new piece is written here and sent to the next
  machine (chosen by the hash, so they spread evenly) before the file's change is made. The hash is checked at every read and
  arrival, so a damaged piece is noticed and fetched from elsewhere. Equal pieces are kept once.
- **Names, sizes and who has which piece** are in memory on every machine, and change in the same order everywhere: a change goes to
  the leader, into its log, to the others' logs, and counts once more than half have it on disk (Raft: elections, log, snapshots,
  machines let in one at a time). Every change has a number of its own, so one that is asked for again after the leader was
  lost happens once. Before an answer about names, a machine asks the leader how far the log is, unless it did in the last 0.1 s.
- **Fewer than half left:** files can be read, not written. **A machine away for longer than `grace`:** the leader has its pieces
  copied to others; when it comes back, the copies too many are dropped. Pieces nobody needs are deleted later, by each machine.
- **The links** are SSH, through `vcluster`: `vcluster connect NAME store` here, `vcluster serve` there, which passes them to the service.
- What it doesn't do: locks between machines (the last to close a file wins), names in more memory than one machine has, S3.
- How it was tried, besides `make test-cluster`: three stores on Linux with writers on each while machines were killed and lines cut
  at random; every file a writer was told is safe was there, the same on all three.

### How M59b works

- **TRIM**: `block_trim` drops the sectors from the block cache and passes the range to the disk's driver: virtio-blk's discard, NVMe's dataset management (deallocate), ATA's DATA SET MANAGEMENT through AHCI; a mirror passes it to both halves. USB disks are not told. `fstrim` (`user/fstrim.c`) asks through Linux's `FITRIM`; the ext2/ext4 driver goes through the block groups, holding its lock for one group at a time, and first makes sure that the bitmap saying these blocks are free is on the disk. The service `fstrim` does it for every filesystem once a week. There is no `discard` mount option: telling the disk at every delete costs more than it brings, and Linux distributions use the weekly timer too. On an encrypted partition the disk learns which sectors are free, though not what was in them.
- **Keeping files in one piece**: a file that grows keeps a run of free blocks after its end for itself (`file_block`, `keep`): 8 at first, then as many as it has, up to 1024. Two files written at the same time no longer take turns block by block. The run is only in memory and is let go of at the last close; when nothing else is free, others may take it.
- `filefrag` says in how many pieces a file is (Linux's `FIEMAP`), `e2freefrag /dev/vda2` how the free space is cut up. There is no online defragmenter: the reports show no need for one.

### How M51a works

- **No screen.** Without a framebuffer from Limine the kernel no longer panics: `/dev/fb0` gives `ENXIO`, and init shows the
  text login. The console is also on the serial line, both ways (`serial.c` reads COM1 by interrupt).
- **Watchdog.** `kernel/drivers/watchdog.c` drives Intel's 6300ESB (QEMU: `-device i6300esb`): a kernel thread starts it
  over every 5 s, and 30 s after the kernel stops it resets the machine.
- `make test-headless` boots with no display device and manages the machine from the host with OpenSSH: key login, `scp`,
  `sftp`, passwords refused, a killed service restarted, a login on the serial line; then a kernel that panics on purpose
  must be reset by the watchdog.

### How M48 works

- `.github/workflows/ci.yml` runs `make test` and `make test-headless` on every push, and the fuzzer every night. It builds no
  ports: `PREBUILT=release` takes their packages from the ports' own repository.
- **The ports are a repository of their own**, `vel-os-ports`, and here the submodule `ports/`: a commit of VEL OS names
  the very recipes it goes with. Its workflow builds them with VEL OS at the commit in its file `VELOS` (the build scripts,
  mlibc and libvui stay here, so there is no separate SDK to keep in step), runs `make test` with them, and publishes the packages as the GitHub release
  `build-<commit>`, signed with a key of its own whose public half, `key.pub`, the submodule brings. A release per commit,
  not one repository that changes: an older VEL OS still finds its packages. What installed systems use is not that but the
  repository of a VEL OS release (below).
  A change here to what ports are built from (`user/wm.h`, `user/vui`'s headers, `tools/velos-cc`) goes through the ports first: `ports/README.md`.
- The ports' workflow builds LLVM and the ports that do not need it in two parallel jobs, then the rest in a third.
  `tools/ci-ports.sh` keeps `build/ports` in a cache and knows a port by a hash of its recipe, since a checkout resets all
  file times; a run that hits GitHub's limit of 6 hours leaves its half-done LLVM for the next.
- `.github/workflows/release.yml` turns a tag `v*` into a release with `tools/release.sh`, the ports from their packages: ISO, USB image, changelog
  (`tools/changelog.sh`: milestones that became Done since the last release) and signed update files.
- **Canaries.** A tag with a hyphen, such as `v1.0.0-canary.0`, makes a pre-release on GitHub: the ISO, USB image and update files,
  but no small ISO, and Pages is left alone, or every installed system would be offered the canary. So a canary takes neither
  packages nor updates from the network until a newer release is out. `tools/os-release.sh` writes the tag into
  `/usr/lib/os-release` (`/etc/os-release` links to it), which About and Settings show; between tags it is what `git describe` says.
  Updates still compare the number of commits, `OS_VERSION`.
- The same workflow then puts `build/repo`, the signed packages and the update folder, on **GitHub Pages**
  (`https://OWNER.github.io/REPOSITORY`, or the repository variable `VPKG_REPO`), and the images it builds have that address
  in `/etc/vpkg.conf`. Installed systems keep the address, so it must stay: with a domain of one's own, Pages redirects
  the old one, which `fetch` follows. A site may have 1 GB (all packages: 250 MB, without Rust and Mesa). Set up once: Settings,
  Pages, Source: GitHub Actions; and Environments, `github-pages`, allow the tags `v*`.
- `tools/notices.sh` writes the third-party notices into the image, from the ports' packages, which got them from the sources.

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
- A program that dies of `Invalid opcode` where its file has good code may have hit a bug in QEMU without KVM (seen in 10.2.1):
  an 80-bit floating point store across the end of a page writes its second part to the next *physical* page, whosoever it is
  (`access_ptr` in `target/i386/tcg/access.c`: `size1 - len` wraps around). Real processors are fine. The crash line
  shows the code the kernel reads; wm starts another panel when it crashes. VEL OS's own QEMU (M52a) has this fixed.

### How M44 works

- **One kernel, two CPUs.** What depends on the CPU is behind the headers in `kernel/arch/<cpu>/arch/` (`cpu.h`, `trap.h`, `frame.h`,
  `pte.h`, `percpu.h`, `switch.h`, `fpu.h`, `smp.h`), which shared code includes as `"arch/x.h"`. Both offer the same functions:
  `irqchip_init`, `irq_msi_message`, `page_table_load`, `frame_call_handler`, `machine_off`. The rest of the kernel has a few
  `#ifdef __x86_64__` (32-bit programs, AES-NI, port I/O).
- **Page tables.** `vmm.c` keeps its x86 flags; `pte_leaf()` adds what ARM needs in software-defined and spare bits when an entry is
  written. ARM has two roots: the kernel's (TTBR1) is the same on every CPU, a program's (TTBR0) is all its address space holds. The
  hardware sets no accessed bit on these CPUs: the first touch faults and `vmm_user_touched()` sets it. A TLB entry is dropped on every
  CPU by one instruction, so there are no shootdown interrupts. New code pages are flushed out of the data cache (`code_sync`).
- **Interrupts.** GICv3, found through the MADT. PCI devices' MSIs go through the ITS as LPIs, or their lines are used when there is
  none. The generic timer fires once at each deadline, as the TSC deadline timer does on x86.
- **System calls** have the same numbers and structures as on x86_64 (`svc #0`, number in x8). Where Linux's ABI differs by CPU
  (`O_DIRECTORY`, `O_NOFOLLOW`, `struct epoll_event`, the signal frame, ptrace's registers) `core/syscall.h` follows it.
- **The screen.** The firmware of QEMU's `virt` draws through virtio-gpu itself and has no framebuffer to hand over, so the
  driver makes one (`make_framebuffer`), and the console starts then.
- **Ports** use the same recipes: `VELOS_ARCH` names the target, and `tools/port.sh` takes a source archive that the x86_64 build has
  already fetched. The llvm port builds only libc++, libc++abi and libunwind here.
- **The clock** is read with the firmware's `GetTime`; the serial console is where ACPI's SPCR table says.

## 10. Known shortcuts

Every `// shortcut:` comment in VEL OS's own code (`grep -rn "shortcut:" kernel user ports`, vendored code left out),
collected on 2026-12-24: 342 in all. Each says what is missing and when to fix it. The code is the
source of truth: when a shortcut is fixed or added, update this list in the same commit.

### CPU, interrupts and ACPI

| Where | Shortcut |
|---|---|
| `user/vcluster.c:14` | no search for machines on the network, the line is carried by hand; when mDNS answers for this machine |
| `kernel/arch/x86_64/kvm.c:8` | no VT-x: it could not be tried here; when it runs on Intel hardware |
| `kernel/arch/x86_64/kvm.c:9` | a guest's breakpoints don't stop it, and no task switches; when a guest needs them |
| `kernel/arch/x86_64/kvm.c:332` | taking one memory slot away maps all of them anew; when a guest's devices move their memory often |
| `kernel/arch/x86_64/kvm.c:1354` | the dirty log says every page was written; when a guest's screen updates too slowly |
| `kernel/drivers/mirror.c` | a write goes to one disk after the other, so it takes as long as both; a full copy after a power cut, whatever was written then (no map of what changed); an unreadable sector on the only full disk ends the copy; a disk that never answers holds it up |
| `kernel/arch/x86_64/apic.c:174` | xAPIC (MMIO) only; firmware that leaves x2APIC on needs the MSR interface |
| `kernel/arch/x86_64/apic.c:337` | IRQs are spread over CPUs round robin, not by load (no irqbalance); pin busy devices to CPUs if it matters |
| `kernel/arch/x86_64/idt.c:193` | a file's read or write into the user's buffer that faults outside any area can't fail back to the call (only explicit user copies have the exception table), so it gets a page of its own and the process is killed |
| `kernel/arch/x86_64/arch/trap.h:38` | handlers get no argument, so a driver with several devices looks them up by irq; add a void * when one needs it |
| `kernel/arch/x86_64/percpu.c:70` | without RDRAND this is the timestamp counter through splitmix64, which an attacker can guess; seed a real generator (RTC, interrupt timing) if that matters |
| `kernel/drivers/uacpi_port.c:189` | one ACPI interrupt (the SCI, an ISA IRQ) is all uACPI asks for on PCs; a table when there are more |
| `kernel/drivers/uacpi_port.c:209` | the IOAPIC uses ISA defaults (edge, active high) unless the MADT overrides the IRQ; the SCI is level/active low, and firmware (QEMU too) gives it an override |
| `kernel/drivers/uacpi_port.c:268` | GPE work should run on CPU 0 (firmware SMI bugs); the worker runs wherever it is scheduled |
| `kernel/drivers/uacpi_port.c:375` | only the first root bridge's _PRT, so only bus 0 (pci.c swizzles devices behind bridges onto it); a second host bridge needs its own, like pci.c's scan |
| `kernel/arch/x86_64/usermode.S:22` | no protection against an NMI or machine check right here, before swapgs. |

### Processes, scheduler and syscalls

| Where | Shortcut |
|---|---|
| `kernel/core/elf.c:133` | a program's file written in place (not renamed, as vpkg does) while it runs changes the pages it has not touched yet; ETXTBSY on opening it for writing if that bites |
| `kernel/core/process.c:640` | polls each tick; only kmain waits this way, for init |
| `kernel/core/process.c:1267` | threads count against no limit of their own (only PROCESS_MAX); add one if a program fork-bombs with threads |
| `kernel/core/process.c:1186` | tgkill reaches only the caller's own threads; add others' when a program needs it |
| `kernel/core/process.c:2812` | job control: orphaned process groups get no SIGHUP/SIGCONT, and tcsetpgrp sends no SIGTTOU to a background caller |
| `kernel/core/process.c:2830` | when a session leader exits, its terminal's foreground group gets SIGHUP but the leader's own group keeps running; Linux hangs it up too |
| `kernel/core/process.h:53` | a process's actions, fds, cwd and cred are only touched by its threads, which don't lock them against each other; give them a lock when programs share fds across threads heavily |
| `kernel/core/sched.c:130` | kmain and the APs' idle threads keep the stacks Limine gave them, with no guard page; move them onto stack_alloc() stacks if one of them ever overflows |
| `kernel/core/sched.c:135` | the pages of the most stacks ever in use at once are never given back; unmap free stacks from a thread if that matters |
| `kernel/core/spinlock.c:14` | LOCK_ANY locks taken in both orders (ABBA) aren't caught; give subsystem locks levels of their own when that bites |
| `kernel/core/syscall.c:1047` | SEEK_CUR read the offset before taking the lock; a read or write by another process sharing the file in between is lost from the result |
| `kernel/core/syscall.c:1144` | AF_UNIX has no abstract names (a leading NUL); a path in the VFS is needed |
| `kernel/core/syscall.c:985` | shared anonymous memory is allocated at once, up to 64 MiB a mapping, never PROT_NONE; demand-zero shared pages if a program maps big regions it barely touches |
| `kernel/core/syscall.h:661` | SysV shm: `shm_nattch` is always 0, attachments are not counted |
| `kernel/core/syscall.c:1432` | sendmsg and recvmsg take at most 64 iovecs (Linux: 1024) |
| `kernel/core/syscall.c:1488` | SCM_RIGHTS carries at most 16 files a message (Linux: 253) |
| `kernel/core/elf.h:30` | a static Linux program that doesn't say so (Go's) counts as one only under `/compat/linux` |
| `kernel/core/syscall.c:1992` | a seccomp filter is the whole process's, not the calling thread's; keep them by thread when a program wants its threads apart |
| `kernel/core/syscall.c:1999` | 32-bit programs can't install seccomp filters |
| `kernel/core/syscall.c:2331` | SECCOMP_RET_KILL_THREAD ends the whole process |
| `kernel/core/syscall.c:66` | a VEL OS program's directories opened before `pivot_root` don't work any more (a Linux one's do, downwards) |
| `kernel/core/linux.c:442` | a pid namespace can't hold another |
| `kernel/core/linux.c:1124` | root can't give up some of its capabilities (`capset`: EPERM) |
| `kernel/core/process.c:805` | `CLONE_FS` shares root and working directory, not the umask |
| `kernel/fs/procfs.c:122` | `/proc/self/fd` lists descriptors and their kind; they can't be opened or read as links |
| `kernel/fs/procfs.c:167` | `/proc/PID/fdinfo` is always empty |
| `kernel/core/sched.c:251` | users take turns on each cpu, with equal shares; add weights and run times when they should differ |
| `kernel/core/linux.c:125` | Linux programs' cpu time clocks show the time since boot (no accounting yet) |
| `kernel/core/linux.c:228` | writev to a datagram socket sends one datagram per buffer; sendmsg sends one |
| `kernel/core/linux.c:347` | FUTEX_LOCK_PI: the owner of a lock does not inherit the priority of who waits for it; when a program's real-time threads miss their time for it |
| `kernel/core/linux.c:547` | setresuid and setresgid do only what VEL OS's own calls can |
| `kernel/core/linux.c:685` | openat2's check and its open are two lookups, so another process may swap in a symlink between them |
| `kernel/core/linux.c:1426` | a robust mutex whose owner died stays locked |
| `kernel/core/linux.c:804` | a CLOCK_REALTIME timer set to a point in time doesn't move when the clock is set |
| `kernel/core/linux.c:874` | timer_create: no SIGEV_THREAD or SIGEV_THREAD_ID |
| `kernel/core/linux.c:1258` | no ITIMER_VIRTUAL or ITIMER_PROF (profilers want them) |
| `kernel/core/linux32.c:56` | a 32-bit program's old time calls wrap after 2038, as on Linux |
| `kernel/core/linux32.c:392` | set_thread_area: data segments only (an old DOS emulator or Wine's 16-bit part needs code) |
| `kernel/core/linux32.c:515` | System V semaphores and message queues are missing |
| `kernel/core/process.c:1877` | a 32-bit signal handler can't look at the x87 and SSE registers |
| `kernel/core/process.c:1967` | sigreturn leaves a 32-bit program's segment registers as the handler left them |

### Memory

| Where | Shortcut |
|---|---|
| `kernel/mm/heap.c:17` | one lock for the slabs and the big blocks, and slab pages never go back; per-cpu caches and freeing empty slabs if a profile or a long uptime shows the need |
| `kernel/core/profile.c:3` | the profiler samples only on timer interrupts (one-shot: slice ends and sleepers' deadlines), so idle CPUs are barely sampled and short paths between ticks can be missed |
| `kernel/mm/pmm.c:212` | reclaiming bootloader memory would also free ACPI tables that firmware put in boot services memory (UEFI says they don't go there); keep the ranges uACPI maps if a machine shows otherwise |
| `kernel/mm/pmm.c:206` | two cpus can both pass the check; the reserve absorbs that |
| `kernel/mm/vmm.c:509` | emptied page tables stay until the process exits |
| `kernel/mm/swap.c:20` | one swap device; a list with priorities when somebody has two |
| `kernel/mm/swap.c:196` | swap reads one page a fault; its neighbours too when a slow disk matters |
| `kernel/mm/swap.c:311` | a machine that does nothing but swap goes on slowly until swap is full |
| `kernel/mm/uspace.c:235` | a failing swap disk looks like no memory |
| `kernel/mm/vmm.c:599` | pages shared since a fork stay in memory |

### Storage and block layer

| Where | Shortcut |
|---|---|
| `kernel/drivers/ahci.c:266` | a 32-bit-only HBA panics if the pages land above 4 GiB; add a low-memory allocator then |
| `kernel/drivers/ahci.c:289` | the port stays in ports[] and its pages allocated |
| `kernel/drivers/ahci.c:326` | no BIOS/OS handoff (BOHC); firmware that keeps the HBA needs it on real hardware |
| `kernel/drivers/block.c:26` | pages are mostly empty with 512-byte sectors |
| `kernel/drivers/block.c:353` | a failed write keeps the entries dirty and is retried at the next flush forever; report it to the filesystem if a disk ever fails that way |
| `kernel/drivers/block.c:461` | no timeout; a device that never answers hangs its caller (make test's timeout catches it) |
| `kernel/drivers/block.c:545` | the backup header at the end of the disk is never read |
| `kernel/drivers/nvme.c:297` | stays in ctrls[] with its pages and irq; the controller is left idle |
| `kernel/drivers/nvme.c:313` | any queue pages already allocated stay allocated |
| `kernel/drivers/usb_storage.c:14` | no reset recovery; a stalled endpoint ends the device's use until reboot |
| `kernel/drivers/usb_storage.c:136` | names stop making sense past usb9 |
| `kernel/drivers/usb_storage.c:144` | endpoints already configured stay configured |
| `kernel/drivers/virtio_blk.c:149` | the pages and irq stay allocated |
| `kernel/lib/aes.h:8` | AES without AES-NI uses table lookups, which leak through cache timing: only for local disks |

### USB, input and terminals

| Where | Shortcut |
|---|---|
| `kernel/arch/x86_64/keyboard.c:66` | arrows, alt etc. ignored; handle when the shell needs them |
| `kernel/drivers/pty.c:62` | a pty's echo that doesn't fit the master's output ring is dropped |
| `kernel/drivers/pty.c:121` | what the master writes that doesn't fit the slave's input ring is dropped |
| `kernel/drivers/tty.c:200` | VMIN above 1 is taken as 1 and VTIME is only a timeout for the first byte (VMIN 0); count bytes and the time between them if a program needs it |
| `kernel/drivers/usb_hid.c:16` | no key repeat here (wm repeats keys for its clients), no caps lock or keypad; add them when the shell needs them |
| `kernel/drivers/usb_hid.c:148` | scaled to screen pixels: Linux says the range by ioctl, which we lack |
| `kernel/drivers/usb_hid.c:159` | devices with report IDs (several reports) are refused; parse them when one needs it |
| `kernel/drivers/xhci.c:573` | an unclaimed device keeps its slot and pages |
| `kernel/drivers/xhci.c:577` | the slot stays enabled, with its rings and contexts |
| `kernel/drivers/xhci.c:582` | the class driver isn't told (a disk stays in the block device list, failing every request; the structs it holds are kept); tell the drivers when one needs it |
| `kernel/drivers/xhci.c:891` | our pages may be above 4 GiB |
| `kernel/drivers/xhci.c:958` | stays in ctrls[] (the irq handler may still look at it), halted, with its pages |
| `kernel/drivers/xhci.c:987` | pages already allocated stay allocated |
| `kernel/drivers/usb_net.c:15` | USB Ethernet is CDC-ECM only: no RNDIS (phone tethering), no NCM |

### PCI, timers, display, sound and network cards

| Where | Shortcut |
|---|---|
| `kernel/drivers/watchdog.c:10` | sees a dead kernel, not a dead service (vsvc restarts those) |
| `kernel/drivers/console.c:149` | flanterm doesn't say which rows it drew |
| `kernel/drivers/e1000e.c:234` | the pages and the struct stay allocated |
| `kernel/drivers/hda.c:19` | no jack sensing, widget power states or Intel's TCSEL/snoop quirks; the M29 laptops (the comment in the code ends here) |
| `kernel/drivers/hda.c:166` | an entry marking a range of nodes is taken as the single node it names |
| `kernel/drivers/hda.c:298` | stays claimed if the probe fails |
| `kernel/drivers/pci.c:108` | scans only from the first bus of each segment, so a second host bridge's root bus is missed; fine on QEMU and PCs with one |
| `kernel/drivers/pci.c:160` | no legacy port 0xCF8 access; every PCIe machine (and QEMU q35) has an MCFG |
| `kernel/drivers/pci.c:311` | a line shared by two devices would need a list of handlers per irq; refused |
| `kernel/drivers/pci.c:343` | the irq stays allocated; nothing gives irqs back yet |
| `kernel/drivers/rtc.c:33` | the CMOS clock itself isn't written, so the next boot starts from its old time again; write it back when machines without network time need it |
| `kernel/arch/x86_64/timer.c:55` | without an HPET the clock stays at tick resolution; calibrate against the PIT when a machine needs it |
| `kernel/arch/x86_64/timer.c:67` | a 32-bit HPET counter wraps after ~40 s at QEMU's 100 MHz, far longer than this loop |
| `kernel/arch/x86_64/timer.c:86` | a TSC that is not invariant changes speed with CPU power states, and TSCs are assumed in sync across CPUs; both hold on QEMU and modern PCs |
| `kernel/arch/x86_64/timer.c:107` | one-shot (tickless) needs the TSC clock (an HPET); without one every cpu ticks and sleeps round up to a tick |
| `kernel/drivers/virtio_gpu.c:341` | the page and irq stay allocated |
| `kernel/drivers/virtio_net.c:100` | assumes the device finishes sends in order (QEMU does, at once), so a slot is free once fewer than QSIZE are outstanding; track free descriptors if a device reorders |
| `kernel/drivers/virtio_net.c:155` | the pages, the struct and the irq stay allocated |
| `kernel/drivers/virtio_snd.c:141` | the pages and irq stay allocated, and a second card can't bind |

### Filesystems and files

| Where | Shortcut |
|---|---|
| `kernel/fs/ext2.c:194` | the journal holds one transaction at a time, checkpointed at once with the filesystem locked: three waits for the disk; let it hold several if those pauses show |
| `kernel/fs/tmpfs.c:39` | one lock for every tmpfs, held while copying to or from the caller: a write from a mapping of a not-yet-touched tmpfs file would wait for itself. Copy through a kernel buffer when a program does that |
| `kernel/fs/ext2.c:434` | bookkeeping writes (counts, bitmap bits) only log an I/O error; a fsck fixes what is left. Propagate them if disks start failing for real |
| `kernel/fs/ext2.c:2119` | devices and fifos are listed but can't be opened; add them when a program needs one |
| `kernel/fs/ext2.c:2139` | walks from the start for every entry, so listing is quadratic; fine for small directories, keep a position in the open file if big ones show up |
| `kernel/fs/ext2.c:2876` | leaks the half-made fs; only a broken disk gets here |
| `kernel/fs/ext2.c:1151` | ext4: writing into a preallocated (unwritten) extent zeroes all of it (up to 128 MiB) instead of splitting it |
| `kernel/fs/ext2.c:1198` | ext4: a block taken for an extent that then fails to insert stays taken; a fsck frees it |
| `kernel/fs/exfat.c:1001` | exFAT: the allocation bitmap must be one run of clusters (mkfs.exfat and Windows make it so) |
| `kernel/core/kernel.c:329` | every partition of the other disks is mounted at boot on /media, owned by root; M53c's devices daemon mounts them for the console's user |
| `kernel/fs/fat.c:389` | no times for stat |
| `kernel/fs/fat.c:576` | "." and ".." in subdirectories are not followed (they would need the parent's entry, not just its cluster); paths from the VFS don't need them yet |
| `kernel/fs/fat.c:796` | long entries already written stay behind without their short entry; a reader ignores them and fsck.fat removes them. Only a full or failing disk gets here |
| `kernel/fs/fat.c:887` | a rename over an existing name keeps that name's upper and lower case, and `flock` of the file does not follow it |
| `kernel/fs/file.c:391` | devices ignore the access mode (a read-only /dev/null can be written) |
| `kernel/fs/file.c:446` | stops at a NUL byte in the data; fine for text |
| `kernel/fs/epoll.c:46` | one lock for every epoll and entry; a lock per epoll when many CPUs serve connections and wait for it |
| `kernel/net/net.c:352` | a port in TIME_WAIT is reused for IPv4 only |
| `kernel/net/net.c:145` | a fixed address through /proc/net/config is IPv4 only |
| `kernel/net/nat.h:10` | NAT has no fragments and passes no ICMP errors on |
| `kernel/mm/swap.c:44` | what is in the compressed pool stays until somebody wants it, so once it is full new pages go to the disk though older ones lie idle |
| `kernel/core/kcov.c:11` | coverage of one thread at a time |
| `kernel/fs/pcache.c:28` | one spinlock for finding a cached page of any file (one mutex for everything else, not held while a page is read in); give each vnode its own if it shows in a measurement |
| `kernel/fs/pcache.c:203` | a page truncated away stays in the mappings that have it, no longer the file's; Linux would SIGBUS on access |
| `kernel/fs/procfs.c:246` | a process that comes or goes between two calls shifts the rest of the list by one (an entry skipped or seen twice); keep the last pid in the open file if ps minds |
| `kernel/fs/procfs.c:389` | a /proc file is cut off at 4 KiB; only a very long mount list gets there |
| `kernel/fs/rlock.c:25` | record locks: one list and one lock for every file, searched in full; a table per file if many files are locked |
| `kernel/fs/rlock.c:115` | record locks: no deadlock detection (EDEADLK); two processes waiting for each other wait until a signal |
| `kernel/fs/sysvshm.c:29` | SysV shm: a fixed table of 128 segments and one lock |
| `kernel/fs/vfs.c:468` | a directory we may not search reads as missing (ENOENT, not EACCES); return the error if a program needs it |
| `kernel/fs/vfs.h:151` | ".." after a symlink goes back past the link's name, not to the target's parent (Linux's "logical" path, as cd does in a shell) |

### Networking

| Where | Shortcut |
|---|---|
| `kernel/net/firewall.c:32` | connections are remembered in a table by hash with no chains: two busy ones in the same place push each other out |
| `kernel/net/net.c:428` | link state is not watched; a card is assumed plugged in |
| `kernel/net/unix.c:321` | AF_UNIX: no autobind (an abstract name) at listen; bind first |
| `kernel/net/unix.c:400` | a full backlog refuses at once instead of waiting for room |

### User space, mlibc and ports

| Where | Shortcut |
|---|---|
| `user/vinstall.c:511` | a repair keeps the packages the installing system lacks, but does not mend them; when a repair may use the network |
| `user/vinstall.c:651` | hard links become separate files |
| `user/vinstall.c:981` | the room packages take is guessed as four times their download; put the size into the index if the guess refuses a disk that would do |
| `user/crashd.c:14` | one crash at a time: two at once may mix their frames |
| `ports/llvm/include/nl_types.h:2` | there are no catalogs, catopen always fails; drop this once mlibc has them |
| `user/mlibc/sysdeps.cpp:781` | AT_SYMLINK_NOFOLLOW is ignored by fchownat, so a symlink's target changes owner (there is no lchown); add one when a program needs it |
| `user/mlibc/sysdeps.cpp:296` | the block cache writes back, and the kernel can only flush all of it; per-file sync if that's slow |
| `user/mlibc/sysdeps.cpp:740` | AT_EACCESS is ignored (the real ids are checked) |
| `user/mlibc/sysdeps.cpp:992` | AT_SYMLINK_FOLLOW is ignored: a hard link to a symlink links the symlink |
| `user/mlibc/sysdeps.cpp:848` | no resource accounting; wait4 callers get the struct unchanged |
| `user/mlibc/sysdeps.cpp:881` | sigpending reports no signal pending (the kernel has no call for it); add a SYS_SIGPENDING when a program depends on the answer |
| `user/mlibc/sysdeps.cpp:186` | the *at calls use the path a directory was opened by (SYS_FDPATH): one renamed while open leaves the old path; real kernel *at calls if a program depends on that |
| `user/mlibc/sysdeps.cpp:905` | getloadavg reads 0 (the kernel keeps no load average); cmake and `make -l` only pace jobs with it |
| `user/mlibc/sysdeps.cpp:933` | sigaltstack is remembered and reported, but handlers run on the normal stack (M30c makes the kernel switch to it) |
| `kernel/arch/x86_64/percpu.c:37` | M46a: no KPTI, retpolines, IBRS or STIBP; the kernel trusts that whoever shares the cpu is the machine's owner |
| `user/pdf.h:3` | M43: printed text is ASCII in Courier (other characters print as `?`) and pictures go uncompressed |
| `kernel/fs/inotify.c:17` | inotify: no IN_DELETE_SELF, IN_MOVE_SELF or IN_UNMOUNT; truncates and writes through a mapping are not reported; a watch follows its path, not the file |
| `user/vsvc.c:553` | M53b: a service file edited in place keeps its old settings until vsvc restarts |
| `user/backup.c:8` | M53d: restore is a command, not the file manager's; no setup window for the disk and the timer |
| `user/init.c` | M55a: soundd mixes every session, those in the background too; Restart in the vel menu does not wait for other users' sessions |
| `user/seat.h` | M55a: a user's services belong to their first session and stop with it, even if another one goes on |
| `user/keyringd.c` | M53c: keys are in ordinary memory and could reach the swap partition (M65: `mlock`) |
| `user/ipp.h:5` | M43: printing is plain HTTP (no `ipps://`), and the document is always a PDF |
| `user/mdns.h:3` | M43: printers are looked for over IPv4 on the default card, and nothing of this machine is announced |
| `user/term.c` (`spoken`) | M64: the reader is quiet while a program has the whole terminal |
| `ports/qt/velos/velos.cpp` | M64: Qt's roles are said in English |
| `user/sudo.c:9` | M46b: sudo's five minutes are keyed by the session id, which a later boot may hand out again (the uptime clock makes a stale stamp unlikely to pass) |
| `user/auth.h:136` | M46b: `/etc/sudoers` understands only `ALL`; a line that names commands is ignored |
| `user/vui/vui.c:39` | fixed tables of 16 timers and 8 watched descriptors; `vui_timer` and `vui_watch_fd` fail when full |
| `user/vui/vui.c:262` | a failed allocation aborts: a toolkit that can't allocate can't draw |
| `user/layout.h:7` | caps lock changes only a-z (and ASCII-looking letters), AltGr has a few symbols per layout, the Russian layout has none; add more when someone needs them |
| `user/vui/vui.c:334` | M39a: libvui's text has no kerning across font changes, a line's direction from its first strong character, a layout cache keyed on the text (64 lines), and a caret in right-to-left text where the logical prefix ends; no emoji font |
| `user/linux.c:6` | Linux programs: no pointer lock (3D games), no drag and drop between programs, no pointer pictures of their own |
| `user/linux.c:1129` | full screen is maximized, under the panel |
| `user/linux.c:1957` | the screen reader can't read Linux programs (no AT-SPI bus) |
| `user/xwm.h:411` | X11 text above 64 KiB is not copied |
| `user/pulsed.c:10` | Linux programs' sound is about 100 ms late |
| `user/pulsed.c:12` | no recording, no stored samples, no notices of volume changes |
| `user/wm.c:36` | M39a: wm's title bars draw Noto Sans and DejaVu Sans with stb_truetype alone, so a title in a script it lacks shows boxes; move them to libvui's text engine when that matters |
| `ports/qt/velos/velos.cpp:5` | M41: Qt windows have no drag and drop, cursor shapes or HiDPI scale, popups open where wm puts them (at the pointer), and global positions are window-local (wm does not tell a window where it is) |
| `user/ime.c:7` | M39b: the pinyin table is a small hand-written one of common syllables and words, nine candidates with no paging, not clickable; a full open table (libpinyin's, Unihan's readings) when someone types Chinese daily |
| `user/vui/vui.c:3214` | M39b: Edit's own text area does not draw the input method's pre-edit text, only what is committed |
| `kernel/drivers/virtio_gpu.c:21` | only modes no bigger than the boot one (the console and fb0 are bound to the boot framebuffer's memory); a bigger one needs a new framebuffer and a console that can move |
| `user/wm.c:989` | what failed halfway stays open (a window's pipes); wm opens few windows, and they are the user's own |
| `user/passwd.c:5` | passwd takes no lock on `/etc/shadow` and `/etc/passwd`: two runs at once can lose one change. Add a lock file if several users change passwords at once |
| `user/wm.c:52` | M37e: the pointer stays at 100 %, and SDL programs draw at 100 % in a window of the same size. Scale them when someone uses 200 % daily |
| `kernel/fs/file.c:409` | M37f: fchmod, fchown and futimens act on the path a file was opened by, so a file renamed while open is not found (or another file is changed). An inode-based setattr when a program relies on it |
| `user/logs.c:4` | M37f: Logs reads the last 2000 lines of a log whole each time and does not follow it as it grows (Reload). Follow the file when someone watches a service's log live |
| `user/diskuse.c:4` | M37f: Disk usage counts each file once per link it is found by (hard links twice) and draws text bars. Track inodes seen when hard links matter |
| `user/files.c:16` | M37f: thumbnails are made while the grid is drawn, one child at a time, and kept while the file stays the same. A cache in ~/.cache and a background queue when folders of photos get big |
| `user/vui/vui.c:2596` | #36: the suggestions under a typed path read its folder at every key. Keep the names while the folder stays the same when a folder on a slow disk or with very many files is felt |
| `user/term.c:12` | M37f: an ended terminal tab stays in the row, and find searches the raw output (escape sequences included) without highlighting. A tab remove call in libvui and a real scrollback |
| `user/edit.c:238` | Swift in the Editor: block comments don't nest, and only the first line of a `"""` text has a string's colour; carry more than a bool from line to line |
| `user/term.c:293` | a Ctrl click finds no file whose name has characters outside ASCII; take them from `t->wide` |
| `user/edit.c:7` | M37d: the Editor keeps each file in one buffer and keeps undo as whole copies (64 steps). A gap buffer when files get big |
| `user/search.c:92` | the indexes are read from the disk (or its cache) for every search; keep them in memory when that is slow |
| `user/settings.c:6` | M37d: a section's rows are rebuilt on every change of section or search |
| `user/settings.c:645` | the output device row lists the one card the kernel drives; list them when soundd has more |
| `user/vsvc.c:268` | a day is 86400 s, so a service's at= time drifts by an hour across a DST change |
| `user/vsvc.c:700` | vsvc wakes every half second instead of on SIGCHLD; a dead service is noticed up to 0.5 s late |
| `user/thumb.c:103` | nearest-neighbour scaling; a box filter looks better for thumbnails shown big |
| `tools/pack.sh:16` | ports' `#!/bin/sh` and `#!/bin/bash` scripts run under dash; bashisms in them still fail |
| `user/test.c:2535` | M37a: no reference images: `make test` checks the widgets by counting the theme's colours on screen, which misses a wrong shape. Add PNG references when a renderer change needs them |
| `user/term.c:49` | the terminal keeps Flanterm's 8x16 bitmap font instead of UI.md's monospace one on 20 px lines; and a resize starts a new Flanterm screen and plays the last 64 KiB into it |
| `user/vui/vui.c:1680` | the clipboard is a file with no change notification, which anyone who can read the user's files sees; wm should hold it if that matters |
| `kernel/drivers/virtio_gpu.c:301` | the panic flush runs without locks; a command the stopped cpu left half done may make it fail, and the panic text then stays only on the serial port |

### Added since the tables above were made

| Where | Shortcut |
|---|---|
| `boot/vboot.c:14` | any error reading or writing the ESP is ignored: Limine starts regardless, so a bug here cannot stop the machine booting. |
| `kernel/arch/aarch64/arch/cpu.h:52` | no PAN, so a stray kernel pointer into user memory is not caught as SMAP does; set PSTATE.PAN outside these two on cpus that have it (ARMv8.1) |
| `kernel/arch/aarch64/arch/pte.h:14` | a writable page counts as written, so msync writes more than it must |
| `kernel/arch/aarch64/irq.c:18` | GICv3 only (QEMU's gic-version=3, servers since 2015); a Raspberry Pi 4's GICv2 needs its own few functions |
| `kernel/arch/aarch64/irq.c:83` | every message goes to the first cpu; a collection per cpu (and LPI tables for each) spreads them |
| `kernel/arch/aarch64/irq.c:136` | an ITS without two-level tables needs a big table in one piece |
| `kernel/arch/aarch64/irq.c:173` | the PCI requester's number is taken for the ITS's device number, as on every machine whose IORT maps them 1:1 |
| `kernel/arch/aarch64/irq.c:288` | the first one only |
| `kernel/arch/aarch64/percpu.c:21` | no ASIDs, so every switch of address space empties the TLB of the user's entries; number them when it shows |
| `kernel/arch/aarch64/percpu.c:69` | without RNDR this is the counter through splitmix64, which an attacker can guess; take the firmware's random numbers (EFI_RNG_PROTOCOL) or virtio-rng's when such a machine matters |
| `kernel/arch/aarch64/rtc.c:5` | the firmware's clock is taken as UTC, and there is none without UEFI |
| `kernel/arch/aarch64/smp.c:78` | an ordinary interrupt, so a cpu stuck with them off goes on; the GIC's pseudo-NMIs reach those too |
| `kernel/arch/aarch64/smp.c:109` | device interrupts stay on the first cpu (irq.c) |
| `kernel/arch/x86_64/kvm.c:736` | a page that isn't there loses it |
| `kernel/arch/x86_64/kvm.c:946` | NMIs aren't held back until its IRET; when a guest gets many |
| `kernel/arch/x86_64/kvm.c:1015` | pages a fork made copy-on-write part from the guest's; when a VM's program forks |
| `kernel/arch/x86_64/kvm.c:1301` | also the other slots; only this one's entries when a guest's devices move their memory often |
| `kernel/core/kprintf.c:199` | a counted loop, about a second per 300 million turns on a 3 GHz cpu; the timer is off in a panic |
| `kernel/core/process.c:332` | linux.c knows x86_64's system call numbers only |
| `kernel/core/process.c:1322` | a tracer isn't given a thread's exit status, only the process's; its waitpid for it says ECHILD |
| `kernel/core/process.c:1371` | signals carry nothing with them, so this is the last child that ended; one SIGCHLD may stand for several anyway |
| `kernel/core/process.c:2094` | only the calls SA_RESTART covers; a sleep or poll of an attached program ends early with EINTR |
| `kernel/core/process.c:2451` | whole register sets only (Linux copies part of one) |
| `kernel/core/process.c:2508` | no debug registers, so no hardware watchpoints |
| `kernel/core/process.c:2650` | a job control stop of a traced program is the tracer's alone: no one else is told, and resuming the program ends it (Linux keeps the group stopped; PTRACE_LISTEN is missing for the same reason) |
| `kernel/core/syscall.c:1317` | AF_UNIX sockets take and ignore options |
| `kernel/drivers/mirror.c:175` | one after the other, so a write takes as long as both; at the same time when that is too slow |
| `kernel/drivers/mirror.c:260` | one unreadable sector ends the copy; skip it when a disk like that has to be saved |
| `kernel/fs/epoll.c:293` | no epoll inside epoll |
| `kernel/fs/epoll.c:439` | a full counter never blocks the writer |
| `kernel/fs/pcache.h:26` | a file renamed since shows its old path; names in the filesystem if that misleads someone |
| `kernel/fs/vfs.c:109` | for the moment until a busy one is back in the table, paths under it lead to the directory it covers |
| `kernel/fs/vfs.c:135` | m.path stays allocated: a mount made at boot has a constant there |
| `kernel/lib/aes.c:207` | aarch64's AES instructions are not used yet |
| `kernel/mm/uspace.c:20` | the areas are a list, walked by every page fault; make it a tree if a program with thousands of them is slow |
| `kernel/mm/uspace.c:714` | future areas are not counted against the limit; when users share a machine that swaps |
| `ports/netsurf/velos.patch:241` | all of the text or nothing; part of it, if the address bar ever selects one |
| `ports/netsurf/velos.patch:513` | more windows open, but get no tab until others close |
| `ports/qt/velos/velos.cpp:83` | the roles are in English; a catalogue in the Qt programs when one of ours is written with Qt |
| `ports/toybox/compat/sys/syscall.h:1` | toybox makes two system calls by number (renameat2, copy_file_range); VEL OS has neither, so both fail with ENOSYS and toybox takes its portable path |
| `tools/aarch64-test.sh:7` | not the groups that need ports this image lacks (Qt, NetSurf, clang, Python...) or make test's network |
| `tools/iso.sh:39` | the ISO itself starts only with Secure Boot off |
| `user/bwrap.c:4` | the program sees every file the user can read, not just the ones named here, and a seccomp filter is left out; give it a root of its own when bind mounts exist |
| `user/disks.c:5` | no exFAT (VEL OS has no mkfs for it) and no shrinking, as vpart |
| `user/diskuse.c:94` | a text bar, 20 steps |
| `user/doctext.c:5` | no PDF (its text needs a PDF library), the first 256 KiB of different words, and files of up to 16 MiB |
| `user/efiboot.h:103` | Boot0000 to Boot00FF; firmware counts up from 0 |
| `user/indexd.c:5` | all of it is kept in memory and written again at a change, 64 MiB of words at most; a database when homes get bigger |
| `user/init.c:109` | soundd mixes every session, those in the background too |
| `user/init.c:309` | Restart in the vel menu does not wait for other users' sessions; the greeter's does ask |
| `user/linux.c:890` | the scale stays that of the login: windows already open are laid out by it |
| `user/linux.c:1212` | the box around everything added; holes are not kept |
| `user/linux.c:1294` | a subsurface's changes show at once, not with its parent's next commit |
| `user/linux.c:1537` | an open popup changes its size, not its place |
| `user/mlibc/sysdeps.cpp:892` | checked and dropped, the kernel keeps one name per process; give SYS_THREAD a name when a debugger wants it |
| `user/mlibc/sysdeps.cpp:978` | madvise is only a hint and DONTNEED/FREE do not give the pages back |
| `user/mlibc/sysdeps.cpp:1000` | only the kernel's four limits count (descriptors, processes, address space, locked memory); others are accepted and ignored |
| `user/mlibc/sysdeps.cpp:1032` | the signal mask argument is ignored (a signal still ends the wait with EINTR) |
| `user/mlibc/sysdeps.cpp:1133` | the signal mask is ignored (not applied during the wait), no exceptional conditions |
| `user/pdf.h:85` | at most 512 pages |
| `user/png.h:2` | the image data is a zlib stream of stored (uncompressed) blocks, so a file is as big as the raw pixels (3 bytes each); compress it (zlib is a port) when the files matter. |
| `user/pulsed.c:649` | a chunk half sent to soundd makes this fail; the program asks again or keeps the old rate |
| `user/rdp.h:6` | lossless bitmaps, no RemoteFX or H.264: fine on a local network, slow for moving pictures over a thin line; one monitor; 32-bit colour only |
| `user/rfb.h:5` | the clipboard is Latin-1, RFB's own; other characters become '?' (the Extended Clipboard encoding has UTF-8) |
| `user/seat.h:75` | they belong to the user's first session and stop with it, even if another one goes on |
| `user/sound.h:13` | in /tmp, there is no /run; anyone can race to bind it before soundd starts |
| `user/soundd.c:58` | linear, not a filtered resampler (aliasing when going down is not removed); stereo only |
| `user/term.c:69` | quiet while a program has the whole screen (vim, less); reading the line the cursor is on when somebody needs it |
| `user/test.c:8197` | 8 bytes sent at once come at once |
| `user/trash.h:2` | no copy), a name that is taken gets .1, .2 ... after it. Where it came from is remembered in ~/.trash/.index (a line "name<TAB>original path" each), so trash_restore can put it back. |
| `user/trash.h:48` | a name with a newline in it breaks its line; it is then just not restorable |
| `user/velimg.c:537` | an edge is drawn or not, for smooth ones when vui_picture exists |
| `user/velrt/object.c:20` | destroy releases fields recursively, so freeing a very long linked list can overflow the C stack; queue objects to free in a loop if that shows up |
| `user/velrt/velrt.h:42` | refcounts are not atomic; make them atomic when velOS user programs get threads |
| `user/velrun.c:8` | a file dropped on such an app, and one a dialog's file refers to, stay closed; and an app can't replace a picked file by renaming a new one over it. No microphone or camera permission: sound is there for every app, when a driver for a camera comes |
| `user/vinstall.c:6` | UEFI machines only |
| `user/vncd.c:8` | one viewer per session (a second connection takes it over); a session belongs to the protocol it began with |
| `user/vncd.c:338` | Restart and Shut down in the vel menu only log out here; others may be using the machine |
| `user/vpart.c:256` | no shrinking and no moving: both can lose files; make a new partition and copy instead |
| `user/vui/vui.c:166` | Czech's rule and English's are built in; read Plural-Forms when a language needs another |
| `user/vui/vui.c:3180` | the blocked window is not raised over the dialog; it just does nothing |
| `user/vui/vui.c:3441` | separate from the text clipboard (copying one doesn't clear the other), at most 16 Mpixels |
| `user/vui/vui.c:3494` | nothing clears the others, no limit on size, and the text and image calls above keep their own files |
| `user/vui/vui.c:3703` | not freed (a few bytes per question) |
| `user/vui/vui.c:3800` | not freed (a few bytes per print) |
| `user/vui/vui.c:3864` | the first 512 entries |
| `user/vui/vui.c:4029` | the state is not freed when the dialog closes (a few hundred bytes), and it is not modal: the window it was opened from still takes input |
| `user/vui/vui.c:4505` | strings only (a file's path, some text), at most 4 KiB, and anyone who can read the user's files sees it |
| `user/vui/vui.c:4748` | the whole window is laid out and drawn again, not just the area |
| `user/vui/vui.c:4773` | one line |
| `user/vui/vui.c:5025` | the item is not freed, and only the first 32 go to the panel M37b: the items also go to wm, which shows them in the panel while the window has the keys |
| `user/vui/vui.h:247` | the blocked windows are not raised over the dialog. |
| `tools/base.sh:4` | a new service file in `/etc/vsvc` reaches new installations only; when a release needs one, vpkg must add files there that were never there before |
| `user/vpkg.c:518` | the free space a package needs is counted as if none of the files it replaces made room |
| `user/vupdate.c:25` | a kernel that dies before init runs is not counted, so only the Limine menu rescues that one; the ESP's files are replaced one by one, so a power cut between two of them can leave kernel.old without a matching kernel, which the old one still boots from. |
| `user/wm.c:375` | a title with Hebrew in it is drawn backwards as a whole, Latin words and numbers too (libvui has FriBidi) |
| `user/vui/picture.h:61` | nearest neighbour |
| `user/wm.c:2259` | a second screenshot in the same second replaces the first, and nothing says it was taken |
| `user/pulsed.c:11` | GStreamer's pulsesink refuses servers before protocol 22 and plays through ALSA instead (gstreamer1.0-alsa, libasound2-plugins); speak 22 if more do |
| `kernel/core/process.c:2300` | empty for a 32-bit program; when a debugger should follow one, read 4-byte words |
| `kernel/fs/procfs.c:101` | a thread's directory is its process's; when ps should list threads, give it the thread's own state and time |
| `kernel/core/coredump.c:62` | only its registers, and the process's other threads run on meanwhile; stop them first and write a note for each when a crash is hard to understand without them |
| `kernel/fs/procfs.c:313` | page faults, times of children, the start time and the memory's size are 0; count them when a program asks |
| `ports/swift/include/ifaddrs.h:4` | no list of addresses, so Foundation's Host has none; write it when the kernel answers SIOCGIFCONF |
| `user/mlibc/thread.cpp:72` | a thread knows only its own name (another's: ENOENT), and the kernel none; keep it in the kernel when a tool shows threads |
| `user/swift/VelUI/Sources/VelUI/VelUI.swift:69` | kept until the window closes, also those of widgets and timers that are gone; tie them to theirs for a window that makes widgets all day |
| `kernel/core/sched.c:234` | each cpu weighs what waits there; busy threads still move between cpus by steal |
| `kernel/drivers/virtio_gpu3d.c:19` | no fences and no blob resources, upgrade when a program is held up by the round trips |
| `kernel/drivers/virtio_gpu3d.c:20` | the pictures go through the program's memory to wm (user/wm.c composes on the cpu), upgrade with a compositor on the GPU |
| `kernel/fs/overlay.c:15` | held while a file is copied up |
| `kernel/fs/overlay.c:82` | a file copied up gets another number, as Linux's overlayfs did at first |
| `kernel/fs/overlay.c:239` | extended attributes stay below; copy them when an image comes with some |
| `kernel/net/socket.c:320` | its 127.0.0.1 is its address too, so other containers reach what listens there |
| `user/mlibc/sysdeps.cpp:230` | a link has no mode, owner or times that can be set |
| `user/vrun.c:20` | no logins at registries, no "exec" into a running container |
| `user/vrun.c:856` | names would be the image's /etc/passwd's |
| `aarch64.mk:8` | not all of them: no compiler, perl, databases or media programs yet; when somebody misses one there |
| `kernel/core/linux.c:917` | who sent it isn't kept |
| `kernel/core/linux.c:972` | no P_PIDFD, and no waiting for stops alone |
| `kernel/core/linux.c:1076` | everything is said to be in memory; it is advice, and what is in the page cache is nobody's business |
| `kernel/fs/epoll.c:19` | more data for a pipe that was never read since the last event is no new event, as it is on Linux |
| `kernel/fs/fuse.c:14` | so an error of the last flush is lost, and one of open comes from the first read or write |
| `kernel/fs/fuse.c:419` | no devices, sockets and pipes there |
| `user/notices.h:297` | two desktops of one person (one over the network) keep a list each, and the file is the last one's to write |
| `user/events.h:162` | a yearly rule by weekday without a month, by week number or by day of the year repeats in the month it starts in |
| `user/events.h:208` | an event in a time zone its file doesn't describe is shown as if it were in the person's own |
| `ports/chromium/recipe:5` | x86_64 only; Debian has it for ARM too, to be taken when the Linux layer has been tried with it there |
| `ports/llvm/recipe:31` | for aarch64 (M44) only the C++ libraries, no compiler there yet; when the system is to build itself on it |
| `user/dockervm.c:8` | containers' file changes from VEL OS's side cause no inotify events in them, and chown in a shared folder does nothing |
| `user/dockervm.c:441` | locks hold between the containers (Linux keeps those itself), not against VEL OS's programs |
| `user/dockervm.c:792` | published on IPv6 addresses only stays closed |
| `user/nfsd.c:7` | no locks between machines (NLM; mount with nolock), one request at a time in each folder, no NFS 4 |
| `user/nfsd.c:194` | all of them; an index by directory if renames get slow with many files |
| `user/nfsd.c:644` | no pipes, sockets and devices from a client |
| `user/smbd.c:7` | no encryption (SMB 3) and no caching by clients (oplocks, leases); share modes, change notices, alternate streams and ACLs are not there; names match regardless of case in ASCII only |
| `user/smbd.c:1006` | without the length it should be |
| `user/sshfs.c:7` | a lost connection is not made again; unmount and mount to do so |
| `user/vstore.c:12` | all names and sizes are in memory (about 200 bytes a file and 100 a MiB); what a program has written is on two machines when it closes the file or calls fsync, and others see it when they open it 0.1 s later; no locks between machines, no S3 access |
| `user/vstore.c:2151` | this machine's disk, as if all were like it |
| `kernel/arch/x86_64/kvm.c:342` | no PSE-36 |

## 11. Suggested additions

Proposals from a review of this document and the shortcuts in §10 (2026-12-05). None is decided yet:
when one is taken up, move it into the roadmap (§5) and delete it here. The page cache, high-resolution
timers, symlinks, hashed passwords, `/proc`, kernel hardening and checks and the network and time
fixes moved into M26; filesystem recovery and getting laptops online into M29; packages (`vpkg`) into M25; USB hubs into M19,
where they are done. The roadmap now has a status column.

### Known bugs

- (none known.) The use-after-free in `fd_get` is fixed (M30a, below).

### Notes for milestones to come

- **Chromium (M34b, M34c).** The milestones are in §5; these are the technical notes. Most of the
  work is in the kernel and mlibc, and M26b (threads, futexes, high-resolution timers), M26c
  (shared and writable file mappings, symlinks), M26e (AF_UNIX with `SCM_RIGHTS`, which Mojo IPC
  runs on) and M26f (`/proc/self`) are prerequisites. The syscall list is M30b. "Other files count
  as ready" in `poll` makes Chromium's message loop spin, hence real readiness and `epoll`.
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

  Done when, in order (the plan after this paragraph refines it): `headless_shell --dump-dom http://example.com` prints the page's
  HTML (threads, IPC, network and V8 work, no graphics); content_shell shows a page in a wm window
  and links can be clicked; then the full `chrome` binary. If the goal is just a browser, NetSurf
  (C, framebuffer frontend, no JS engine) or WPE WebKit are far smaller ports.

  **Plan, in the order that finds problems cheapest** (the rows are M34b-0 to M34c-2):
  1. *Gate before work.* Chromium is a platform bring-up, not a port: about 30 GB of source and 100 GB
     of build tree, hours per full build on a 12-thread machine (16 GB RAM or more at the link; build
     with `is_debug=false symbol_level=0`), and then a 4-weekly major release with weekly security
     fixes to follow. The upkeep is the real cost, so decide by a written list of sites NetSurf fails,
     not by wanting it. Pin one Extended Stable tag (8-week cadence) and keep every change as a patch
     file in `chromium/patches/`, applied by a script; expect a rebase of one to three days each time.
  2. *V8 first.* `d8` alone exercises the worst kernel demands (huge `PROT_NONE` reservations, JIT
     `mprotect`, a `SIGSEGV` handler for WebAssembly, threads and futexes) for a small build. If `d8`
     is slow or unstable the rest will not work, and the fix is in the kernel, which is cheaper to
     learn now.
  3. *`headless_shell`, not `content_shell`.* No Aura, Views or Ozone, and it already does
     `--dump-dom`, `--screenshot` and `--remote-debugging-pipe`. Same flags as above.
  4. *A sandbox that is not `--no-sandbox`.* Done for Linux's Chromium (M38b): its own setuid helper and seccomp filters work.
  5. *A window without Ozone.* A libvui app drives `headless_shell` over the DevTools protocol: screencast
     frames in, mouse and key events out. This gives a browser for modern JS sites months before an
     Ozone platform could, and its frame rate decides whether Ozone (M34c-2) is worth writing at all.
  6. *Ship it as a `.vpkg`.* The binary, ICU data and V8 snapshot are 200 MB or more: not in the base
     image, built by a separate CI job, installed from the store (M28g), tested by its own target
     rather than `make test`.

  **M34b-0: NetSurf against sites (2026-12-23), and what else there is.** Shown well: Wikipedia, Hacker News,
  DuckDuckGo's lite page (search form and results), example pages, a download, an expired certificate.
  Readable but broken: seznam.cz (columns run into each other, overlays on top), BBC News (its scripts stop
  with errors). Not usable: GitHub (about 20 s without an answer). Web mail, maps and video were not tried:
  they are JavaScript programs, which Duktape cannot run. So NetSurf is a browser for documents.

  | Engine | Modern sites | Source and build | What it needs here | Upkeep |
  |--------|--------------|------------------|--------------------|--------|
  | Chromium `headless_shell` | all | about 30 GB and 100 GB; hours on 12 threads, 16 GB of RAM | an mlibc sysroot and a patch queue; fonts, no GTK or dbus | a rebase every 8 weeks, a day or three |
  | WPE WebKit | nearly all | about 10 GB with the build; an hour or two | GLib, libsoup, ICU, HarfBuzz, Cairo or Skia, a WPE backend for wm, GStreamer for video | two stable series a year with security releases |
  | Servo | some | about 10 GB | a Rust toolchain with a VEL OS target (M35b) first | monthly, no stable series |
  | Ladybird | many | a few GB | its vcpkg dependencies (Skia, ICU, FFmpeg) and a front end; Qt is ported | pre-release, changes daily |

  The sizes and times are estimates, not measured here.

  **Decision (2026-12-23): modern sites, so go on.** WPE WebKit is the smaller port and Chromium the complete
  one; `d8` first applies to Chromium only. Since M50c there is a third way, tried first because it needs no
  port: Ubuntu's own WebKitGTK (`epiphany-browser`, about 180 MB of packages with what they need) through `linux`. In
  its small MiniBrowser, in QEMU without KVM and drawn by the CPU:

  | Site | Result |
  |------|--------|
  | example.com | complete |
  | github.com/torvalds/linux | complete but for the last-commit column and the releases, still loading after about 80 s |
  | openstreetmap.org | complete, map and controls |
  | seznam.cz | complete, with its scripts |
  | Proton Mail's sign-in page | complete (nobody signed in) |
  | a WebM video, an MP3 | play to the end, the MP3 with sound; H.264 would need `gstreamer1.0-libav` (not tried) |

  A page took 30 to 110 s there; how fast it is on a real PC (M19) is not known. Epiphany itself opens its window, but
  in that VM its "Page Unresponsive" dialog came before any page. What stopped it, now fixed: 4 KiB pipes
  (GStreamer's scanner and its parent wrote to each other), `IP_RECVERR` (glibc's DNS), `SO_PEERPIDFD`
  answered with 0 (dbus-daemon then closed another client's connection), no `msync`, no `/var/tmp`.

  *For it:* nothing to port, and security fixes come from Ubuntu by running `linux-apps.sh` again. *Against:*
  its sandbox is bubblewrap, which needs namespaces (M38b); until then it only runs with
  `WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS=1`, so a hostile page that breaks the renderer has all of the
  user's files. It must not become the default browser before that (M34b-2's rule). It also looks like a GNOME program, not
  like VEL OS. *Suggested:* take this way, do M38b's namespaces next, and drop M34b-1 to M34c-2.

  **2026-12-28:** Debian's Chromium 156 takes the same way and, since M38b, keeps its sandbox. In QEMU without KVM: DuckDuckGo's results,
  apple.com and the Azure portal's sign-in page load complete, in 40 s or less each. YouTube asked that network for a captcha; nobody signed
  in anywhere. It is the one to take before WebKitGTK, whose bubblewrap still has no namespaces to use. It is the package `chromium`.

- **Updates and trust (M36b to M36g).** M36a's `vupdate` is the base; the rest is what an update
  needs around it.
  - *Trust model.* One ed25519 key signs packages and updates (`/etc/vpkg.pub`); a manifest carries
    `version`, `date` and the kernel's SHA-512, so a stale or swapped file is refused and an older
    signed manifest cannot be replayed (the version must rise). A server that simply keeps serving an
    old manifest is not detected (a freeze); the panel shows when the last check succeeded. One key
    for everything means a leaked key is a total loss: a separate update key, rotation and revocation
    are left.
  - *Order.* M36b (fetch) then M36c (notice) are small and independent of the rest. M36d (`vboot.efi`)
    comes before M36e (the QEMU rollback test needs it for the early case). M36f and M36g need the
    installer (M29) for real use but are built and tested in QEMU first; Secure Boot makes the update
    a signed *set* of ESP files (M36f), so do it after M36b has fixed the manifest format, then extend
    the manifest to several files.
  - *What cannot be done in software.* A kernel that dies before anything can run, on a BIOS machine,
    is rescued only by a person at the Limine menu; Secure Boot and the encryption key's safety rest
    on firmware and on physical access, neither of which VEL OS controls.

- **Goals and what they need (2026-12-13).** The rows M37 to M52 come from the old *Later* row, `docs/UI.md`
  and five goals. *Proposed* rows are suggestions not yet decided; *Planned* rows were asked for. What each
  goal waits on, in order:
  - *A quicker UI:* M45b's profiler, then M40c's CPU fixes (these alone help on every machine), then
    M40a (QEMU) or M40b (real GPUs) and M40c's GPU compositor.
  - *Virtual machines:* M45b (shared anonymous memory), M52a (QEMU with its emulator), M51b (tap and
    bridge), M52b (VT-x/AMD-V behind a `/dev/kvm` subset). Hosting VMs needs a CPU with VT-x or AMD-V
    and, for development, nested virtualization in WSL2.
  - *Swift:* M47b (sqlite, build tools), M49a (a host toolchain with the musl SDK as the template), M49b.
    Nothing in the kernel blocks it; the work is in the toolchain and Foundation.
  - *Steam and Linux games:* the longest chain, since Linux binaries cannot be rebuilt: M45a, M45b, M50a
    (Linux ABI), M50b (32-bit, evdev, sound, D-Bus), M38b (namespaces for its container), M40b and M40d
    (a real GPU with Vulkan), M50c (X11 for compatibility), then M50d; and M19's real machine. Games with
    kernel anti-cheat stay out.
  - *x64:* VEL OS is x86_64 only (§1), so 64-bit programs need nothing new. What is missing is real PCs
    (M19, M29, M33, M40b) and, for Steam and old games, 32-bit code (M50b).
  - *Background services and startup programs:* M53a (one service manager for system and user, socket
    activation, timers), M53b (login items and a switch for every background item in Settings), M53c
    (devices, network, power, an admin password dialog, a keyring), M53d (search, backup). M51a builds on M53a.
  - *Installing apps as on macOS:* M50a's inotify and ext2 extended attributes in the kernel, `$ORIGIN`
    in mlibc's `ld.so`, a promised list of stable system libraries, then M54a (`.app` bundles in
    `/Applications`), M54b (a signed `.velimg` opened by double-click, installed by dragging the icon
    onto Applications) and M54c (updates and per-app permissions, which need M38a).
  - *Several users at once and remote desktop:* M53a (services), M45c (tmpfs for `/run/user`), M55a
    (sessions, a headless wm, fast user switching, fairness between users), then M55b (VNC, first, through
    SSH) and M55c (RDP, for Windows' own client). SSH logins already run side by side; M55d finishes SSH
    as a service with keys, SFTP and safe defaults.
  - *Ports in and out:* M56, one firewall in the kernel that knows which program owns each socket; ports
    open when a service or app that declares them is enabled, not from a hand-kept list.
  - *A cluster that shares CPU and disks:* M53a, M55d or mutual TLS, M57a (nodes and jobs), reproducible
    builds, then M57b (`make repo` spread over machines: whole ports on different nodes, distcc or
    icecream inside the big ones, a cache by hash). RAM is not shared: jobs go to the memory. Storage:
    M51c, M45c, M58a (FUSE, Go through M50a), then M58b (replicated files: a small store
    of our own with Raft).
  - *Disks:* M59a (writing GPT, partitions as devices, mkfs and resize tools, a Disk utility app), M59b
    (TRIM for SSDs; on hard disks an allocator that avoids fragmentation, defragmentation only if needed).
  - *Docker:* M60b first (a small Linux VM on M52b, as Docker Desktop does on macOS and Windows), M60a for
    containers of VEL OS's own programs (namespaces, resource groups, overlay), M60c only if the VM is the
    problem.
  - *Installing and first boot:* M59a (partitions and formatting), M45c (tmpfs, ext4), M36g and M36f
    (encryption, Secure Boot), UEFI runtime services in the kernel, then M61a (live system, installer,
    unattended and OEM installs, Recovery) and M61b (the Welcome assistant: language, keyboard, network,
    date and time, account, theme, wallpaper, privacy). M37d's single settings file is what keeps
    onboarding and Settings the same code.
  - *Servers:* M51a (services, headless), M45b and M45c (no crash under memory pressure, a journal),
    M46b (packet filter, keys), M51b (network at load), M51c (the server programs and mirrored disks);
    M38b and M52b add containers and VMs.
  - *Gaps found in a review (2026-12-23):* M62 (debugging) needs nothing new and helps every port after it,
    so it comes first. M63 (translations) goes before M61b, which asks for the language; M64 (screen reader)
    needs only what is there (libvui, soundd, user services), but M61b's first page wants it. M65 (swap)
    needs M59a for its partition, and M36g's encryption for a second volume with AES-NI. M66 (camera) needs
    a real webcam, and M54c's permissions.

### Process and docs

- **License (§12).** VEL OS is under the MIT licence (`LICENSE`, decided 2026-12-23), which fits what is vendored
  (Limine, lwIP, uACPI, mlibc, flanterm: BSD or MIT). The image also ships GPL programs (git, make, DOOM): their texts
  are in `/usr/share/licenses`, and the pinned recipe sources are the source offer.

## 12. Open questions

- License? MIT (2026-12-23).
