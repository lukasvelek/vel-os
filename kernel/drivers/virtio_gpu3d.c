#include <stdint.h>
#include <stdbool.h>
#include "arch/cpu.h"
#include "drivers/gpu.h"
#include "drivers/virtio_gpu.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "core/syscall_impl.h"
#include "fs/shm.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

// /dev/gpu (M40a, drivers/gpu.h): virtio-gpu's 3D for programs. Each open is a context on the host (virglrenderer), and only the
// resources attached to it can be named in its commands, so programs can't reach each other's. One command at a time, and each
// call waits for the host's answer; without a fence it comes when virglrenderer has taken the command (for GET: when the pixels
// are in the shared memory), so nothing here waits for the GPU itself.
// shortcut: no fences and no blob resources, upgrade when a program is held up by the round trips
// shortcut: the pictures go through the program's memory to wm (user/wm.c composes on the cpu), upgrade with a compositor on the GPU

#define DATA_PAGES (GPU_SUBMIT_MAX / PAGE_SIZE)
#define BUCKETS 64
#define NAMES_MAX 65536 // resources of all programs: the host keeps a table of them

struct resource { struct resource *next; uint32_t handle; struct file *mem; uint64_t pages; };
struct context { uint32_t id; struct resource *names[BUCKETS]; };

static struct mutex lock = MUTEX_INIT; // everything below, the contexts' tables, and the data buffer
static uint64_t data_phys;             // GPU_SUBMIT_MAX bytes next to each other; 0: no 3D
static uint32_t caps_size, last_context, last_handle = 15, names; // (handles 1 and 2 are the screen's and the pointer's)
static uint64_t pages_used;

struct box { uint32_t x, y, z, w, h, d; };
struct create3d { struct gpu_hdr h; uint32_t resource, target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, pad; };
struct transfer3d { struct gpu_hdr h; struct box box; uint64_t offset; uint32_t resource, level, stride, layer_stride; };
struct one { struct gpu_hdr h; uint32_t value, pad; };                    // UNREF, CTX_ATTACH, SUBMIT_3D
struct entries { struct gpu_hdr h; uint32_t resource, count; };           // ATTACH_BACKING; the entries follow
struct entry { uint64_t addr; uint32_t len, pad; };
struct new_context { struct gpu_hdr h; uint32_t name_len, init; char name[64]; };
struct capset_info { struct gpu_hdr h; uint32_t id, version, size, pad; };
struct get_capset { struct gpu_hdr h; uint32_t id, version; };

static bool ok(const void *cmd, uint32_t len, uint32_t data_len) { return gpu_command(cmd, len, data_phys, data_len, NULL, 0) == GPU_OK_NODATA; }

static bool one(uint32_t type, uint32_t context, uint32_t value, uint32_t data_len)
{
    struct one c = { { .type = type, .ctx = context }, value, 0 };
    return ok(&c, sizeof(c), data_len);
}

static struct resource **find(struct context *c, uint32_t handle)
{
    struct resource **r = &c->names[handle % BUCKETS];
    while (*r != NULL && (*r)->handle != handle)
        r = &(*r)->next;
    return r;
}

static void drop(struct resource **at) // lock held
{
    struct resource *r = *at;
    *at = r->next;
    if (!one(GPU_CMD_RESOURCE_UNREF, 0, r->handle, 0) && r->mem != NULL)
    {
        kprintf("virtio-gpu: the host keeps resource %u\n", r->handle); // it may still write there: its memory is lost
        kfree(r);
        return;
    }
    pages_used -= r->pages;
    names--;
    if (r->mem != NULL)
        file_unref(r->mem);
    kfree(r);
}

static int64_t create(struct context *c, uint64_t arg)
{
    struct gpu_create g;
    if (copy_from_user(&g, arg, sizeof(g)) < 0)
        return -EFAULT;
    uint64_t pages = ALIGN_UP((uint64_t)g.size, PAGE_SIZE) / PAGE_SIZE;
    if (g.size > SHM_MAX)
        return -EINVAL;
    if (names >= NAMES_MAX || pages_used + pages > pmm_usable_pages() / 4) // not every program's at once
        return -ENOMEM;
    int64_t err = 0;
    struct file *mem = pages == 0 ? NULL : shm_create(g.size, &err);
    if (err < 0)
        return err;

    struct resource *r = kmalloc(sizeof(*r));
    *r = (struct resource){ .handle = ++last_handle, .mem = mem, .pages = pages };
    struct create3d cmd = { { .type = GPU_CMD_RESOURCE_CREATE_3D, .ctx = c->id }, r->handle, g.target, g.format, g.bind, g.width, g.height, g.depth,
                            g.array_size, g.last_level, g.nr_samples, g.flags, 0 };
    if (!ok(&cmd, sizeof(cmd), 0))
    {
        if (mem != NULL)
            file_unref(mem);
        kfree(r);
        return -EINVAL;
    }
    struct resource **at = &c->names[r->handle % BUCKETS];
    r->next = *at;
    *at = r; // from here on drop() undoes it all
    pages_used += pages;
    names++;

    bool good = true;
    if (mem != NULL)
    {
        struct entry *e = PHYS_TO_VIRT(data_phys);
        const uint64_t *p = shm_pages(mem, &pages);
        uint32_t n = 0;
        for (uint64_t i = 0; i < pages; i++) // at most 16384 of them, 256 KiB; neighbours as one
            if (n > 0 && e[n - 1].addr + e[n - 1].len == p[i])
                e[n - 1].len += PAGE_SIZE;
            else
                e[n++] = (struct entry){ p[i], PAGE_SIZE, 0 };
        struct entries a = { { .type = GPU_CMD_RESOURCE_ATTACH_BACKING }, r->handle, n };
        good = ok(&a, sizeof(a), n * sizeof(*e));
    }
    good = good && one(GPU_CMD_CTX_ATTACH_RESOURCE, c->id, r->handle, 0);
    g.handle = r->handle;
    g.fd = -1;
    if (good && mem != NULL)
    {
        file_ref(mem);
        err = fd_install(mem, true); // drops the reference if there is no room
        g.fd = (int32_t)err;
    }
    if (!good || err < 0)
    {
        drop(at);
        return good ? err : -EIO;
    }
    return copy_to_user(arg, &g, sizeof(g)); // (a program that passed a bad address keeps the resource until it closes this)
}

