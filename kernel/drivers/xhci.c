#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "drivers/usb.h"
#include "drivers/timer.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

// xHCI: the devices plugged in at boot, on root ports or behind hubs, get an address and their
// configuration, and the first interface a class driver wants is handed to it.
// shortcut: no hot plug (port change events and hubs' status endpoints are ignored), no stall
// recovery (a halted endpoint stays halted); M26f adds them.

// capability registers
#define CAP_LENGTH   0x00
#define CAP_HCS1     0x04
#define CAP_HCS2     0x08
#define CAP_HCC1     0x10
#define CAP_DBOFF    0x14
#define CAP_RTSOFF   0x18
// operational registers
#define OP_USBCMD    0x00
#define OP_USBSTS    0x04
#define OP_CRCR      0x18
#define OP_DCBAAP    0x30
#define OP_CONFIG    0x38
#define OP_PORTSC(n) (0x400 + 0x10 * ((n) - 1))
#define CMD_RUN      (1u << 0)
#define CMD_RESET    (1u << 1)
#define CMD_INTE     (1u << 2)
#define STS_HALTED   (1u << 0)
#define STS_EINT     (1u << 3)
#define STS_PCD      (1u << 4)
#define STS_CNR      (1u << 11)
#define PORT_CCS     (1u << 0)
#define PORT_PED     (1u << 1)
#define PORT_PR      (1u << 4)
#define PORT_PP      (1u << 9)
#define PORT_PRC     (1u << 21)
#define PORT_CHANGES (0x7Fu << 17) // write-1-to-clear change bits
// interrupter 0, in the runtime registers
#define RT_IMAN      0x20
#define RT_ERSTSZ    0x28
#define RT_ERSTBA    0x30
#define RT_ERDP      0x38
#define IMAN_IP      (1u << 0)
#define IMAN_IE      (1u << 1)
#define ERDP_EHB     (1u << 3)

// TRBs
#define TRB_NORMAL   1
#define TRB_SETUP    2
#define TRB_DATA     3
#define TRB_STATUS   4
#define TRB_LINK     6
#define TRB_ENABLE_SLOT 9
#define TRB_ADDRESS  11
#define TRB_CONFIG_EP 12
#define TRB_EVALUATE 13
#define TRB_TRANSFER_EVENT 32
#define TRB_COMMAND_EVENT  33
#define TRB_TYPE(t)  ((uint32_t)(t) << 10)
#define TRB_TC       (1u << 1)  // link: toggle cycle
#define TRB_ISP      (1u << 2)  // event on a short packet
#define TRB_IOC      (1u << 5)
#define TRB_IDT      (1u << 6)  // setup: the 8 bytes are in the TRB
#define TRB_DIR_IN   (1u << 16)
#define CC_SUCCESS   1
#define CC_SHORT     13

#define RING_TRBS    256        // a page; the last one links back to the first

struct trb {
    uint64_t param;
    uint32_t status, control;
};

struct ring {
    uint64_t phys;
    volatile struct trb *trbs;
    uint32_t enq;
    uint32_t cycle;
    // the last TD queued (guarded by the controller's lock)
    bool done;
    uint8_t cc, slot;           // completion code; the slot an Enable Slot command got
    uint32_t residual;          // bytes not transferred
    // usb_poll: called for each report, then the TD is queued again
    void (*report)(void *arg, uint32_t len);
    void *arg;
    uint64_t buf;
    uint32_t len;
};

struct xhci;

struct usb_dev {
    struct xhci *x;
    uint8_t slot, port, speed;  // port: the root port it is reached through
    uint8_t depth;              // hubs between it and the root port
    uint32_t route;             // route string: the hub port of each tier, 4 bits each
    uint8_t tt_slot, tt_port;   // a low/full-speed device's nearest high-speed hub and its port
    char path[16];              // root port and hub ports for the log: "1.3.2"
    uint64_t in_phys;           // input context
    uint8_t *in;
    struct ring *ep[32];        // by DCI; 1 is endpoint 0
};

