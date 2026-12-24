#include <stdint.h>
#include <stdbool.h>
#include "arch/cpu.h"
#include "drivers/pci.h"
#include "drivers/virtio.h"
#include "drivers/virtio_gpu.h"
#include "drivers/console.h"
#include "drivers/timer.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "mm/pmm.h"
#include "core/syscall.h"
#include "lib/string.h"

// virtio-gpu (1af4:1050; QEMU: virtio-vga or virtio-gpu-pci): the screen, in 2D; programs' 3D is virtio_gpu3d.c's. The firmware's mode
// stays: one resource whose backing is the boot framebuffer's own memory, shown on scanout 0,
// so the console and /dev/fb0 draw as before. A thread sends the rows screen_changed reported
// to the host every 16 ms. One command at a time, on the control queue, all from that thread (the
// others ask it: a new mode, the cursor's image) and /dev/gpu's programs, in turns (queue_lock). The cursor queue carries the hardware pointer (M28e).
// shortcut: only modes no bigger than the boot one (the console and fb0 are bound to the boot framebuffer's memory)

#define QSIZE          16
#define OFF_CMD        1024 // in the queue's page, after the rings
#define OFF_RESP       2048

#define CMD_RESOURCE_CREATE_2D      0x0101
#define CMD_SET_SCANOUT             0x0103
#define CMD_RESOURCE_FLUSH          0x0104
#define CMD_TRANSFER_TO_HOST_2D     0x0105
#define CMD_RESOURCE_ATTACH_BACKING 0x0106
#define FORMAT_B8G8R8X8             2   // the framebuffer's 32-bit xRGB, little endian
#define RESOURCE                    1
#define CURSOR_RESOURCE             2
#define FORMAT_B8G8R8A8             1
#define CMD_UPDATE_CURSOR           0x0300
#define CMD_MOVE_CURSOR             0x0301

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
    uint32_t vis_w, vis_h;         // what the scanout shows: the top left of it
    // the cursor queue (1): one command in flight, no answer buffer
    uint64_t cring_phys;
    uint8_t *cring;
    volatile uint16_t *cnotify;
    uint16_t cavail;
    uint64_t cursor_page[4];       // the cursor image's backing (64 * 64 * 4 bytes)
} gpu = { .lock = SPINLOCK_INIT, .wq = WAITQ_INIT };

static spinlock_t dirty_lock = SPINLOCK_INIT_LEVEL(LOCK_LEAF); // taken in kprintf (console_write)
static uint32_t dirty_lo = UINT32_MAX, dirty_hi; // rows [lo, hi) to send
static bool running;
static spinlock_t req_lock = SPINLOCK_INIT_LEVEL(LOCK_LEAF); // the requests below, and the cursor's state
static bool mode_pending;
static uint32_t mode_w, mode_h;
static int mode_result;
static bool cursor_upload;                 // a new image is in cursor_page
static int32_t cursor_hot_x, cursor_hot_y; // its hot spot
static bool cursor_have;                   // an image has been sent
static bool cursor_shown;
static int32_t cursor_x, cursor_y;
static bool cursor_moved;                  // the device has not seen cursor_x, cursor_y yet
static struct mutex queue_lock = MUTEX_INIT; // the control queue and its page: a command and its answer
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

// Sends the len-byte command at OFF_CMD, and data_len bytes at data_phys if there are any, and waits for the answer (at most
// resp_len bytes, at OFF_RESP): its type. queue_lock held, but not in a panic
static uint32_t send(uint32_t len, uint64_t data_phys, uint32_t data_len, uint32_t resp_len)
{
    struct gpu_hdr *resp = (struct gpu_hdr *)(gpu.ring + OFF_RESP);
    resp->type = 0;
    volatile struct virtq_desc *desc = (volatile struct virtq_desc *)gpu.ring;
    desc[0] = (struct virtq_desc){ gpu.ring_phys + OFF_CMD, len, VIRTQ_DESC_NEXT, data_len > 0 ? 2 : 1 };
    desc[1] = (struct virtq_desc){ gpu.ring_phys + OFF_RESP, resp_len, VIRTQ_DESC_WRITE, 0 };
    desc[2] = (struct virtq_desc){ data_phys, data_len, VIRTQ_DESC_NEXT, 1 };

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
            cpu_relax();
        return resp->type;
    }
    while (!gpu.done)
        wait_on(&gpu.wq, &gpu.lock);
    spin_unlock_irqrestore(&gpu.lock, flags);
    return resp->type;
}