static int64_t transfer(struct context *c, uint32_t type, uint64_t arg)
{
    struct gpu_transfer t;
    if (copy_from_user(&t, arg, sizeof(t)) < 0)
        return -EFAULT;
    struct resource *r = *find(c, t.handle);
    if (r == NULL || r->mem == NULL)
        return -ENOENT;
    // the host checks the box and the offset against the resource and its memory
    struct transfer3d cmd = { { .type = type, .ctx = c->id }, { t.x, t.y, t.z, t.width, t.height, t.depth }, t.offset, t.handle, t.level, t.stride, t.layer_stride };
    return ok(&cmd, sizeof(cmd), 0) ? 0 : -EINVAL;
}

static int64_t submit(struct context *c, uint64_t arg)
{
    struct gpu_submit s;
    if (copy_from_user(&s, arg, sizeof(s)) < 0)
        return -EFAULT;
    if (s.size == 0 || s.size > GPU_SUBMIT_MAX || s.size % 4 != 0)
        return -EINVAL;
    if (copy_from_user(PHYS_TO_VIRT(data_phys), s.commands, s.size) < 0)
        return -EFAULT;
    return one(GPU_CMD_SUBMIT_3D, c->id, s.size, s.size) ? 0 : -EINVAL;
}

static int64_t get_caps(uint64_t arg)
{
    struct gpu_caps g;
    if (copy_from_user(&g, arg, sizeof(g)) < 0)
        return -EFAULT;
    struct { struct gpu_hdr h; uint8_t caps[GPU_RESP_MAX - sizeof(struct gpu_hdr)]; } *resp = kmalloc(sizeof(*resp));
    struct get_capset cmd = { { .type = GPU_CMD_GET_CAPSET }, 2, 2 };
    int64_t result = -EIO;
    if (gpu_command(&cmd, sizeof(cmd), 0, 0, resp, sizeof(struct gpu_hdr) + caps_size) == GPU_OK_CAPSET)
    {
        g.got = caps_size;
        result = copy_to_user(g.caps, resp->caps, g.size < caps_size ? g.size : caps_size);
        if (result == 0)
            result = copy_to_user(arg, &g, sizeof(g));
    }
    kfree(resp);
    return result;
}

static int64_t gpu_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    struct context *c = f->priv;
    int64_t result = -ENOTTY;
    user_access_end(); // system calls begin with it open; copy_from_user and copy_to_user open it themselves
    mutex_lock(&lock);
    switch ((uint32_t)request)
    {
    case GPU_CAPS: result = get_caps(arg); break;
    case GPU_CREATE: result = create(c, arg); break;
    case GPU_PUT: result = transfer(c, GPU_CMD_TRANSFER_TO_HOST_3D, arg); break;
    case GPU_GET: result = transfer(c, GPU_CMD_TRANSFER_FROM_HOST_3D, arg); break;
    case GPU_SUBMIT: result = submit(c, arg); break;
    case GPU_FREE:
    {
        struct resource **r = find(c, (uint32_t)arg);
        result = *r == NULL ? -ENOENT : 0;
        if (*r != NULL)
            drop(r);
        break;
    }
    }
    mutex_unlock(&lock);
    return result;
}

static void gpu_close(struct file *f)
{
    struct context *c = f->priv;
    mutex_lock(&lock);
    one(GPU_CMD_CTX_DESTROY, c->id, 0, 0);
    for (int i = 0; i < BUCKETS; i++)
        while (c->names[i] != NULL)
            drop(&c->names[i]);
    mutex_unlock(&lock);
    kfree(c);
}

static const struct file_ops gpu_ops = { .ioctl = gpu_ioctl, .close = gpu_close };

struct file *gpu_open(int64_t *err)
{
    if (data_phys == 0)
    {
        *err = -ENODEV;
        return NULL;
    }
    struct context *c = kmalloc(sizeof(*c));
    *c = (struct context){ 0 };
    mutex_lock(&lock);
    c->id = ++last_context;
    struct new_context cmd = { { .type = GPU_CMD_CTX_CREATE, .ctx = c->id }, 4, 0, "vel" };
    bool good = ok(&cmd, sizeof(cmd), 0);
    mutex_unlock(&lock);
    if (!good)
    {
        kfree(c);
        *err = -EIO;
        return NULL;
    }
    struct file *f = file_alloc(&gpu_ops, SYS_STAT_CHR);
    f->priv = c;
    return f;
}

void gpu3d_init(uint32_t capsets)
{
    for (uint32_t i = 0; i < capsets; i++)
    {
        struct get_capset cmd = { { .type = GPU_CMD_GET_CAPSET_INFO }, i, 0 };
        struct capset_info info;
        if (gpu_command(&cmd, sizeof(cmd), 0, 0, &info, sizeof(info)) == GPU_OK_CAPSET_INFO && info.id == 2)
            caps_size = info.size;
    }
    if (caps_size == 0 || caps_size > GPU_RESP_MAX - sizeof(struct gpu_hdr))
        return;
    data_phys = pmm_alloc_run(DATA_PAGES);
    if (data_phys != 0)
        kprintf("virtio-gpu: 3D (virgl), /dev/gpu\n");
}
