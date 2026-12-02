#include <stdint.h>
#include "core/syscall.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "core/process.h"
#include "drivers/keyboard.h"
#include "drivers/timer.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define PATH_MAX 256

_Static_assert(SYS_DIRENT_FILE == VFS_FILE && SYS_DIRENT_DIR == VFS_DIR, "dirent types are passed through");
_Static_assert(sizeof(((struct sys_dirent *)0)->name) == VFS_NAME_MAX + 1, "dirent names are passed through");

#define MSR_EFER    0xC0000080
#define MSR_STAR    0xC0000081
#define MSR_LSTAR   0xC0000082
#define MSR_SFMASK  0xC0000084

void syscall_entry(void); // usermode.S

void syscall_init(void)
{
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1); // sce: enable syscall/sysret
    // syscall loads cs = 0x08, ss = 0x10
    // sysret loads ss = base + 8 = 0x18 and cs = base + 16 = 0x20 (both with ring 3), base = 0x10
    wrmsr(MSR_STAR, ((uint64_t)(GDT_USER_DATA - 8) << 48) | ((uint64_t)GDT_KERNEL_CODE << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_SFMASK, 0x700); // clear tf, if and df on entry
}

static uint64_t sys_write(uint64_t buf, uint64_t len)
{
    // never trust a pointer from user space
    if (!vmm_user_readable(buf, len))
        return (uint64_t)-1;

    const char *src = (const char *)buf;
    char chunk[129];

    for (uint64_t done = 0; done < len; )
    {
        uint64_t n = len - done < 128 ? len - done : 128;
        
        memcpy(chunk, src + done, n);
        chunk[n] = '\0';

        kprintf("%s", chunk);

        done += n;
    }

    return len;
}

// Copies a NUL-terminated user string into dst (size bytes). -1 if any byte of it is not
// readable or it doesn't fit.
static int copy_string_from_user(char *dst, uint64_t src, size_t size)
{
    for (size_t i = 0; i < size; i++)
    {
        if ((i == 0 || (src + i) % PAGE_SIZE == 0) && !vmm_user_readable(src + i, 1))
            return -1;

        dst[i] = ((const char *)src)[i];
        if (dst[i] == '\0')
            return 0;
    }

    return -1;
}

// shortcut: polls the keyboard once per tick instead of sleeping on a wait queue; add wait queues in M11
static uint64_t sys_read(uint64_t buf, uint64_t len)
{
    if (len == 0)
        return 0;
    if (!vmm_user_writable(buf, len))
        return (uint64_t)-1;

    int c;
    while ((c = keyboard_getchar()) < 0)
        wait_for_interrupt();

    uint64_t n = 0;
    do
        ((char *)buf)[n++] = (char)c;
    while (n < len && (c = keyboard_getchar()) >= 0);

    return n;
}

static uint64_t sys_spawn(uint64_t user_path, uint64_t user_argv)
{
    char path[PATH_MAX];
    char strings[ARGS_MAX_BYTES];
    char *argv[ARGS_MAX + 1];
    size_t used = 0, argc = 0;

    if (copy_string_from_user(path, user_path, sizeof(path)) < 0)
        return (uint64_t)-1;

    for (;; argc++)
    {
        uint64_t slot = user_argv + argc * sizeof(uint64_t);
        if (slot < user_argv || !vmm_user_readable(slot, sizeof(uint64_t)))
            return (uint64_t)-1;

        uint64_t arg = *(const uint64_t *)slot;
        if (arg == 0)
            break;
        if (argc == ARGS_MAX || copy_string_from_user(strings + used, arg, sizeof(strings) - used) < 0)
            return (uint64_t)-1;

        argv[argc] = strings + used;
        used += strlen(argv[argc]) + 1;
    }
    argv[argc] = NULL;

    return process_spawn(path, argv);
}

static uint64_t sys_readdir(uint64_t user_path, uint64_t index, uint64_t out)
{
    char path[PATH_MAX];
    struct vfs_dirent d;

    if (copy_string_from_user(path, user_path, sizeof(path)) < 0
        || !vmm_user_writable(out, sizeof(struct sys_dirent)))
        return (uint64_t)-1;

    struct vnode *dir = vfs_lookup(path);
    if (dir == NULL || vfs_readdir(dir, index, &d) < 0)
        return (uint64_t)-1;

    struct sys_dirent *u = (struct sys_dirent *)out;
    memcpy(u->name, d.name, sizeof(u->name));
    u->type = d.type;
    return 0;
}

static uint64_t sys_read_file(uint64_t user_path, uint64_t offset, uint64_t buf, uint64_t len)
{
    char path[PATH_MAX];

    if (copy_string_from_user(path, user_path, sizeof(path)) < 0 || !vmm_user_writable(buf, len))
        return (uint64_t)-1;

    struct vnode *f = vfs_lookup(path);
    if (f == NULL)
        return (uint64_t)-1;

    return vfs_read(f, offset, (void *)buf, len);
}

// called from syscall_entry with interrupts enabled
uint64_t syscall_dispatch(uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t number, uint64_t arg4)
{
    switch (number)
    {
        case SYS_EXIT:
            process_exit((int64_t)arg1);
        case SYS_WRITE:
            return sys_write(arg1, arg2);
        case SYS_SLEEP_MS:
            timer_sleep_ms(arg1);
            return 0;
        case SYS_READ:
            return sys_read(arg1, arg2);
        case SYS_SPAWN:
            return sys_spawn(arg1, arg2);
        case SYS_WAIT:
            return process_wait((int64_t)arg1);
        case SYS_READDIR:
            return sys_readdir(arg1, arg2, arg3);
        case SYS_READ_FILE:
            return sys_read_file(arg1, arg2, arg3, arg4);
        default:
            return (uint64_t)-1;
    }
}