static bool command(uint32_t len) { return send(len, 0, 0, sizeof(struct gpu_hdr)) == GPU_OK_NODATA; }

uint32_t gpu_command(const void *cmd, uint32_t len, uint64_t data_phys, uint32_t data_len, void *resp, uint32_t resp_len)
{
    kassert(len <= OFF_RESP - OFF_CMD && resp_len <= GPU_RESP_MAX);
    mutex_lock(&queue_lock);
    memcpy(gpu.ring + OFF_CMD, cmd, len);
    uint32_t type = send(len, data_phys, data_len, resp_len > sizeof(struct gpu_hdr) ? resp_len : sizeof(struct gpu_hdr));
    if (resp != NULL)
        memcpy(resp, gpu.ring + OFF_RESP, resp_len);
    mutex_unlock(&queue_lock);
    return type;
}

#define CMD(type, ...) ({ if (!panicking) mutex_lock(&queue_lock); __typeof__(type) *c_ = (void *)(gpu.ring + OFF_CMD); *c_ = (type){ __VA_ARGS__ }; \
                          bool ok_ = command(sizeof(*c_)); if (!panicking) mutex_unlock(&queue_lock); ok_; })

struct create   { struct gpu_hdr h; uint32_t resource, format, width, height; };
struct attach   { struct gpu_hdr h; uint32_t resource, entries; uint64_t addr; uint32_t len, pad; };
struct scanout  { struct gpu_hdr h; struct rect r; uint32_t scanout, resource; };
struct transfer { struct gpu_hdr h; struct rect r; uint64_t offset; uint32_t resource, pad; };
struct flush    { struct gpu_hdr h; struct rect r; uint32_t resource, pad; };

struct attach4  { struct gpu_hdr h; uint32_t resource, entries; struct { uint64_t addr; uint32_t len, pad; } e[4]; };
struct cursor_cmd { struct gpu_hdr h; struct { uint32_t scanout, x, y, pad; } pos; uint32_t resource, hot_x, hot_y, pad; };

// sends a cursor command if the device has taken the last; false if it is still busy (the caller
// tries again later: cursor_moved stays set). The queue's answer is nothing, so there is nothing to wait for.
static bool cursor_send(uint32_t type, int32_t x, int32_t y, uint32_t resource)
{
    if (*virtq_used_idx(gpu.cring) != gpu.cavail)
        return false;
    struct cursor_cmd *c = (struct cursor_cmd *)(gpu.cring + OFF_CMD);
    *c = (struct cursor_cmd){ .h = { .type = type }, .pos = { 0, (uint32_t)(x < 0 ? 0 : x), (uint32_t)(y < 0 ? 0 : y), 0 },
                              .resource = resource, .hot_x = (uint32_t)cursor_hot_x, .hot_y = (uint32_t)cursor_hot_y };
    volatile struct virtq_desc *desc = (volatile struct virtq_desc *)gpu.cring;
    desc[0] = (struct virtq_desc){ gpu.cring_phys + OFF_CMD, sizeof(*c), 0, 0 };
    virtq_avail_ring(gpu.cring)[gpu.cavail % QSIZE] = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *virtq_avail_idx(gpu.cring) = ++gpu.cavail;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *gpu.cnotify = 1; // queue 1
    return true;
}

