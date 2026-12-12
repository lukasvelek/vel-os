#include <stdint.h>
#include <stdbool.h>
#include "drivers/pci.h"
#include "drivers/virtio.h"
#include "drivers/console.h"
#include "drivers/timer.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "mm/pmm.h"

// virtio-gpu (1af4:1050; QEMU: virtio-vga or virtio-gpu-pci), 2D only. The firmware's mode
// stays: one resource whose backing is the boot framebuffer's own memory, shown on scanout 0,
// so the console and /dev/fb0 draw as before. A thread sends the rows screen_changed reported
// to the host every 16 ms. One command at a time, on the control queue.

#define QSIZE          16
#define OFF_CMD        1024 // in the queue's page, after the rings
#define OFF_RESP       2048

#define CMD_RESOURCE_CREATE_2D      0x0101
#define CMD_SET_SCANOUT             0x0103
#define CMD_RESOURCE_FLUSH          0x0104
#define CMD_TRANSFER_TO_HOST_2D     0x0105
#define CMD_RESOURCE_ATTACH_BACKING 0x0106
#define RESP_OK_NODATA              0x1100
#define FORMAT_B8G8R8X8             2   // the framebuffer's 32-bit xRGB, little endian
#define RESOURCE                    1

struct hdr  { uint32_t type, flags; uint64_t fence; uint32_t ctx; uint8_t ring, pad[3]; };
struct rect { uint32_t x, y, w, h; };

static struct {
    spinlock_t lock;        // guards done
    struct waitq wq;
    bool done;
    volatile uint16_t *notify;
    uint64_t ring_phys;
    uint8_t *ring;
    uint16_t avail_idx, used_seen;
    uint32_t width, height, pitch; // the resource is pitch / 4 pixels wide, so its rows are the framebuffer's
} gpu = { .lock = SPINLOCK_INIT, .wq = WAITQ_INIT };

static spinlock_t dirty_lock = SPINLOCK_INIT_LEVEL(LOCK_LEAF); // taken in kprintf (console_write)
static uint32_t dirty_lo = UINT32_MAX, dirty_hi; // rows [lo, hi) to send
static bool running;
static bool panicking; // panic(): interrupts are off and the other cpus stopped, so poll, and take no lock

void screen_changed(uint32_t y0, uint32_t y1)
{
    if (!__atomic_load_n(&running, __ATOMIC_ACQUIRE))
        return;
    uint64_t flags = spin_lock_irqsave(&dirty_lock);
    if (y0 < dirty_lo)
        dirty_lo = y0;
    if (y1 > dirty_hi)
        dirty_hi = y1;
    spin_unlock_irqrestore(&dirty_lock, flags);
}

static void gpu_irq(void)
{
    spin_lock(&gpu.lock);
    if (*virtq_used_idx(gpu.ring) != gpu.used_seen)
    {
        gpu.used_seen = *virtq_used_idx(gpu.ring);
        gpu.done = true;
        wake_all(&gpu.wq);
    }
    spin_unlock(&gpu.lock);
}

// sends the len-byte command at OFF_CMD and waits for its answer; true if the device said OK
static bool command(uint32_t len)
{
    struct hdr *resp = (struct hdr *)(gpu.ring + OFF_RESP);
    resp->type = 0;
    volatile struct virtq_desc *desc = (volatile struct virtq_desc *)gpu.ring;
    desc[0] = (struct virtq_desc){ gpu.ring_phys + OFF_CMD, len, VIRTQ_DESC_NEXT, 1 };
    desc[1] = (struct virtq_desc){ gpu.ring_phys + OFF_RESP, sizeof(struct hdr), VIRTQ_DESC_WRITE, 0 };

    uint64_t flags = panicking ? 0 : spin_lock_irqsave(&gpu.lock); // a stopped cpu may hold it
    gpu.done = false;
    virtq_avail_ring(gpu.ring)[gpu.avail_idx % QSIZE] = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // descriptors visible before the index
    *virtq_avail_idx(gpu.ring) = ++gpu.avail_idx;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *gpu.notify = 0; // queue 0
    if (panicking)
    {
        for (uint64_t spin = 0; spin < 100000000 && *virtq_used_idx(gpu.ring) != gpu.avail_idx; spin++)
            __asm__ volatile("pause");
        return resp->type == RESP_OK_NODATA;
    }
    while (!gpu.done)
        wait_on(&gpu.wq, &gpu.lock);
    spin_unlock_irqrestore(&gpu.lock, flags);
    return resp->type == RESP_OK_NODATA;
}