struct xhci {
    volatile uint8_t *cap, *op, *rt;
    volatile uint32_t *db;
    uint32_t csz;               // context size: 32 or 64 bytes
    uint32_t max_slots, max_ports;
    uint64_t *dcbaa;
    struct usb_dev **devs;      // by slot id
    struct ring cmd;
    volatile struct trb *events;
    uint64_t events_phys;
    uint32_t ev_deq, ev_cycle;
    spinlock_t lock;            // rings, completions, the event ring
    struct waitq wq;            // woken on every completion
};

#define MAX_CTRLS 4
static struct xhci *ctrls[MAX_CTRLS];
static int nctrls;
int usb_hubs;

static uint32_t rd32(volatile uint8_t *base, uint32_t off) { return *(volatile uint32_t *)(base + off); }
static void wr32(volatile uint8_t *base, uint32_t off, uint32_t v) { *(volatile uint32_t *)(base + off) = v; }
static void wr64(volatile uint8_t *base, uint32_t off, uint64_t v) // as two halves: not every controller takes 64-bit writes
{
    wr32(base, off, (uint32_t)v);
    wr32(base, off + 4, (uint32_t)(v >> 32));
}

static void ring_init(struct ring *r)
{
    *r = (struct ring){ .phys = pmm_alloc(), .cycle = 1 };
    r->trbs = PHYS_TO_VIRT(r->phys);
    r->trbs[RING_TRBS - 1].param = r->phys;
}

static struct ring *ring_new(void)
{
    struct ring *r = kmalloc(sizeof(*r));
    ring_init(r);
    return r;
}

// queues one TRB (the cycle bit last, which hands it to the controller). Caller holds the lock.
static void ring_push(struct ring *r, uint64_t param, uint32_t status, uint32_t control)
{
    volatile struct trb *t = &r->trbs[r->enq];
    t->param = param;
    t->status = status;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    t->control = control | r->cycle;
    if (++r->enq == RING_TRBS - 1)
    {
        r->trbs[RING_TRBS - 1].control = TRB_TYPE(TRB_LINK) | TRB_TC | r->cycle;
        r->enq = 0;
        r->cycle ^= 1;
    }
}

// rings doorbell db for target and sleeps until r's TD completes; its completion code.
// Called with the lock held (flags from spin_lock_irqsave), which it releases.
static uint8_t ring_wait(struct xhci *x, struct ring *r, uint32_t db, uint32_t target, uint64_t flags)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    x->db[db] = target;
    while (!r->done)
        wait_on(&x->wq, &x->lock);
    uint8_t cc = r->cc;
    spin_unlock_irqrestore(&x->lock, flags);
    return cc;
}

// shortcut: one command at a time, which holds while only boot-time enumeration issues them
static int command(struct xhci *x, uint64_t param, uint32_t control, uint8_t *slot)
{
    uint64_t flags = spin_lock_irqsave(&x->lock);
    x->cmd.done = false;
    ring_push(&x->cmd, param, 0, control);
    uint8_t cc = ring_wait(x, &x->cmd, 0, 0, flags);
    if (slot != NULL)
        *slot = x->cmd.slot;
    return cc == CC_SUCCESS ? 0 : -EIO;
}