int screen_cursor_move(int32_t x, int32_t y, bool visible)
{
    if (!__atomic_load_n(&running, __ATOMIC_ACQUIRE) || gpu.cnotify == NULL)
        return -ENODEV;
    uint64_t flags = spin_lock_irqsave(&req_lock);
    bool changed = visible != cursor_shown;
    cursor_x = x;
    cursor_y = y;
    cursor_shown = visible;
    if (cursor_have) // before an image is sent there is nothing to move; the flush thread sends it all then
        cursor_moved = !cursor_send(changed ? CMD_UPDATE_CURSOR : CMD_MOVE_CURSOR, x, y, visible ? CURSOR_RESOURCE : 0);
    spin_unlock_irqrestore(&req_lock, flags);
    return 0;
}

int screen_cursor_image(int32_t hot_x, int32_t hot_y, const uint32_t *pixels)
{
    if (!__atomic_load_n(&running, __ATOMIC_ACQUIRE) || gpu.cnotify == NULL)
        return -ENODEV;
    uint64_t flags = spin_lock_irqsave(&req_lock);
    for (int i = 0; i < 4; i++)
        memcpy(PHYS_TO_VIRT(gpu.cursor_page[i]), pixels + i * 1024, 4096);
    cursor_hot_x = hot_x;
    cursor_hot_y = hot_y;
    cursor_upload = true;
    spin_unlock_irqrestore(&req_lock, flags);
    return 0;
}

void screen_visible(uint32_t *width, uint32_t *height)
{
    struct limine_framebuffer *fb = console_framebuffer();
    bool gpu_on = __atomic_load_n(&running, __ATOMIC_ACQUIRE);
    *width = gpu_on ? gpu.vis_w : fb != NULL ? (uint32_t)fb->width : 0;
    *height = gpu_on ? gpu.vis_h : fb != NULL ? (uint32_t)fb->height : 0;
}

// asks the flush thread for a mode and waits for the answer
int screen_set_mode(uint32_t width, uint32_t height, bool wait)
{
    if (!__atomic_load_n(&running, __ATOMIC_ACQUIRE))
        return -ENODEV;
    if (width < 320 || height < 200 || width > gpu.width || height > gpu.height)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&req_lock);
    mode_w = width;
    mode_h = height;
    mode_pending = true;
    spin_unlock_irqrestore(&req_lock, flags);
    if (!wait)
        return 0;
    for (int tries = 0; tries < 500; tries++) // 1 s
    {
        timer_sleep_ms(2);
        flags = spin_lock_irqsave(&req_lock);
        bool pending = mode_pending;
        int result = mode_result;
        spin_unlock_irqrestore(&req_lock, flags);
        if (!pending)
            return result;
    }
    return -EIO;
}

static void flush_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        timer_sleep_ms(16);

        uint64_t rflags = spin_lock_irqsave(&req_lock);
        bool set_mode = mode_pending, upload = cursor_upload, move = cursor_moved;
        uint32_t mw = mode_w, mh = mode_h;
        cursor_upload = false;
        spin_unlock_irqrestore(&req_lock, rflags);
        if (set_mode)
        {
            bool ok = CMD(struct scanout, { .type = CMD_SET_SCANOUT }, { 0, 0, mw, mh }, 0, RESOURCE);
            rflags = spin_lock_irqsave(&req_lock);
            if (ok)
            {
                gpu.vis_w = mw;
                gpu.vis_h = mh;
            }
            mode_result = ok ? 0 : -EIO;
            mode_pending = false;
            spin_unlock_irqrestore(&req_lock, rflags);
            screen_changed(0, gpu.height);
        }
        if (upload)
        {
            struct rect cr = { 0, 0, CURSOR_SIZE, CURSOR_SIZE };
            bool ok = CMD(struct transfer, { .type = CMD_TRANSFER_TO_HOST_2D }, cr, 0, CURSOR_RESOURCE, 0);
            rflags = spin_lock_irqsave(&req_lock);
            if (ok)
                cursor_have = true;
            move = cursor_have;
            spin_unlock_irqrestore(&req_lock, rflags);
        }
        if (move)
        {
            // the new image, or a position the device missed: one update says both
            rflags = spin_lock_irqsave(&req_lock);
            if (cursor_send(CMD_UPDATE_CURSOR, cursor_x, cursor_y, cursor_shown ? CURSOR_RESOURCE : 0))
                cursor_moved = false;
            else
                cursor_moved = true;
            spin_unlock_irqrestore(&req_lock, rflags);
        }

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

