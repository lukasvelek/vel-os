# velOS

velOS (VEL OS) is a hobby operating system for x86_64, written from scratch in C. It has its own SMP kernel, its own
desktop and a tree of ported software, and it can rebuild its own kernel.

It isn't a Linux distribution: the kernel, window server, UI toolkit, service manager and package manager are its own.
It uses existing projects where that makes sense, such as Limine to boot, lwIP for TCP/IP, uACPI for ACPI and mlibc as
the C library.

> [!WARNING]
> velOS is developed and tested in QEMU and has not been run on a physical PC yet. Don't use it for data you care about.

## What it can do

### Kernel

- Monolithic, preemptive and SMP, with copy-on-write `fork`, threads, futexes, signals and job control
- Demand paging, a shared page cache, and encrypted swap
- ext2, ext4 with a journal, FAT32, exFAT, tmpfs, `/proc` and `/dev`
- IPv4 and IPv6, with a firewall that blocks incoming connections by default and can block outgoing ones by user or program
- Drivers:
  - **Storage:** virtio-blk, AHCI, NVMe, USB storage
  - **Network:** virtio-net, e1000, e1000e, USB Ethernet (CDC-ECM)
  - **Graphics and sound:** virtio-gpu, virtio-sound, Intel HDA
  - **Input:** PS/2 keyboards and mice, and USB keyboards, mice and tablets with hot plug

### Desktop

- Window server with a top panel, app menus, a dock, notifications and a lock screen
- Dark, light and high-contrast themes, display scaling, and a screen reader
- Text in many scripts, including right to left, and input methods; the interface is partly translated into Czech
- Apps: terminal, file manager, tabbed editor, image viewer, settings, task manager, package store, archive manager,
  calculator, timer, calendar, logs, disk usage, file search and paint
- Printing to IPP printers

### Software

- 58 ports, including clang/LLVM, Python, Perl, PHP, Lua, git, vim, tmux, curl, SQLite, CMake, Qt 6, SDL2, the NetSurf
  browser and DOOM
- `vpkg`, a package manager with signed repositories
- App bundles (`Name.app`) and signed, installable app images (`.velimg`)
- Swift apps can be written, built and run on it, with the optional package `swift-dev` ([how](docs/DEVELOPMENT.md))
- Chromium for the sites that need it, with its own sandbox, as the optional package `chromium` ([how](docs/DEVELOPMENT.md))
- Runs unmodified Linux programs, 64-bit and 32-bit, from a Linux file tree in `/compat/linux`. X11 and Wayland programs
  open as normal windows, drawn by the CPU

### System and security

- Users, file permissions, `sudo`, ASLR and KASLR, W^X, SMEP and SMAP
- System call filters and namespaces for sandboxing
- `vsvc`, a service manager with dependencies, restarts and timers
- Signed kernel updates that roll back if the new kernel doesn't boot
- SSH server (keys only, off by default), headless operation and a watchdog
- A live ISO with a text-mode installer

## Try it

The build runs on Linux or WSL. CI uses Ubuntu 26.04.

**1. Install the tools:**

```sh
sudo apt install clang libclang-rt-dev lld llvm gcc gcc-multilib g++ make xorriso curl git ca-certificates \
  qemu-system-x86 ovmf meson ninja-build cmake gdisk dosfstools mtools e2fsprogs openssl tzdata python3 perl \
  lbzip2 bzip2 xz-utils unzip rsync pkgconf flex bison gperf xxd libpng-dev zlib1g-dev gettext locales openssh-client
```

**2. On WSL, keep the port builds off `/mnt/c`,** which is many times slower:

```sh
export PORTS_DIR=$HOME/velos-ports
```

**3. Build and start it:**

```sh
make
make run
```

The ports' recipes are a git submodule: clone with `--recurse-submodules`, or run `git submodule update --init`.
`make PREBUILT=release` downloads the ports already built, which takes minutes. Without it, the first build downloads and compiles every port. LLVM is the biggest, so expect an hour or more. Later builds only
redo what changed. If you have no PulseAudio, use `make run AUDIO=none`.

**4. Log in** as `user` with the password `user`. The root password is `root`. These are defaults for development
images, so change them with `passwd` before you make a machine reachable by others.

DOOM's game data isn't included. Put your own WAD at `root/doom/doom.wad` before building, then run
`doom -iwad /doom/doom.wad` in the terminal.

### Useful shortcuts

| Keys | Action |
|---|---|
| Super or Alt+F1 | Open the vel menu |
| Alt+Space | Search programs, settings, files, words in documents, and the web |
| Super+A | All apps |
| Alt+Tab | Next window |
| Super+Left, Super+Right | Fill the left or right half of the screen |
| Super+Up, Super+Down | Maximize; restore, then minimize |
| Alt+F4 | Close the window |
| Ctrl+Alt+L | Lock the screen |
| Ctrl+Alt+Esc | Force quit |
| Ctrl+Alt+S | Screen reader on or off |
| Print Screen | Screenshot |
| Esc, while the logo is shown at boot | The boot's messages |

## Make targets

| Command | What it does |
|---|---|
| `make` | Builds the disk image, `build/vel-os.img` |
| `make run` | Boots it in QEMU with UEFI |
| `make run-bios` | Boots it in QEMU with legacy BIOS |
| `make iso` | Builds the live system and installer, `build/vel-os.iso` |
| `make iso-net` | Builds the small installer, `build/vel-os-net.iso`, which downloads the rest from a package repository |
| `make repo` | Builds a signed package repository in `build/repo` |
| `make test` | Boots a test image, runs the test suite, then checks the disk with Linux's tools |
| `make test-linux` | Runs Linux programs from the build machine inside velOS |
| `make selfhost-test` | velOS rebuilds its own kernel and boots the result |

The [developer guide](docs/DEVELOPMENT.md) lists more, including tests for power cuts, installation and swap.

To install from the live system, run `sudo vinstall` in its terminal. **It erases the disk you choose**, and the
installed system starts with UEFI only.

## Status

Not there yet:

- **Real hardware:** no physical machine tested, and no Wi-Fi, Bluetooth, touchpad or suspend support
- **3D graphics:** no GPU acceleration, OpenGL or Vulkan
- **Modern web:** NetSurf can't run sites that depend on modern JavaScript
- **Installer:** text mode only, and it can't install next to another system
- **Secure Boot and disk encryption:** they work in tests, but the installer doesn't set them up
- **aarch64:** a separate small kernel boots in QEMU, without user space

The full roadmap, with the status of each milestone, is in the [design document](docs/DESIGN.md#5-roadmap).

## Repository layout

| Path | Contents |
|---|---|
| `boot/` | Boot menu and the UEFI stage that handles rollback |
| `kernel/` | The kernel and its drivers, plus vendored libraries in `kernel/lib/` |
| `user/` | velOS's own programs, the UI toolkit (`user/vui/`) and the mlibc port (`user/mlibc/`) |
| `ports/` | One build recipe per ported program: the submodule [vel-os-ports](https://github.com/lukasvelek/vel-os-ports) |
| `root/` | Files copied as they are into the root filesystem |
| `tools/` | Build, packaging and test scripts |
| `docs/` | Documentation |

## Documentation

- [Developer guide](docs/DEVELOPMENT.md): building, debugging, coding rules, and how to add drivers, programs and ports
- [Design document](docs/DESIGN.md): decisions, roadmap, how each part works, and known shortcuts
- [UI design](docs/UI.md): the look and behaviour of the desktop

## License

velOS is released under the [MIT License](LICENSE). Vendored code and ports keep their own licenses, and some ports are
GPL. Built images include the license texts in `/usr/share/licenses`.
