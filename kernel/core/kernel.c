#include <stdint.h>
#include <stddef.h>
#include <limine.h>
#include "drivers/efi.h"
#include "arch/cpu.h"
#include "drivers/acpi.h"
#include "arch/percpu.h"
#include "arch/trap.h"
#include "arch/smp.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "core/process.h"
#include "drivers/serial.h"
#include "drivers/console.h"
#include "drivers/timer.h"
#include "drivers/rtc.h"
#include "drivers/keyboard.h"
#include "drivers/pci.h"
#include "drivers/block.h"
#include "drivers/crypt.h"
#include "drivers/mirror.h"
#include "drivers/tty.h"
#include "drivers/usb.h"
#include "drivers/audio.h"
#include "fs/vfs.h"
#include "fs/pcache.h"
#include "fs/devfs.h"
#include "fs/procfs.h"
#include "fs/tmpfs.h"
#include "fs/ext2.h"
#include "fs/exfat.h"
#include "fs/fat.h"
#include "net/net.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] =
#ifdef __x86_64__
    LIMINE_BASE_REVISION(4);
#else
    LIMINE_BASE_REVISION(6); // Limine 12 has nothing older for aarch64
#endif

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_address_request executable_address_request = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_mp_request mp_request = {
    .id = LIMINE_MP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_cmdline_request cmdline_request = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request module_request = { // the live system's root (M61a): module_path in limine.conf
    .id = LIMINE_MODULE_REQUEST_ID,
    .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_file_request executable_file_request = {
    .id = LIMINE_EXECUTABLE_FILE_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_efi_system_table_request efi_system_table_request = {
    .id = LIMINE_EFI_SYSTEM_TABLE_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_efi_memmap_request efi_memmap_request = {
    .id = LIMINE_EFI_MEMMAP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

// quick checks that the allocators behave; panics with the failing line if not
static void mm_selftest(void)
{
    uint64_t a = pmm_alloc();
    uint64_t b = pmm_alloc();
    kassert(a != b);
    kassert(a % PAGE_SIZE == 0 && b % PAGE_SIZE == 0);
    pmm_free(a);
    pmm_free(b);

    char *x = kmalloc(100);
    char *y = kmalloc(5000); // bigger than one page
    kassert(x != NULL && y != NULL && x != y);
    kassert((uint64_t)x % 16 == 0 && (uint64_t)y % 16 == 0);
    memset(x, 'x', 100);
    memset(y, 'y', 5000);
    kassert(x[99] == 'x' && y[0] == 'y' && y[4999] == 'y');

    kfree(x);
    char *z = kmalloc(90); // same size class as x
    kassert(z == x); // freed block gets reused
    kfree(y);
    kfree(z);

    kprintf("mm self-test passed\n");
}

static volatile uint64_t cpus_seen; // bit n set: cpu n ran a busy_thread

static void busy_thread(void *arg)
{
    (void)arg;
    uint64_t end = timer_ticks() + 20; // 200ms of work, so every cpu gets to pick some up

    while (timer_ticks() < end)
        __atomic_fetch_or(&cpus_seen, 1ULL << this_cpu()->id, __ATOMIC_RELAXED);
}

// ---- SMP stress test: thread churn, plus page remaps that every cpu must see ----

#define KERNEL_LINK_BASE 0xffffffff80000000ULL // linker.ld's; Limine moves the kernel up from there (M46a: KASLR)
#define STRESS_THREADS 1000
#define STRESS_REMAPS  300
#define STRESS_VA      0xffffd00000000000ULL // unused kernel address

static volatile uint64_t churn_done, checkers_left, remap_round, stress_stop;
static volatile uint64_t remap_seen[STRESS_REMAPS + 1]; // bit n: cpu n checked the page in that round

static void churn_thread(void *arg)
{
    kfree(kmalloc((uint64_t)arg % 5000 + 1)); // some heap traffic, sometimes growing the heap
    __atomic_fetch_add(&churn_done, 1, __ATOMIC_RELAXED);
}

// The page at STRESS_VA holds the round it was mapped in. A cpu that missed a shootdown
// still reads the page of an older round.
static void checker_thread(void *arg)
{
    (void)arg;
    while (!stress_stop)
    {
        uint64_t flags = irq_save(); // stay on one cpu between reading and recording
        uint64_t round = __atomic_load_n(&remap_round, __ATOMIC_ACQUIRE);
        uint64_t value = *(volatile uint64_t *)STRESS_VA;
        uint32_t cpu = this_cpu()->id;

        if (value != round && value != round + 1) // the next remap may already be done, an older one never
            panic("cpu %u reads round %lu's page in round %lu: stale TLB entry", cpu, value, round);
        __atomic_fetch_or(&remap_seen[round], 1ULL << cpu, __ATOMIC_RELAXED);
        irq_restore(flags);
        thread_yield(); // move on, so every cpu gets a checker soon
    }
    __atomic_fetch_sub(&checkers_left, 1, __ATOMIC_RELAXED);
}

static void smp_stress_test(uint32_t cpu_count)
{
    uint64_t all = cpu_count == 64 ? ~0ULL : (1ULL << cpu_count) - 1;
    uint64_t pages[2] = { pmm_alloc(), pmm_alloc() }; // zeroed: round 0's value
    vmm_map(STRESS_VA, pages[0], PTE_WRITE | PTE_NX);

    checkers_left = 2 * cpu_count;
    for (uint32_t i = 0; i < 2 * cpu_count; i++)
        thread_create("checker", checker_thread, NULL, 0);
    for (uint64_t i = 0; i < STRESS_THREADS; i++)
        thread_create("churn", churn_thread, (void *)(i * 37), 0);

    for (uint64_t round = 1; round <= STRESS_REMAPS; round++)
    {
        while (remap_seen[round - 1] != all)
            thread_yield();

        uint64_t page = pages[round % 2];
        *(volatile uint64_t *)PHYS_TO_VIRT(page) = round;
        vmm_map(STRESS_VA, page, PTE_WRITE | PTE_NX); // a remap: needs a TLB shootdown
        __atomic_store_n(&remap_round, round, __ATOMIC_RELEASE);
    }

    while (remap_seen[STRESS_REMAPS] != all || churn_done != STRESS_THREADS)
        thread_yield();
    stress_stop = 1;
    while (checkers_left != 0)
        thread_yield();

    kassert(vmm_unmap(STRESS_VA) == pages[STRESS_REMAPS % 2]);
    kassert(vmm_unmap(STRESS_VA) == 0);
    pmm_free(pages[0]);
    pmm_free(pages[1]);
    kprintf("smp stress test passed: %u threads, %u remaps checked by all cpus\n",
            STRESS_THREADS + 2 * cpu_count, STRESS_REMAPS);
}

// The disk Limine loaded the kernel from holds the filesystems: the kernel's own partition is
// the ESP (FAT32, mounted on /boot), and the first ext2 partition on that disk is the root.
// a root on a mirror (M51c), of which the partition on this disk is one half
static struct vnode *ext2_mount_mirrored(struct block_dev *d, struct block_dev **dev)
{
    struct block_dev *md = mirror_of(d);
    struct vnode *root = md != NULL ? ext2_mount(md) : NULL;
    if (root != NULL)
        *dev = md;
    return root;
}

// a root on an encrypted partition (M36g): unlock it, mount what is inside
static struct vnode *ext2_mount_unlocked(struct block_dev *d, struct block_dev **dev)
{
    struct block_dev *plain = crypt_unlock(d);
    struct vnode *root = plain != NULL ? ext2_mount(plain) : NULL;
    if (root != NULL)
        *dev = plain;
    return root;
}


static void mount_filesystems(struct limine_framebuffer *fb)
{
    if (executable_file_request.response == NULL)
        panic("Limine did not say where the kernel was loaded from");
    struct limine_file *kernel = executable_file_request.response->executable_file;
    const uint8_t *disk = (const uint8_t *)&kernel->gpt_disk_uuid, *part = (const uint8_t *)&kernel->gpt_part_uuid;

    struct block_dev *esp = NULL;
    struct vnode *root = NULL;
    struct block_dev *root_dev = NULL;
    // vinstall calls its partitions "VEL OS" and "VEL OS recovery" (the second is a whole system to repair the first with,
    // started with "recovery" on the command line): another system's root may be on the disk as well (M61a). On a disk
    // without them the first ext2 partition is the root
    const char *want = cmdline_has("recovery") ? "VEL OS recovery" : "VEL OS";
    bool named = false;
    for (struct block_dev *d = block_devices(); d != NULL; d = d->next)
        named |= d->parent != NULL && memcmp(d->parent->guid, disk, 16) == 0 && d->sectors != 0 && strcmp(d->label, want) == 0;
    if (!named && cmdline_has("recovery"))
        panic("this disk has no recovery system");
    bool live = module_request.response != NULL && module_request.response->module_count > 0;
    if (live) // a whole ext2 filesystem that the boot loader read into memory: the disks stay untouched
    {
        struct limine_file *m = module_request.response->modules[0];
        root_dev = ramdisk_new(m->address, m->size);
        root = ext2_mount(root_dev);
        kprintf("live system: %lu MiB in memory mounted as /\n", m->size >> 20);
    }
    for (struct block_dev *d = block_devices(); d != NULL; d = d->next)
    {
        if (d->parent == NULL || memcmp(d->parent->guid, disk, 16) != 0)
            continue;
        if (live)
            break;
        if (memcmp(d->guid, part, 16) == 0)
            esp = d;
        else if (root == NULL && d->sectors != 0 && d->sealed == NULL && (!named || strcmp(d->label, want) == 0))
        {
            root_dev = d;
            if ((root = ext2_mount(d)) != NULL || (root = ext2_mount_mirrored(d, &root_dev)) != NULL || (root = ext2_mount_unlocked(d, &root_dev)) != NULL)
                kprintf("%s mounted as /\n", root_dev->name);
        }
    }
    if (root == NULL)
        panic("no ext2 root partition on the boot disk (a GPT disk with the kernel on its ESP)");

    block_set_mounted(root_dev, true);
    vfs_mount_root(root, root_dev->name, "ext2");
    vfs_mount("/dev", devfs_init(fb->address, fb->width, fb->height, fb->pitch, fb->bpp), "devfs", "devfs");
    vfs_mount("/proc", procfs_init(), "proc", "proc");
    // in memory (M45c): /tmp and /run start empty at every boot; /run is made on a disk from before it
    vfs_mount("/tmp", tmpfs_new(01777), "tmpfs", "tmpfs");
    struct vnode *run = vfs_lookup("/run");
    if (run != NULL || vfs_create("/run", VFS_DIR, 0755, NULL) == 0)
        vfs_mount("/run", tmpfs_new(0755), "tmpfs", "tmpfs");
    if (run != NULL)
        vfs_put(run);
    struct vnode *answers;
    if (live && module_request.response->module_count > 1 && vfs_create("/run/vinstall.answers", VFS_FILE, 0600, &answers) == 0)
    {
        struct limine_file *m = module_request.response->modules[1]; // an installation without questions: init runs it
        vfs_write(answers, 0, m->address, m->size);
        vfs_put(answers);
    }
    struct vnode *boot = esp != NULL ? fat_mount(esp) : NULL;
    if (boot != NULL)
    {
        block_set_mounted(esp, true);
        vfs_mount("/boot", boot, esp->name, "vfat");
        kprintf("%s mounted on /boot\n", esp->name);
    }
    else if (!live)
        kprintf("the kernel's partition is not FAT32: nothing on /boot\n");

    // partitions on the other disks (M45c): ext2/ext4 or exFAT, mounted read-write on /media/<name>.
    // shortcut: all of them at boot, owned by root; M53c's devices daemon mounts them for the console
    // user (nosuid, nodev, plugged in later) instead
    for (struct block_dev *d = block_devices(); d != NULL; d = d->next)
    {
        if (live || d->parent == NULL || memcmp(d->parent->guid, disk, 16) == 0)
            continue;
        const char *type = "ext2";
        struct vnode *v = ext2_mount(d);
        if (v == NULL && (v = exfat_mount(d)) != NULL)
            type = "exfat";
        if (v == NULL)
            continue;
        char path[64];
        ksnprintf(path, sizeof(path), "/media/%s", d->name);
        vfs_create("/media", VFS_DIR, 0755, NULL); // there already, mostly
        struct vnode *at = vfs_lookup(path);
        if (at != NULL || vfs_create(path, VFS_DIR, 0755, NULL) == 0)
        {
            char *kept = kmalloc(strlen(path) + 1); // the mount table keeps it
            memcpy(kept, path, strlen(path) + 1);
            block_set_mounted(d, true);
            vfs_mount(kept, v, d->name, type);
            kprintf("%s mounted on %s\n", d->name, path);
        }
        if (at != NULL)
            vfs_put(at);
    }
}

static void vfs_list(struct vnode *dir, const char *path, int depth)
{
    struct vfs_dirent d;

    for (uint64_t i = 0; vfs_readdir(dir, i, &d) == 0; i = d.next)
    {
        char child[512];
        size_t plen = strlen(path), nlen = strlen(d.name);
        kassert(plen + 1 + nlen < sizeof(child));
        memcpy(child, path, plen);
        child[plen] = '/';
        memcpy(child + plen + 1, d.name, nlen + 1);

        struct vnode *n = vfs_lookup_link(child); // a symlink as itself (/etc/resolv.conf, M26f)
        kassert(n != NULL && n->type == (d.type == VFS_DISK ? VFS_DEV : d.type));
        kprintf("  %s%s (%lu bytes)\n", child, d.type == VFS_DIR ? "/" : "", n->size);

        if (d.type == VFS_DIR && depth < 2) // the top levels: the ports' thousands of files would make boot slow
            vfs_list(n, child, depth + 1);
        vfs_put(n);
    }
}

static void vfs_selftest(void)
{
    struct vnode *root = vfs_lookup("/");
    vfs_list(root, "", 0);
    vfs_put(root);

    struct vnode *motd = vfs_lookup("/etc/motd"), *v;
    kassert(motd != NULL && motd->type == VFS_FILE && motd->size > 4);
    kassert((v = vfs_lookup("//etc/./motd")) == motd); // one vnode per file
    vfs_put(v);
    kassert(vfs_lookup("/etc/motd/x") == NULL);
    kassert(vfs_lookup("/nope") == NULL);
    kassert(vfs_lookup("etc/motd") == NULL); // only absolute paths
    kassert((v = vfs_lookup("/etc")) != NULL && vfs_read(v, 0, NULL, 0) == -EISDIR);
    vfs_put(v);
    kassert((v = vfs_lookup("/dev")) != NULL && v->type == VFS_DIR); // devfs, mounted over the disk's /dev
    kassert((v = vfs_lookup("/dev/null")) != NULL && v->type == VFS_DEV);
    kassert(vfs_lookup("/dev/nope") == NULL);
    kassert(vfs_unlink("/dev", true) == -EBUSY && vfs_unlink("/", true) == -EBUSY);

    char buf[256];
    uint64_t len = motd->size < sizeof(buf) - 1 ? motd->size : sizeof(buf) - 1;
    kassert(vfs_read(motd, 0, buf, len) == (int64_t)len);
    char tail[4];
    kassert(vfs_read(motd, motd->size - 2, tail, sizeof(tail)) == 2); // clamped at the end
    kassert(tail[0] == buf[motd->size - 2]);
    kassert(vfs_read(motd, motd->size, tail, sizeof(tail)) == 0);
    buf[len] = '\0';
    kprintf("/etc/motd: %s", buf);
    vfs_put(motd);

    kprintf("vfs self-test passed\n");
}

// true if the kernel command line (limine.conf's cmdline) contains the word
bool cmdline_has(const char *word)
{
    const char *s = kernel_cmdline();
    size_t len = strlen(word);

    while (*s)
    {
        while (*s == ' ')
            s++;
        size_t n = 0;
        while (s[n] && s[n] != ' ')
            n++;
        if (n == len && memcmp(s, word, len) == 0)
            return true;
        s += n;
    }

    return false;
}

// the number in the command line's word "key=N" (key includes the '='), or 0
static int cmdline_number(const char *key)
{
    const char *s = kernel_cmdline();
    size_t len = strlen(key);
    while (*s)
    {
        while (*s == ' ')
            s++;
        if (strncmp(s, key, len) == 0)
        {
            int v = 0;
            for (const char *d = s + len; *d >= '0' && *d <= '9'; d++)
                v = v * 10 + (*d - '0');
            return v;
        }
        while (*s && *s != ' ')
            s++;
    }
    return 0;
}

// the whole command line, for /proc/cmdline: copied, since Limine's memory is reclaimed (M45b)
const char *kernel_cmdline(void)
{
    static char copy[1024];
    if (copy[0] == '\0' && cmdline_request.response != NULL && cmdline_request.response->cmdline != NULL)
        strncpy(copy, cmdline_request.response->cmdline, sizeof(copy) - 1);
    return copy;
}

// make test: the test machine has one disk per driver, each with a GPT partition (Makefile).
// Writes a pattern to each partition's first sector, syncs (the cache writes back, M26c) and reads
// it back with the driver's own read, past the cache, so it really went to the disk; then puts the
// old sector back.
static bool block_selftest(void)
{
    static const char *const names[] = { "vda1", "sda1", "nvme0n1p1", "usb0p1" };
    uint64_t pages[3] = { pmm_alloc(), pmm_alloc(), pmm_alloc() };
    uint8_t *saved = PHYS_TO_VIRT(pages[0]), *pattern = PHYS_TO_VIRT(pages[1]), *back = PHYS_TO_VIRT(pages[2]);
    bool ok = true;

    for (int i = 0; i < 4; i++)
    {
        struct block_dev *p = block_find(names[i]);
        if (p == NULL)
        {
            kprintf("make test: no block device %s\n", names[i]);
            ok = false;
            continue;
        }
        struct block_dev *disk = p->parent;
        uint32_t ss = p->sector_size;
        for (uint32_t k = 0; k < ss; k++)
            pattern[k] = (uint8_t)(k * 7 + i + 1);

        bool good = block_read(p, 0, 1, saved) == 0
            && block_write(p, 0, 1, pattern) == 0 && (block_sync(), true)
            && disk->read(disk, p->start, 1, back) == 0 && memcmp(back, pattern, ss) == 0
            && block_read(p, 0, 1, back) == 0 && memcmp(back, pattern, ss) == 0
            && block_write(p, 0, 1, saved) == 0 && (block_sync(), true)
            && disk->read(disk, p->start, 1, back) == 0 && memcmp(back, saved, ss) == 0
            && block_read(p, p->sectors, 1, back) == -EINVAL; // one past the end
        kprintf("make test: %s (%s) %s\n", names[i], disk->name, good ? "writes and reads back" : "FAILED");
        ok = ok && good;
    }

    for (int i = 0; i < 3; i++)
        pmm_free(pages[i]);
    return ok;
}

// make test: the test machine has a virtio-snd and an HDA card, each recorded by QEMU to a wav file
// (Makefile). Plays 12.5 periods of a 750 Hz square wave on each, the last half padded by
// audio_flush, and checks all 13 are played at about the real rate (filling the ring makes the
// writes wait); twice, so the second starts mid-ring after the card stopped. make test then
// checks that neither recording is silent.
static bool audio_selftest(void)
{
    static const char *const names[] = { "virtio-snd", "hda" };
    uint64_t page = pmm_alloc();
    int16_t *tone = PHYS_TO_VIRT(page);
    for (int k = 0; k < AUDIO_PERIOD / 2; k++)
        tone[k] = k / 2 % 64 < 32 ? 8000 : -8000; // 64 frames a cycle: 750 Hz
    bool ok = true;

    for (int i = 0; i < 2; i++)
    {
        struct audio_dev *d = audio_devices();
        while (d != NULL && strcmp(d->name, names[i]) != 0)
            d = d->next;
        if (d == NULL)
        {
            kprintf("make test: no sound card %s\n", names[i]);
            ok = false;
            continue;
        }
        for (int burst = 0; burst < 2; burst++)
        {
            uint64_t before = __atomic_load_n(&d->played, __ATOMIC_RELAXED), start = timer_ns(), played = 0;
            for (int p = 0; p < 12; p++)
                audio_write(d, tone, AUDIO_PERIOD, false);
            audio_write(d, tone, AUDIO_PERIOD / 2, false);
            audio_flush(d);
            while ((played = __atomic_load_n(&d->played, __ATOMIC_RELAXED) - before) < 13 && timer_ns() - start < 2000000000)
                timer_sleep_ms(10);
            uint64_t ms = (timer_ns() - start) / 1000000;
            // 13 periods are 277 ms of sound; QEMU's audio buffers take up to about 150 ms at once
            // (virtio-snd, second burst), so this only shows it plays in about real time, not at once
            bool good = played == 13 && ms >= 100;
            kprintf("make test: %s played %lu of 13 periods in %lu ms%s\n", names[i], played, ms, good ? "" : ": FAILED");
            ok = ok && good;
            timer_sleep_ms(100); // the card stops
        }
    }

    pmm_free(page);
    return ok;
}

// make test: runs the user-space test suite (/bin/test) twice, then exits QEMU with the
// result through its isa-debug-exit device. If exited processes give back all their memory,
// the free page count after both runs is the same.
// free pages, after a run of the tests
static uint64_t pages_left(void)
{
    timer_sleep_ms(100); // the last threads end
    sched_reap_all();
    // pages the kernel heap and kernel stacks took (and the page tables that map them) count as free: they keep them, and how
    // many depends on how many threads happened to overlap; so do cached file pages, which
    // memory pressure gives back (the first run's build tools fill the cache, the second's evicts it), and what is in /tmp and
    // /run: logs grow there
    uint64_t kept[] = { pmm_free_pages(), heap_pages(), sched_stack_pages(), vmm_kernel_tables(), pcache_pages(), tmpfs_pages() };
    kprintf("make test: pages: %lu free, %lu heap, %lu stacks, %lu kernel page tables, %lu cached files, %lu files in memory\n",
            kept[0], kept[1], kept[2], kept[3], kept[4], kept[5]);
    static struct process_info all[64];
    int n = process_snapshot(all, 64);
    for (int i = 0; i < n; i++) // it has memory that comes back later: the count would be wrong
        kprintf("make test: still running: %ld %s (%c)\n", all[i].pid, all[i].name, all[i].state);
    return kept[0] + kept[1] + kept[2] + kept[3] + kept[4] + kept[5];
}

static void run_tests(bool aml)
{
    char *argv[] = { "/bin/test", cmdline_has("only") ? "--late" : NULL, NULL }; // make test ONLY=net,print
    uint64_t free_after[2];
    bool ok = true;

    // the test machine has an edu, an e1000e and a virtio-net, four virtio-blks (scratch, boot disk,
    // the ext4/exFAT disk of M45c and the blank one of M59a), the q35 AHCI controller, an NVMe and an xHCI with a keyboard, a mouse and a
    // stick (usb0), a virtio-snd and an HDA controller; edu binds only if MSI works
    int bound = 0;
    for (struct pci_device *d = pci_devices(); d != NULL; d = d->next)
        bound += d->driver != NULL;
    if (bound != 14)
    {
        kprintf("make test: %d PCI drivers bound, expected 14\n", bound);
        ok = false;
    }
    // all three cards are on QEMU's user network, whose DHCP server hands out 10.0.2.15 and up
    for (int i = 0; i < 100 && net_configured() < 3; i++)
        timer_sleep_ms(100);
    if (net_configured() != 3)
    {
        kprintf("make test: %d network cards got an address over DHCP, expected 3\n", net_configured());
        ok = false;
    }
    if (usb_keyboards != 1 || usb_mice != 2 || usb_hubs != 2)
    {
        kprintf("make test: %d USB keyboards, %d mice and %d hubs, expected one, two (mouse, tablet) and two\n",
                usb_keyboards, usb_mice, usb_hubs);
        ok = false;
    }
    ok = block_selftest() && ok;
    ok = audio_selftest() && ok;
    if (!smep_enabled || !smap_enabled)
    {
        kprintf("make test: SMEP and SMAP are not both on (QEMU needs -cpu ...,+smep,+smap)\n");
        ok = false;
    }
    if (!aml)
    {
        kprintf("make test: uACPI could not load the AML namespace\n");
        ok = false;
    }

    for (int run = 0; run < 2; run++)
    {
        int64_t pid = process_spawn(argv[0], argv);
        int status = pid > 0 ? process_wait(pid) : (int)pid;
        if (status != 0)
        {
            kprintf("make test: /bin/test failed (wait status %d)\n", status);
            ok = false;
        }

        free_after[run] = pages_left();
    }

    if (free_after[0] != free_after[1])
    {
        kprintf("make test: %ld pages leaked by the second run\n", (int64_t)(free_after[0] - free_after[1]));
        ok = false;
    }

    kprintf("make test: %s\n", ok ? "PASS" : "FAIL");
    vfs_unmount_all(); // as at power off: then Linux checks the disk (tools/check-disk.sh)
    qemu_exit(ok);
}

// make selfhost-test, first boot: /bin/selfhost rebuilds the kernel with VEL OS's own clang and
// installs it on /boot; then QEMU exits with the result, as in make test
static void run_selfhost(void)
{
    char *argv[] = { "/bin/selfhost", NULL };
    int64_t pid = process_spawn(argv[0], argv);
    int status = pid > 0 ? process_wait(pid) : (int)pid;
    kprintf("make selfhost-test: %s (wait status %d)\n", status == 0 ? "built" : "FAIL", status);
    vfs_unmount_all(); // writes the new kernel out
    qemu_exit(status == 0);
}

// make test's second boot (M26a): a kernel thread runs off the bottom of its stack, which must
// end in the "kernel stack overflow" panic
static void overflow(volatile char *caller)
{
    volatile char frame[512];
    frame[0] = caller != NULL ? caller[0] + 1 : 0;
    if (frame[0] != -1) // never: keeps clang from calling this endless recursion out
        overflow(frame);
    frame[1] = 0; // not a tail call
}

static void overflow_thread(void *arg)
{
    (void)arg;
    overflow(NULL);
}

// no_stack_protector: it changes the stack canary, and never returns to check its own
__attribute__((no_stack_protector)) void kmain(void)
{
    cpu_init_bsp(); // before anything else: locks (and so kprintf/panic) need this_cpu()
    __stack_chk_guard = random_u64() & ~0xFFULL; // a zero byte stops string functions running past it

    if (executable_file_request.response != NULL) // before anything can panic
        symbols_init(executable_file_request.response->executable_file->address, executable_file_request.response->executable_file->size,
                     executable_address_request.response ? executable_address_request.response->virtual_base - KERNEL_LINK_BASE : 0);
    serial_init(); // first, so we can report problems even without a screen

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision))
        panic("Limine base revision not supported");

    struct limine_framebuffer none = { 0 }, *fb = &none; // M51a: a server may have no screen: then the serial line is the console
    if (framebuffer_request.response != NULL && framebuffer_request.response->framebuffer_count > 0)
    {
        fb = framebuffer_request.response->framebuffers[0];
        console_init(fb);
    }
    tty_console_init(); // before anything is typed

    kprintf("velOS booting\n");
    kprintf("cpu protection: NX, write protection%s%s\n", smep_enabled ? ", SMEP" : "", smap_enabled ? ", SMAP" : "");
    if (cmdline_has("test") || cmdline_has("selfhost") || cmdline_has("overflow"))
        panic_exits_qemu = true; // a test run: a panic fails it at once instead of hanging
    panic_reboot_secs = cmdline_number("panic=");
#ifdef CRASH_AT_early // make test-rollback's kernel that dies before anything can count it (M36e)
    panic("make test-rollback: crashing early on purpose");
#endif
    if (fb->address != NULL)
        kprintf("framebuffer: %lux%lu, %u bpp, at %p\n", fb->width, fb->height, (unsigned)fb->bpp, fb->address);
    else
        kprintf("no screen: the console is on the serial line\n");
    
    trap_init();
    kprintf("GDT and IDT loaded\n");

    if (memmap_request.response == NULL || hhdm_request.response == NULL || executable_address_request.response == NULL)
        panic("Limine did not provide memory map / HHDM / kernel address");

    pmm_init(memmap_request.response, hhdm_request.response->offset);
    vmm_init(memmap_request.response, executable_address_request.response);
    kprintf("kaslr: the kernel moved by %lx\n", executable_address_request.response->virtual_base - KERNEL_LINK_BASE);
    kprintf("paging: own page tables loaded, %lu MiB free\n", pmm_free_pages() * PAGE_SIZE / (1024 * 1024));

    mm_selftest();

    if (efi_system_table_request.response != NULL && efi_memmap_request.response != NULL)
    {
        uint64_t table = (uint64_t)efi_system_table_request.response->address;
        efi_init(table >= hhdm_offset ? table - hhdm_offset : table, efi_memmap_request.response->memmap,
                 efi_memmap_request.response->memmap_size, efi_memmap_request.response->desc_size);
    }

    sched_init();
    
    if (rsdp_request.response == NULL)
        panic("Limine did not provide the ACPI RSDP");

    uint64_t rsdp = (uint64_t)rsdp_request.response->address;

    if (rsdp >= hhdm_offset)
        rsdp -= hhdm_offset; // limine versions differ on whether this is physical or in the hhdm

    acpi_init(rsdp);
    irqchip_init();
    timer_init(100); // 100 ticks per second
    rtc_init();

    keyboard_init();
    serial_input_init();
    sti();

    kprintf("interrupts on, sleeping 1 second...");
    timer_sleep_ms(1000);
    kprintf("done (%lu ticks)\n", timer_ticks());

    if (cmdline_has("overflow")) {
        thread_create("overflow", overflow_thread, NULL, 0);
        timer_sleep_ms(1000);
        panic("the overflow thread did not overflow its stack");
    }

    syscall_init();
    pci_init(); // before smp_init: device interrupts go to the BSP, and drivers may wait for them
    bool aml = acpi_aml_init(); // after pci_init: AML may touch PCI config space
    pci_route_intx();           // the _PRT says where the devices without MSI raise their interrupts
    net_init();                 // after pci_init: the network card drivers registered their cards
    mirror_scan();              // after pci_init: every disk is known
    mount_filesystems(console_framebuffer() != NULL ? console_framebuffer() : fb); // after pci_init: needs the disk drivers, and virtio-gpu may have made a screen
    vfs_selftest();

    uint32_t cpu_count = smp_init(mp_request.response);
    for (uint32_t i = 0; i < 2 * cpu_count; i++)
        thread_create("busy", busy_thread, NULL, 0);

    timer_sleep_ms(1000);
    kassert(__builtin_popcountll(cpus_seen) == (int)cpu_count);
    kprintf("smp test passed: threads ran on all %u cpus\n", cpu_count);

    smp_stress_test(cpu_count);
    smp_spread_irqs(); // device irqs over every cpu from here on

    if (cmdline_has("test"))
        run_tests(aml);
    if (cmdline_has("hangtest"))
        panic("make test-headless: the watchdog must reset the machine"); // without panic=: nothing else does
    if (cmdline_has("powercut") || cmdline_has("powercheck")) // make test-powercut (M45c): writes until QEMU is killed, then checks
    {
        char *argv[] = { "/bin/test", cmdline_has("powercut") ? "--powercut" : "--powercheck", NULL };
        int64_t pid = process_spawn(argv[0], argv);
        int status = pid < 0 ? -1 : process_wait(pid);
        kprintf("make test-powercut: %s\n", status == 0 ? "check passed" : "check FAILED");
        vfs_unmount_all();
        qemu_exit(status == 0);
    }
    if (cmdline_has("testlate")) // make test-late: only the slow groups at the end of /bin/test, to debug them quickly
    {
        char *argv[] = { "/bin/test", "--late", NULL };
        int status = 0;
        uint64_t before = 0;
        for (int run = cmdline_has("testtwice") ? 0 : 1; run < 2; run++) // TWICE=1: does the second run leak
        {
            int64_t pid = process_spawn(argv[0], argv);
            status |= pid < 0 ? -1 : process_wait(pid);
            uint64_t left = pages_left();
            if (before != 0)
                kprintf("make test-late: %ld pages leaked by the second run\n", (int64_t)(before - left));
            before = left;
        }
        kprintf("make test-late: %s\n", status == 0 ? "passed" : "FAILED");
        vfs_unmount_all();
        qemu_exit(status == 0);
    }
    if (cmdline_has("selfhost"))
        run_selfhost();

#ifdef CRASH_AT_init // ... and one that dies with the disks mounted, just before init
    panic("make test-rollback: crashing before init on purpose");
#endif
    // Limine's memory is ours once nothing points into it; the stacks it gave the cpus stay in use
    uint64_t stacks[MAX_CPUS + 1];
    uint32_t nstacks = smp_boot_stacks(stacks);
    stacks[nstacks++] = (uint64_t)__builtin_frame_address(0) - hhdm_offset;
    pmm_reclaim(memmap_request.response, stacks, nstacks);

    char *init_argv[] = { "/bin/init", NULL };
    int64_t init = process_spawn(init_argv[0], init_argv);
    if (init < 0)
        panic("cannot start /bin/init (error %ld)", init);
    process_wait(init);
    panic("/bin/init exited");
}