// Where the firmware draws through virtio-gpu itself (aarch64's), it has no framebuffer to pass on: this is ours then
static void make_framebuffer(void)
{
    struct limine_framebuffer fb = { .width = 1280, .height = 800, .pitch = 1280 * 4, .bpp = 32, .memory_model = LIMINE_FRAMEBUFFER_RGB,
        .red_mask_size = 8, .red_mask_shift = 16, .green_mask_size = 8, .green_mask_shift = 8, .blue_mask_size = 8 };
    uint64_t phys = pmm_alloc_run((fb.pitch * fb.height + PAGE_SIZE - 1) / PAGE_SIZE);
    if (phys == 0)
        return;
    fb.address = PHYS_TO_VIRT(phys);
    console_init(&fb);
}

static int gpu_probe(struct pci_device *pd)
{
    if (console_framebuffer() == NULL)
        make_framebuffer();
    struct limine_framebuffer *fb = console_framebuffer();
    struct virtio vio;
    if (fb == NULL || fb->bpp != 32 || running)
        return -1;
    bool has_3d = virtio_start(pd, &vio, 1) == 0; // VIRTIO_GPU_F_VIRGL (QEMU: virtio-vga-gl or virtio-gpu-gl-pci)
    if ((!has_3d && virtio_start(pd, &vio, 0) < 0) || pci_enable_irq(pd, gpu_irq) < 0)
        return -1;

    gpu.ring_phys = pmm_alloc();
    gpu.ring = PHYS_TO_VIRT(gpu.ring_phys);
    gpu.notify = virtio_queue(&vio, 0, QSIZE, gpu.ring_phys); // the cursor queue (1) stays unused
    if (gpu.notify == NULL)
        return -1; // shortcut: the page and irq stay allocated
    gpu.cring_phys = pmm_alloc();
    gpu.cring = PHYS_TO_VIRT(gpu.cring_phys);
    gpu.cnotify = virtio_queue(&vio, 1, QSIZE, gpu.cring_phys); // NULL: no hardware cursor, wm draws it
    for (int i = 0; i < 4; i++)
        gpu.cursor_page[i] = pmm_alloc();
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

    gpu.vis_w = gpu.width;
    gpu.vis_h = gpu.height;
    if (gpu.cnotify)
    {
        bool ok = CMD(struct create, { .type = CMD_RESOURCE_CREATE_2D }, CURSOR_RESOURCE, FORMAT_B8G8R8A8, CURSOR_SIZE, CURSOR_SIZE);
        struct attach4 *a4 = (struct attach4 *)(gpu.ring + OFF_CMD); // (the create above used the same buffer)
        *a4 = (struct attach4){ .h = { .type = CMD_RESOURCE_ATTACH_BACKING }, .resource = CURSOR_RESOURCE, .entries = 4 };
        for (int i = 0; i < 4; i++)
            a4->e[i] = (typeof(a4->e[0])){ gpu.cursor_page[i], 4096, 0 };
        if (!ok || !command(sizeof(*a4)))
            gpu.cnotify = NULL; // the device refused: no hardware cursor
    }

    __atomic_store_n(&running, true, __ATOMIC_RELEASE);
    screen_changed(0, gpu.height);
    thread_create("gpu-flush", flush_thread, NULL, 0);
    kprintf("virtio-gpu: showing the %ux%u framebuffer%s\n", gpu.width, gpu.height, gpu.cnotify ? ", hardware cursor" : "");
    if (has_3d)
        gpu3d_init(*(volatile uint32_t *)(vio.device + 12)); // num_capsets
    return 0;
}

static const struct pci_id gpu_ids[] = { { 0x1af4, 0x1050, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver virtio_gpu_driver = { "virtio-gpu", gpu_ids, gpu_probe };