#define CMD(type, ...) ({ __typeof__(type) *c_ = (void *)(gpu.ring + OFF_CMD); *c_ = (type){ __VA_ARGS__ }; command(sizeof(*c_)); })

struct create   { struct hdr h; uint32_t resource, format, width, height; };
struct attach   { struct hdr h; uint32_t resource, entries; uint64_t addr; uint32_t len, pad; };
struct scanout  { struct hdr h; struct rect r; uint32_t scanout, resource; };
struct transfer { struct hdr h; struct rect r; uint64_t offset; uint32_t resource, pad; };
struct flush    { struct hdr h; struct rect r; uint32_t resource, pad; };

static void flush_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        timer_sleep_ms(16);
        uint64_t flags = spin_lock_irqsave(&dirty_lock);
        uint32_t lo = dirty_lo, hi = dirty_hi > gpu.height ? gpu.height : dirty_hi;
        dirty_lo = UINT32_MAX;
        dirty_hi = 0;
        spin_unlock_irqrestore(&dirty_lock, flags);
        if (lo >= hi)
            continue;

        struct rect r = { 0, lo, gpu.pitch / 4, hi - lo };
        if (!CMD(struct transfer, { .type = CMD_TRANSFER_TO_HOST_2D }, r, (uint64_t)lo * gpu.pitch, RESOURCE, 0)
            || !CMD(struct flush, { .type = CMD_RESOURCE_FLUSH }, r, RESOURCE, 0))
            kprintf("virtio-gpu: the device refused an update\n");
    }
}

// panic: sends the whole screen to the host now. The flush thread is stopped with the other cpus;
// the console text was just drawn (shortcut: a command that the stopped cpu left half done may make
// this one fail, and then the host keeps showing the old picture)
void screen_panic_flush(void)
{
    if (!__atomic_load_n(&running, __ATOMIC_ACQUIRE))
        return;
    panicking = true;
    struct rect r = { 0, 0, gpu.pitch / 4, gpu.height };
    CMD(struct transfer, { .type = CMD_TRANSFER_TO_HOST_2D }, r, 0, RESOURCE, 0);
    CMD(struct flush, { .type = CMD_RESOURCE_FLUSH }, r, RESOURCE, 0);
}

static int gpu_probe(struct pci_device *pd)
{
    struct limine_framebuffer *fb = console_framebuffer();
    struct virtio vio;
    if (fb == NULL || fb->bpp != 32 || running || virtio_start(pd, &vio, 0) < 0 || pci_enable_irq(pd, gpu_irq) < 0)
        return -1;

    gpu.ring_phys = pmm_alloc();
    gpu.ring = PHYS_TO_VIRT(gpu.ring_phys);
    gpu.notify = virtio_queue(&vio, 0, QSIZE, gpu.ring_phys); // the cursor queue (1) stays unused
    if (gpu.notify == NULL)
        return -1; // shortcut: the page and irq stay allocated
    virtio_ready(&vio);

    gpu.width = fb->width;
    gpu.height = fb->height;
    gpu.pitch = fb->pitch;
    uint64_t fb_phys = (uint64_t)fb->address - hhdm_offset;
    if (!CMD(struct create, { .type = CMD_RESOURCE_CREATE_2D }, RESOURCE, FORMAT_B8G8R8X8, gpu.pitch / 4, gpu.height)
        || !CMD(struct attach, { .type = CMD_RESOURCE_ATTACH_BACKING }, RESOURCE, 1, fb_phys, gpu.pitch * gpu.height, 0)
        || !CMD(struct scanout, { .type = CMD_SET_SCANOUT }, { 0, 0, gpu.width, gpu.height }, 0, RESOURCE))
    {
        kprintf("virtio-gpu: the device refused the framebuffer\n");
        return -1;
    }

    __atomic_store_n(&running, true, __ATOMIC_RELEASE);
    screen_changed(0, gpu.height);
    thread_create("gpu-flush", flush_thread, NULL, 0);
    kprintf("virtio-gpu: showing the %ux%u framebuffer\n", gpu.width, gpu.height);
    return 0;
}

static const struct pci_id gpu_ids[] = { { 0x1af4, 0x1050, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver virtio_gpu_driver = { "virtio-gpu", gpu_ids, gpu_probe };