static void handle_events(struct xhci *x)
{
    wr32(x->op, OP_USBSTS, STS_EINT | STS_PCD);
    wr32(x->rt, RT_IMAN, IMAN_IE | IMAN_IP);
    for (;;)
    {
        volatile struct trb *e = &x->events[x->ev_deq];
        uint32_t control = e->control;
        if ((control & 1) != x->ev_cycle)
            break;
        uint32_t type = (control >> 10) & 0x3F;
        uint8_t cc = e->status >> 24, slot = control >> 24;
        struct ring *r = NULL;
        if (type == TRB_COMMAND_EVENT)
            r = &x->cmd;
        else if (type == TRB_TRANSFER_EVENT && slot <= x->max_slots && x->devs[slot] != NULL)
            r = x->devs[slot]->ep[(control >> 16) & 0x1F];
        // anything else (port status changes) is ignored

        if (r != NULL && r->report != NULL)
        {
            if (cc == CC_SUCCESS || cc == CC_SHORT)
            {
                r->report(r->arg, r->len - (e->status & 0xFFFFFF));
                ring_push(r, r->buf, r->len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
                x->db[slot] = (control >> 16) & 0x1F;
            }
            else
                kprintf("xhci: slot %u stopped polling (completion code %u)\n", slot, cc);
        }
        else if (r != NULL)
        {
            r->cc = cc;
            r->slot = slot;
            r->residual = e->status & 0xFFFFFF;
            r->done = true;
        }

        if (++x->ev_deq == RING_TRBS)
        {
            x->ev_deq = 0;
            x->ev_cycle ^= 1;
        }
    }
    wr64(x->rt, RT_ERDP, (x->events_phys + x->ev_deq * sizeof(struct trb)) | ERDP_EHB);
    wake_all(&x->wq);
}

static void xhci_irq(void)
{
    for (int i = 0; i < nctrls; i++)
    {
        spin_lock(&ctrls[i]->lock);
        handle_events(ctrls[i]);
        spin_unlock(&ctrls[i]->lock);
    }
}

// --- transfers, for the class drivers (usb.h) ---

int usb_control(struct usb_dev *u, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                uint16_t len, uint64_t phys)
{
    struct xhci *x = u->x;
    struct ring *r = u->ep[1];
    bool in = type & 0x80;
    uint64_t setup = type | request << 8 | (uint32_t)value << 16 | (uint64_t)index << 32 | (uint64_t)len << 48;

    uint64_t flags = spin_lock_irqsave(&x->lock);
    r->done = false;
    ring_push(r, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (len == 0 ? 0 : in ? 3u << 16 : 2u << 16));
    if (len > 0)
        ring_push(r, phys, len, TRB_TYPE(TRB_DATA) | (in ? TRB_DIR_IN : 0));
    ring_push(r, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (len > 0 && in ? 0 : TRB_DIR_IN));
    // a stage that fails reports at once, so done can also mean an error before the status stage
    return ring_wait(x, r, u->slot, 1, flags) == CC_SUCCESS ? 0 : -EIO;
}

int64_t usb_bulk(struct usb_dev *u, int dci, uint64_t phys, uint32_t len)
{
    struct xhci *x = u->x;
    struct ring *r = u->ep[dci];
    uint64_t flags = spin_lock_irqsave(&x->lock);
    r->done = false;
    ring_push(r, phys, len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    uint8_t cc = ring_wait(x, r, u->slot, dci, flags);
    return cc == CC_SUCCESS || cc == CC_SHORT ? (int64_t)(len - r->residual) : -EIO;
}

void usb_poll(struct usb_dev *u, int dci, uint64_t phys, uint32_t len,
              void (*report)(void *arg, uint32_t len), void *arg)
{
    struct xhci *x = u->x;
    struct ring *r = u->ep[dci];
    uint64_t flags = spin_lock_irqsave(&x->lock);
    r->report = report;
    r->arg = arg;
    r->buf = phys;
    r->len = len;
    ring_push(r, phys, len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    x->db[u->slot] = dci;
    spin_unlock_irqrestore(&x->lock, flags);
}

// context n of the input context: 0 is the input control context, 1 the slot, 2 endpoint 0, ...
static uint32_t *in_ctx(struct usb_dev *u, int n)
{
    return (uint32_t *)(u->in + n * u->x->csz);
}

int usb_endpoint(struct usb_dev *u, const uint8_t *desc)
{
    uint8_t addr = desc[2], attr = desc[3] & 3, interval = desc[6];
    uint32_t mps = (desc[4] | desc[5] << 8) & 0x7FF;
    bool in = addr & 0x80;
    int dci = (addr & 0xF) * 2 + in;
    if (attr < 2 || dci < 2 || u->ep[dci] != NULL) // only bulk and interrupt
        return -EIO;

    uint32_t iv = 0; // interrupt: polls every 2^iv * 125 us
    if (attr == 3 && u->speed >= 3)
        iv = interval > 0 ? interval - 1 : 0;
    else if (attr == 3)
        for (iv = 3; iv < 10 && (1u << (iv - 2)) <= interval; iv++) // bInterval ms: iv = 3 + log2
            ;
    if (iv > 15)
        iv = 15;

    struct ring *r = ring_new();
    memset(u->in, 0, 33 * u->x->csz);
    in_ctx(u, 0)[1] = 1u << 0 | 1u << dci;          // add: the slot context and this endpoint
    uint32_t *slot = in_ctx(u, 1), *ep = in_ctx(u, 1 + dci);
    uint32_t *out = PHYS_TO_VIRT(u->x->dcbaa[u->slot]);
    memcpy(slot, out, 16);                          // the slot as the controller has it
    if ((slot[0] >> 27) < (uint32_t)dci)
        slot[0] = (slot[0] & ~(0x1Fu << 27)) | (uint32_t)dci << 27; // context entries
    ep[0] = iv << 16;
    ep[1] = 3u << 1 | (attr | (in ? 4u : 0)) << 3 | mps << 16; // 3 retries, endpoint type
    ep[2] = (uint32_t)r->phys | 1;                  // dequeue pointer, cycle state 1
    ep[3] = (uint32_t)(r->phys >> 32);
    ep[4] = mps | (attr == 3 ? mps << 16 : 0);      // average TRB length, max payload per interval
    if (command(u->x, u->in_phys, TRB_TYPE(TRB_CONFIG_EP) | (uint32_t)u->slot << 24, NULL) < 0)
    {
        pmm_free(r->phys);
        kfree(r);
        return -EIO;
    }
    u->ep[dci] = r;
    return dci;
}

// --- enumeration ---

static void hub_enumerate(struct usb_dev *h);

// appends "." (unless empty) and n to path, which has room for 5 tiers of hub ports
static void path_add(char *path, uint8_t n)
{
    size_t i = strlen(path);
    if (i > 0)
        path[i++] = '.';
    if (n >= 100)
        path[i++] = '0' + n / 100;
    if (n >= 10)
        path[i++] = '0' + n / 10 % 10;
    path[i++] = '0' + n % 10;
    path[i] = 0;
}

// a device on root port `port` (parent NULL) or on port `port` of hub parent
static void enumerate(struct xhci *x, struct usb_dev *parent, uint8_t port, uint8_t speed)
{
    struct usb_dev *u = kmalloc(sizeof(*u));
    *u = (struct usb_dev){ .x = x, .port = port, .speed = speed };
    if (parent != NULL)
    {
        memcpy(u->path, parent->path, sizeof(u->path));
        u->port = parent->port;
        u->depth = parent->depth + 1;
        u->route = parent->route | (uint32_t)port << (4 * parent->depth);
        u->tt_slot = parent->tt_slot;
        u->tt_port = parent->tt_port;
        if (parent->speed == 3 && speed < 3) // full or low speed behind a high-speed hub: its TT
        {
            u->tt_slot = parent->slot;
            u->tt_port = port;
        }
    }
    path_add(u->path, port);

    uint8_t slot;
    if (command(x, 0, TRB_TYPE(TRB_ENABLE_SLOT), &slot) < 0 || slot == 0 || slot > x->max_slots)
    {
        kprintf("xhci: port %s: no free device slot\n", u->path);
        kfree(u);
        return;
    }
    u->slot = slot;
    u->in_phys = pmm_alloc();
    u->in = PHYS_TO_VIRT(u->in_phys);
    u->ep[1] = ring_new();
    uint64_t out_phys = pmm_alloc(), buf_phys = pmm_alloc();
    uint8_t *buf = PHYS_TO_VIRT(buf_phys);
    x->dcbaa[slot] = out_phys;
    uint64_t flags = spin_lock_irqsave(&x->lock);
    x->devs[slot] = u;
    spin_unlock_irqrestore(&x->lock, flags);

    // endpoint 0's packet size, until the device descriptor says: full speed may be 8 to 64
    uint32_t mps = speed >= 4 ? 512 : speed == 3 ? 64 : 8;
    in_ctx(u, 0)[1] = 1u << 0 | 1u << 1;
    in_ctx(u, 1)[0] = u->route | (uint32_t)speed << 20 | 1u << 27;
    in_ctx(u, 1)[1] = (uint32_t)u->port << 16;
    in_ctx(u, 1)[2] = u->tt_slot | (uint32_t)u->tt_port << 8;
    uint32_t *ep0 = in_ctx(u, 2);
    ep0[1] = 3u << 1 | 4u << 3 | mps << 16;          // 3 retries, control
    ep0[2] = (uint32_t)u->ep[1]->phys | 1;
    ep0[3] = (uint32_t)(u->ep[1]->phys >> 32);
    ep0[4] = 8;
    const char *step = "address";
    if (command(x, u->in_phys, TRB_TYPE(TRB_ADDRESS) | (uint32_t)slot << 24, NULL) < 0)
        goto fail;

    step = "device descriptor";
    if (usb_control(u, 0x80, 6, 0x100, 0, 8, buf_phys) < 0)
        goto fail;
    if (speed < 4 && buf[7] != mps && buf[7] >= 8)
    {
        mps = buf[7];
        in_ctx(u, 0)[1] = 1u << 1;
        ep0[1] = 3u << 1 | 4u << 3 | mps << 16;
        if (command(x, u->in_phys, TRB_TYPE(TRB_EVALUATE) | (uint32_t)slot << 24, NULL) < 0)
            goto fail;
    }
    if (usb_control(u, 0x80, 6, 0x100, 0, 18, buf_phys) < 0)
        goto fail;
    uint16_t vendor = buf[8] | buf[9] << 8, product = buf[10] | buf[11] << 8;

    step = "configuration";
    if (usb_control(u, 0x80, 6, 0x200, 0, 9, buf_phys) < 0)
        goto fail;
    uint32_t total = buf[2] | buf[3] << 8;
    if (total > PAGE_SIZE)
        total = PAGE_SIZE;
    uint8_t config = buf[5];
    if (usb_control(u, 0x80, 6, 0x200, 0, total, buf_phys) < 0
        || usb_control(u, 0x00, 9, config, 0, 0, 0) < 0)
        goto fail;

    // the configuration stays in buf, which the class driver may keep reading during its probe
    const char *driver = "no driver";
    bool hub = false;
    const uint8_t *end = buf + total;
    for (const uint8_t *p = buf; p + 2 <= end && p[0] >= 2 && p + p[0] <= end; p += p[0])
        if (p[1] == 4 && p[0] >= 9)
        {
            if (p[5] == 9)
                hub = true, driver = "hub";
            else if (usb_hid_probe(u, p, end) == 0)
                driver = "hid";
            else if (usb_storage_probe(u, p, end) == 0)
                driver = "storage";
            else
                continue;
            break;
        }
    kprintf("usb: port %s: %04x:%04x, %s speed: %s\n", u->path, vendor, product,
            (const char *[]){ "?", "full", "low", "high", "super", "super+" }[speed <= 5 ? speed : 0], driver);
    pmm_free(buf_phys);
    if (hub)
        hub_enumerate(u);
    return; // shortcut: an unclaimed device keeps its slot and pages

fail:
    kprintf("xhci: port %s: %s failed\n", u->path, step);
    pmm_free(buf_phys); // shortcut: the slot stays enabled, with its rings and contexts
}

// hub class requests (USB 2.0 11.24, USB 3.2 10.16)
#define HUB_TO_HUB   0x20
#define HUB_TO_PORT  0x23
#define HUB_FROM_HUB 0xA0
#define HUB_FROM_PORT 0xA3
#define REQ_GET_STATUS 0
#define REQ_CLEAR_FEATURE 1
#define REQ_SET_FEATURE 3
#define REQ_GET_DESCRIPTOR 6
#define REQ_SET_HUB_DEPTH 12
#define F_PORT_RESET 4
#define F_PORT_POWER 8
#define F_C_PORT_CONNECTION 16
#define F_C_PORT_RESET 20
#define PS_CONNECTION (1u << 0)
#define PS_ENABLE     (1u << 1)
#define PS_LOW_SPEED  (1u << 9)  // USB 2 hubs only
#define PS_HIGH_SPEED (1u << 10)
#define PC_RESET      (1u << 4)  // in the change half

// a hub's port status (low 16 bits) and change bits (high 16), or 0 on failure
static uint32_t hub_port_status(struct usb_dev *h, uint8_t port, uint64_t phys)
{
    if (usb_control(h, HUB_FROM_PORT, REQ_GET_STATUS, 0, port, 4, phys) < 0)
        return 0;
    return *(volatile uint32_t *)PHYS_TO_VIRT(phys);
}

// tells the controller h is a hub, powers its ports and enumerates what is plugged into them
static void hub_enumerate(struct usb_dev *h)
{
    struct xhci *x = h->x;
    bool usb3 = h->speed >= 4;
    uint64_t phys = pmm_alloc();
    uint8_t *b = PHYS_TO_VIRT(phys);

    if (usb3 && usb_control(h, HUB_TO_HUB, REQ_SET_HUB_DEPTH, h->depth, 0, 0, 0) < 0)
        goto fail;
    if (usb_control(h, HUB_FROM_HUB, REQ_GET_DESCRIPTOR, usb3 ? 0x2A00 : 0x2900, 0, 16, phys) < 0)
        goto fail;
    uint8_t nports = b[2];
    uint32_t think = (b[3] >> 5) & 3, power_ms = b[5] * 2u;

    // the slot context's hub fields; a Configure Endpoint with only the slot added sets them
    memset(h->in, 0, 33 * x->csz);
    in_ctx(h, 0)[1] = 1u << 0;
    uint32_t *slot = in_ctx(h, 1);
    memcpy(slot, PHYS_TO_VIRT(x->dcbaa[h->slot]), 16);
    slot[0] |= 1u << 26;                                         // hub
    slot[1] = (slot[1] & 0x00FFFFFF) | (uint32_t)nports << 24;   // number of ports
    if (h->speed == 3)
        slot[2] = (slot[2] & ~(3u << 16)) | think << 16;         // TT think time
    if (command(x, h->in_phys, TRB_TYPE(TRB_CONFIG_EP) | (uint32_t)h->slot << 24, NULL) < 0)
        goto fail;

    for (uint8_t p = 1; p <= nports; p++)
        usb_control(h, HUB_TO_PORT, REQ_SET_FEATURE, F_PORT_POWER, p, 0, 0);
    timer_sleep_ms(power_ms + 100); // power good, then connects debounced

    for (uint8_t p = 1; p <= nports; p++)
    {
        if (!(hub_port_status(h, p, phys) & PS_CONNECTION))
            continue;
        if (h->depth >= 5 || p > 15) // the route string has 5 tiers of 4 bits
        {
            kprintf("xhci: port %s.%u: too deep in hubs, ignored\n", h->path, p);
            continue;
        }
        usb_control(h, HUB_TO_PORT, REQ_SET_FEATURE, F_PORT_RESET, p, 0, 0);
        uint32_t st = 0;
        for (int t = 0; t < 50 && !((st = hub_port_status(h, p, phys)) & PC_RESET << 16); t++)
            timer_sleep_ms(10);
        usb_control(h, HUB_TO_PORT, REQ_CLEAR_FEATURE, F_C_PORT_RESET, p, 0, 0);
        usb_control(h, HUB_TO_PORT, REQ_CLEAR_FEATURE, F_C_PORT_CONNECTION, p, 0, 0);
        if (!(st & PS_ENABLE))
        {
            kprintf("xhci: port %s.%u: reset failed\n", h->path, p);
            continue;
        }
        timer_sleep_ms(10); // reset recovery
        uint8_t speed = usb3 ? 4 : st & PS_LOW_SPEED ? 2 : st & PS_HIGH_SPEED ? 3 : 1;
        enumerate(x, h, p, speed);
    }
    usb_hubs++;
    pmm_free(phys);
    return;

fail:
    kprintf("xhci: port %s: hub setup failed\n", h->path);
    pmm_free(phys);
}

// resets a connected port; its speed once enabled, or 0
static uint8_t port_reset(struct xhci *x, uint8_t port)
{
    uint32_t sc = rd32(x->op, OP_PORTSC(port));
    if (!(sc & PORT_CCS))
        return 0;
    wr32(x->op, OP_PORTSC(port), (sc & ~(PORT_PED | PORT_CHANGES)) | PORT_PR);
    for (int t = 0; t < 50 && !(rd32(x->op, OP_PORTSC(port)) & PORT_PRC); t++)
        timer_sleep_ms(10);
    sc = rd32(x->op, OP_PORTSC(port));
    wr32(x->op, OP_PORTSC(port), (sc & ~(PORT_PED | PORT_CHANGES)) | PORT_PRC);
    if (!(sc & PORT_PED))
        return 0;
    timer_sleep_ms(10); // reset recovery
    return (sc >> 10) & 0xF;
}

// takes the controller from the firmware (USB legacy support capability), if it has it
static void bios_handoff(volatile uint8_t *cap)
{
    uint32_t off = (rd32(cap, CAP_HCC1) >> 16) << 2;
    while (off != 0)
    {
        uint32_t v = rd32(cap, off);
        if ((v & 0xFF) == 1)
        {
            wr32(cap, off, v | 1u << 24); // OS owned
            for (int t = 0; t < 100 && (rd32(cap, off) & 1u << 16); t++)
                timer_sleep_ms(10);
            return;
        }
        uint32_t next = (v >> 8) & 0xFF;
        off = next == 0 ? 0 : off + (next << 2);
    }
}

static bool wait_bits(volatile uint8_t *op, uint32_t reg, uint32_t mask, uint32_t want)
{
    for (int t = 0; t < 100; t++)
    {
        if ((rd32(op, reg) & mask) == want)
            return true;
        timer_sleep_ms(10);
    }
    return false;
}

static int xhci_probe(struct pci_device *pd)
{
    if (pd->prog_if != 0x30 || nctrls == MAX_CTRLS)
        return -1;
    volatile uint8_t *cap = pci_map_bar(pd, 0, NULL);
    if (cap == NULL)
        return -1;
    uint32_t hcc1 = rd32(cap, CAP_HCC1);
    if (!(hcc1 & 1))
    {
        kprintf("xhci: 32-bit only controller, not supported\n"); // shortcut: our pages may be above 4 GiB
        return -1;
    }
    bios_handoff(cap);

    struct xhci *x = kmalloc(sizeof(*x));
    *x = (struct xhci){ .cap = cap, .op = cap + *(volatile uint8_t *)(cap + CAP_LENGTH),
                        .rt = cap + (rd32(cap, CAP_RTSOFF) & ~0x1Fu), .lock = SPINLOCK_INIT };
    x->db = (volatile uint32_t *)(cap + (rd32(cap, CAP_DBOFF) & ~0x3u));
    x->csz = hcc1 & (1u << 2) ? 64 : 32;
    uint32_t hcs1 = rd32(cap, CAP_HCS1), hcs2 = rd32(cap, CAP_HCS2);
    x->max_slots = hcs1 & 0xFF;
    x->max_ports = hcs1 >> 24;

    wr32(x->op, OP_USBCMD, 0);
    if (!wait_bits(x->op, OP_USBSTS, STS_HALTED, STS_HALTED))
        goto fail;
    wr32(x->op, OP_USBCMD, CMD_RESET);
    if (!wait_bits(x->op, OP_USBCMD, CMD_RESET, 0) || !wait_bits(x->op, OP_USBSTS, STS_CNR, 0))
        goto fail;
    wr32(x->op, OP_CONFIG, x->max_slots);

    // device context base addresses (entry 0: the scratchpad buffers the controller asked for)
    uint64_t dcbaa_phys = pmm_alloc();
    x->dcbaa = PHYS_TO_VIRT(dcbaa_phys);
    uint32_t scratch = (hcs2 >> 27 & 0x1F) | (hcs2 >> 21 & 0x1F) << 5;
    if (scratch > 0)
    {
        uint64_t list_phys = pmm_alloc();
        uint64_t *list = PHYS_TO_VIRT(list_phys);
        for (uint32_t i = 0; i < scratch; i++)
            list[i] = pmm_alloc();
        x->dcbaa[0] = list_phys;
    }
    x->devs = kmalloc((x->max_slots + 1) * sizeof(*x->devs));
    memset(x->devs, 0, (x->max_slots + 1) * sizeof(*x->devs));
    wr64(x->op, OP_DCBAAP, dcbaa_phys);

    ring_init(&x->cmd);
    wr64(x->op, OP_CRCR, x->cmd.phys | 1);

    // one event ring segment, a page; its segment table in another
    x->events_phys = pmm_alloc();
    x->events = PHYS_TO_VIRT(x->events_phys);
    x->ev_cycle = 1;
    uint64_t erst_phys = pmm_alloc();
    uint64_t *erst = PHYS_TO_VIRT(erst_phys);
    erst[0] = x->events_phys;
    erst[1] = RING_TRBS;
    wr32(x->rt, RT_ERSTSZ, 1);
    wr64(x->rt, RT_ERDP, x->events_phys);
    wr64(x->rt, RT_ERSTBA, erst_phys);

    ctrls[nctrls++] = x; // before the irq: it may fire at once
    if (pci_enable_irq(pd, xhci_irq) < 0)
    {
        nctrls--;
        goto fail;
    }
    wr32(x->rt, RT_IMAN, IMAN_IE | IMAN_IP);
    wr32(x->op, OP_USBCMD, CMD_RUN | CMD_INTE);
    if (!wait_bits(x->op, OP_USBSTS, STS_HALTED, 0))
    {
        kprintf("xhci: controller did not start\n");
        return -1; // shortcut: stays in ctrls[] (the irq handler may still look at it), halted, with its pages
    }

    for (uint8_t p = 1; p <= x->max_ports; p++) // power, for controllers that switch it per port
    {
        uint32_t sc = rd32(x->op, OP_PORTSC(p));
        if (!(sc & PORT_PP))
            wr32(x->op, OP_PORTSC(p), (sc & ~(PORT_PED | PORT_CHANGES)) | PORT_PP);
    }
    timer_sleep_ms(100); // power good, connects seen and USB 3 links trained

    pd->priv = x;
    for (uint8_t p = 1; p <= x->max_ports; p++)
    {
        uint8_t speed = port_reset(x, p);
        if (speed != 0)
            enumerate(x, NULL, p, speed);
    }
    return 0;

fail:
    kprintf("xhci: controller did not start\n");
    kfree(x); // shortcut: pages already allocated stay allocated
    return -1;
}

static const struct pci_id xhci_ids[] = { { PCI_ANY, PCI_ANY, 0x0C, 0x03 }, { 0 } };
const struct pci_driver xhci_driver = { "xhci", xhci_ids, xhci_probe };
