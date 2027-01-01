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

// xHCI: devices on root ports or behind hubs get an address and their configuration, and the
// first interface a class driver wants is handed to it. At boot every port is looked at; after
// that (M26f) the usb-hotplug thread does it for the ports that changed: root ports report
// through Port Status Change events, hubs through their status change endpoint. A halted
// (stalled) endpoint is reset and its transfer fails, so the next one works.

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
#define PORT_CSC     (1u << 17)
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
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS  11
#define TRB_CONFIG_EP 12
#define TRB_EVALUATE 13
#define TRB_RESET_EP 14
#define TRB_SET_DEQ  16
#define TRB_TRANSFER_EVENT 32
#define TRB_COMMAND_EVENT  33
#define TRB_PORT_STATUS_EVENT 34
#define TRB_TYPE(t)  ((uint32_t)(t) << 10)
#define TRB_TC       (1u << 1)  // link: toggle cycle
#define TRB_ISP      (1u << 2)  // event on a short packet
#define TRB_IOC      (1u << 5)
#define TRB_IDT      (1u << 6)  // setup: the 8 bytes are in the TRB
#define TRB_DIR_IN   (1u << 16)
#define CC_SUCCESS   1
#define CC_STALL     6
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
    bool gone;                  // unplugged: transfers fail at once (and ones waiting end)
    bool released;              // and the controller is done with its memory
    // hubs: the status change endpoint's descriptor, the ports that reported a change (bit n:
    // port n; set in IRQ context), and the device on each port
    uint8_t hub_ep[7];
    uint8_t nports;
    uint16_t changed;
    uint64_t status_phys;
    struct usb_dev *child[16];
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
    struct mutex cmd_lock;      // one command at a time (the command ring's TD bookkeeping)
    struct usb_dev **root;      // the device on each root port, by port number
    bool ready;                 // boot enumeration done: the hotplug thread may look at it
};

#define MAX_CTRLS 4
static struct xhci *ctrls[MAX_CTRLS];
static int nctrls;
int usb_hubs;

// the usb-hotplug thread sleeps until a port changes (any controller, any hub)
#define HUBS_MAX 32
static struct usb_dev *hubs[HUBS_MAX];
static int nhubs;
static spinlock_t hotplug_lock = SPINLOCK_INIT;
static struct waitq hotplug_wq = WAITQ_INIT;
static bool hotplug_pending;
static bool hotplug_started;

static void hotplug_notify(void) // any context
{
    uint64_t flags = spin_lock_irqsave(&hotplug_lock);
    hotplug_pending = true;
    wake_all(&hotplug_wq);
    spin_unlock_irqrestore(&hotplug_lock, flags);
}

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

static int command(struct xhci *x, uint64_t param, uint32_t control, uint8_t *slot)
{
    mutex_lock(&x->cmd_lock); // the hotplug thread and stall recovery in drivers' threads both issue them
    uint64_t flags = spin_lock_irqsave(&x->lock);
    x->cmd.done = false;
    ring_push(&x->cmd, param, 0, control);
    uint8_t cc = ring_wait(x, &x->cmd, 0, 0, flags);
    if (slot != NULL)
        *slot = x->cmd.slot;
    mutex_unlock(&x->cmd_lock);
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
        else if (type == TRB_PORT_STATUS_EVENT)
            hotplug_notify(); // the thread looks at every root port's change bits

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

static void recover(struct usb_dev *u, int dci);

int usb_control(struct usb_dev *u, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                uint16_t len, uint64_t phys)
{
    struct xhci *x = u->x;
    struct ring *r = u->ep[1];
    bool in = type & 0x80;
    uint64_t setup = type | request << 8 | (uint32_t)value << 16 | (uint64_t)index << 32 | (uint64_t)len << 48;

    uint64_t flags = spin_lock_irqsave(&x->lock);
    if (u->gone) // under the lock: detach frees the ring pages after it has set gone
    {
        spin_unlock_irqrestore(&x->lock, flags);
        return -EIO;
    }
    r->done = false;
    ring_push(r, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (len == 0 ? 0 : in ? 3u << 16 : 2u << 16));
    if (len > 0)
        ring_push(r, phys, len, TRB_TYPE(TRB_DATA) | (in ? TRB_DIR_IN : 0));
    ring_push(r, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (len > 0 && in ? 0 : TRB_DIR_IN));
    // a stage that fails reports at once, so done can also mean an error before the status stage
    uint8_t cc = ring_wait(x, r, u->slot, 1, flags);
    if (cc != CC_SUCCESS && cc != 0 && !u->gone)
        recover(u, 1); // a refused request (STALL) or a transaction error halts endpoint 0 too
    return cc == CC_SUCCESS ? 0 : -EIO;
}

int64_t usb_bulk(struct usb_dev *u, int dci, uint64_t phys, uint32_t len)
{
    struct xhci *x = u->x;
    struct ring *r = u->ep[dci];
    uint64_t flags = spin_lock_irqsave(&x->lock);
    if (u->gone)
    {
        spin_unlock_irqrestore(&x->lock, flags);
        return -EIO;
    }
    r->done = false;
    ring_push(r, phys, len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    uint8_t cc = ring_wait(x, r, u->slot, dci, flags);
    if (cc != CC_SUCCESS && cc != CC_SHORT && cc != 0 && !u->gone)
        recover(u, dci); // STALL, transaction errors and babble halt the endpoint
    return cc == CC_SUCCESS || cc == CC_SHORT ? (int64_t)(len - r->residual) : -EIO;
}

bool usb_gone(struct usb_dev *u)
{
    return __atomic_load_n(&u->released, __ATOMIC_ACQUIRE);
}

// a halted endpoint (it answered STALL): Reset Endpoint, then its dequeue pointer past what was
// queued (the rest of the failed TD), and for all but endpoint 0 the device's halt cleared too
// (xHCI 4.6.8, USB 2.0 9.4.5), so the next transfer works
static void recover(struct usb_dev *u, int dci)
{
    struct xhci *x = u->x;
    struct ring *r = u->ep[dci];
    uint32_t target = (uint32_t)u->slot << 24 | (uint32_t)dci << 16;
    command(x, 0, TRB_TYPE(TRB_RESET_EP) | target, NULL);
    uint64_t flags = spin_lock_irqsave(&x->lock);
    uint64_t deq = (r->phys + r->enq * sizeof(struct trb)) | r->cycle;
    spin_unlock_irqrestore(&x->lock, flags);
    command(x, deq, TRB_TYPE(TRB_SET_DEQ) | target, NULL);
    if (dci != 1) // CLEAR_FEATURE(ENDPOINT_HALT) to the endpoint's address
        usb_control(u, 0x02, 1, 0, (uint16_t)(dci / 2 | (dci & 1 ? 0x80 : 0)), 0, 0);
}

void usb_poll(struct usb_dev *u, int dci, uint64_t phys, uint32_t len,
              void (*report)(void *arg, uint32_t len), void *arg)
{
    struct xhci *x = u->x;
    struct ring *r = u->ep[dci];
    uint64_t flags = spin_lock_irqsave(&x->lock);
    if (u->gone)
    {
        spin_unlock_irqrestore(&x->lock, flags);
        return; // detach has freed, or will not free, nothing of this
    }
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

// a device on root port `port` (parent NULL) or on port `port` of hub parent; NULL if it failed
static struct usb_dev *enumerate(struct xhci *x, struct usb_dev *parent, uint8_t port, uint8_t speed)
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
        return NULL;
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
    // the first configuration, but of a network card's several the one with CDC-ECM (the first may be Windows' RNDIS)
    uint32_t total = 0;
    int configs = buf[4] == 2 ? buf[17] : 1;
    for (int c = 0; c < configs && c < 8; c++)
    {
        if (usb_control(u, 0x80, 6, (uint16_t)(0x200 | c), 0, 9, buf_phys) < 0)
            goto fail;
        total = buf[2] | buf[3] << 8;
        if (total > PAGE_SIZE)
            total = PAGE_SIZE;
        if (usb_control(u, 0x80, 6, (uint16_t)(0x200 | c), 0, total, buf_phys) < 0)
            goto fail;
        bool ecm = false;
        for (const uint8_t *p = buf; p + 9 <= buf + total && p[0] >= 2; p += p[0])
            ecm |= p[1] == 4 && p[5] == 2 && p[6] == 6;
        if (ecm)
            break;
        if (c == configs - 1 && c > 0) // none has it: the first after all
            configs = 1, c = -1;
    }
    if (total < 9 || usb_control(u, 0x00, 9, buf[5], 0, 0, 0) < 0)
        goto fail;

    // the configuration stays in buf, which the class driver may keep reading during its probe
    const char *driver = "no driver";
    bool hub = false;
    const uint8_t *end = buf + total;
    for (const uint8_t *p = buf; p + 2 <= end && p[0] >= 2 && p + p[0] <= end; p += p[0])
        if (p[1] == 4 && p[0] >= 9)
        {
            if (p[5] == 9)
            {
                hub = true, driver = "hub";
                // its status change endpoint: the interface's interrupt IN endpoint
                for (const uint8_t *e = p + p[0]; e + 7 <= end && e[0] >= 2 && e[1] != 4; e += e[0])
                    if (e[1] == 5 && e[0] >= 7 && (e[2] & 0x80) && (e[3] & 3) == 3)
                    {
                        memcpy(u->hub_ep, e, 7);
                        break;
                    }
            }
            else if (usb_hid_probe(u, p, end) == 0)
                driver = "hid";
            else if (usb_storage_probe(u, p, end) == 0)
                driver = "storage";
            else if (usb_net_probe(u, p, end) == 0)
                driver = "network";
            else
                continue;
            break;
        }
    kprintf("usb: port %s: %04x:%04x, %s speed: %s\n", u->path, vendor, product,
            (const char *[]){ "?", "full", "low", "high", "super", "super+" }[speed <= 5 ? speed : 0], driver);
    pmm_free(buf_phys);
    if (hub)
        hub_enumerate(u);
    return u; // shortcut: an unclaimed device keeps its slot and pages

fail:
    kprintf("xhci: port %s: %s failed\n", u->path, step);
    pmm_free(buf_phys); // shortcut: the slot stays enabled, with its rings and contexts
    return NULL;
}

// u was unplugged (and what was behind it, for a hub): its transfers fail from now on and its
// slot and pages are given back. shortcut: the class driver isn't told (a disk stays in the block
// device list, failing every request; the structs it holds are kept); tell the drivers when one needs it
static void detach(struct usb_dev *u)
{
    for (int p = 1; p < 16; p++)
        if (u->child[p] != NULL)
            detach(u->child[p]);
    struct xhci *x = u->x;
    uint64_t flags = spin_lock_irqsave(&x->lock);
    u->gone = true; // under the lock: transfers check it there before they touch a ring
    x->devs[u->slot] = NULL; // its events, if any still come, are dropped
    for (int i = 1; i < 32; i++) // a transfer waiting on it ends with an error (cc 0)
        if (u->ep[i] != NULL && u->ep[i]->report == NULL && !u->ep[i]->done)
        {
            u->ep[i]->cc = 0;
            u->ep[i]->done = true;
        }
    wake_all(&x->wq);
    spin_unlock_irqrestore(&x->lock, flags);
    command(x, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (uint32_t)u->slot << 24, NULL);
    // the controller is done with the slot: its pages go back. The structs stay, since the class
    // driver may still hold u (and its transfers fail on gone)
    pmm_free(x->dcbaa[u->slot]);
    x->dcbaa[u->slot] = 0;
    pmm_free(u->in_phys);
    for (int i = 1; i < 32; i++)
        if (u->ep[i] != NULL)
        {
            pmm_free(u->ep[i]->phys);
            if (u->ep[i]->report != NULL)
                pmm_free(u->ep[i]->buf); // usb_poll's buffer is the controller's from then on
        }
    __atomic_store_n(&u->released, true, __ATOMIC_RELEASE);
    kprintf("usb: port %s: unplugged\n", u->path);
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
#define PC_CONNECTION (1u << 0)  // in the change half
#define PC_RESET      (1u << 4)

// a hub's port status (low 16 bits) and change bits (high 16), or 0 on failure
static uint32_t hub_port_status(struct usb_dev *h, uint8_t port, uint64_t phys)
{
    if (usb_control(h, HUB_FROM_PORT, REQ_GET_STATUS, 0, port, 4, phys) < 0)
        return 0;
    return *(volatile uint32_t *)PHYS_TO_VIRT(phys);
}

// resets port p of hub h, which has something plugged in, and enumerates it; NULL if that failed
static struct usb_dev *hub_port_attach(struct usb_dev *h, uint8_t p, uint64_t phys)
{
    if (h->depth >= 5 || p > 15) // the route string has 5 tiers of 4 bits
    {
        kprintf("xhci: port %s.%u: too deep in hubs, ignored\n", h->path, p);
        return NULL;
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
        return NULL;
    }
    timer_sleep_ms(10); // reset recovery
    uint8_t speed = h->speed >= 4 ? 4 : st & PS_LOW_SPEED ? 2 : st & PS_HIGH_SPEED ? 3 : 1;
    return enumerate(h->x, h, p, speed);
}

// a hub's status change endpoint reported (IRQ context): bit n of the bitmap is port n
static void hub_report(void *arg, uint32_t len)
{
    struct usb_dev *h = arg;
    const volatile uint8_t *b = PHYS_TO_VIRT(h->status_phys);
    uint16_t bits = len > 0 ? b[0] : 0;
    if (len > 1)
        bits |= (uint16_t)(b[1] << 8);
    __atomic_fetch_or(&h->changed, bits & ~1u, __ATOMIC_RELAXED); // bit 0, the hub itself, isn't watched
    hotplug_notify();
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
    h->nports = nports > 15 ? 15 : nports;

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

    for (uint8_t p = 1; p <= h->nports; p++)
        usb_control(h, HUB_TO_PORT, REQ_SET_FEATURE, F_PORT_POWER, p, 0, 0);
    timer_sleep_ms(power_ms + 100); // power good, then connects debounced

    for (uint8_t p = 1; p <= h->nports; p++)
    {
        uint32_t st = hub_port_status(h, p, phys);
        usb_control(h, HUB_TO_PORT, REQ_CLEAR_FEATURE, F_C_PORT_CONNECTION, p, 0, 0); // so a later change reports
        if (st & PS_CONNECTION)
            h->child[p < 16 ? p : 0] = hub_port_attach(h, p, phys);
    }
    usb_hubs++;
    pmm_free(phys);

    // from now on its status change endpoint reports which ports change (hot plug)
    int dci = h->hub_ep[0] != 0 ? usb_endpoint(h, h->hub_ep) : -EIO;
    int n = __atomic_fetch_add(&nhubs, 1, __ATOMIC_RELAXED);
    if (dci < 0 || n >= HUBS_MAX)
    {
        kprintf("xhci: port %s: hub without a status change endpoint: no hot plug behind it\n", h->path);
        return;
    }
    h->status_phys = pmm_alloc();
    __atomic_store_n(&hubs[n], h, __ATOMIC_RELEASE);
    usb_poll(h, dci, h->status_phys, (uint32_t)(h->nports + 8) / 8, hub_report, h);
    return;

fail:
    kprintf("xhci: port %s: hub setup failed\n", h->path);
    pmm_free(phys);
}

// clears the port's change bits (one already set makes no event); its state after that: a change that comes between reading it
// and clearing is in no event, and a device plugged in there would never be seen
static uint32_t port_ack(struct xhci *x, uint8_t port)
{
    uint32_t sc = rd32(x->op, OP_PORTSC(port));
    wr32(x->op, OP_PORTSC(port), (sc & ~(PORT_PED | PORT_CHANGES)) | (sc & PORT_CHANGES));
    return rd32(x->op, OP_PORTSC(port));
}

// resets a connected port; its speed once enabled, or 0
static uint8_t port_reset(struct xhci *x, uint8_t port)
{
    uint32_t sc = port_ack(x, port);
    if (!(sc & PORT_CCS))
        return 0;
    wr32(x->op, OP_PORTSC(port), (sc & ~(PORT_PED | PORT_CHANGES)) | PORT_PR);
    for (int t = 0; t < 50 && !(rd32(x->op, OP_PORTSC(port)) & PORT_PRC); t++)
        timer_sleep_ms(10);
    sc = port_ack(x, port);
    if (!(sc & PORT_PED))
        return 0;
    timer_sleep_ms(10); // reset recovery
    return (sc >> 10) & 0xF;
}

// the root ports whose connection changed: a new device is enumerated, a gone one detached
static void hotplug_root(struct xhci *x)
{
    for (uint8_t p = 1; p <= x->max_ports; p++)
    {
        if (!(rd32(x->op, OP_PORTSC(p)) & PORT_CSC))
            continue;
        uint32_t sc = port_ack(x, p);
        if (x->root[p] != NULL) // gone, or unplugged and plugged in again since we looked
        {
            detach(x->root[p]);
            x->root[p] = NULL;
        }
        if ((sc & PORT_CCS) && x->root[p] == NULL)
        {
            timer_sleep_ms(100); // connect debounce (USB 2.0 7.1.7.3)
            uint8_t speed = port_reset(x, p);
            if (speed != 0)
                x->root[p] = enumerate(x, NULL, p, speed);
        }
    }
}

// the ports of hub h that reported a change
static void hotplug_hub(struct usb_dev *h)
{
    uint16_t changed = __atomic_exchange_n(&h->changed, 0, __ATOMIC_RELAXED);
    if (changed == 0 || h->gone)
        return;
    uint64_t phys = pmm_alloc();
    for (uint8_t p = 1; p <= h->nports; p++)
    {
        if (!(changed & (1u << p)))
            continue;
        uint32_t st = hub_port_status(h, p, phys);
        if (st == 0)
            continue; // the hub didn't answer: not the same as "nothing plugged in"
        // every change bit, or the endpoint reports the port again: connection, enable, suspend,
        // over-current, reset (USB 3 hubs refuse those they lack, which is harmless)
        for (uint16_t f = F_C_PORT_CONNECTION; f <= F_C_PORT_RESET; f++)
            if (st & 1u << (f - F_C_PORT_CONNECTION + 16))
                usb_control(h, HUB_TO_PORT, REQ_CLEAR_FEATURE, f, p, 0, 0);
        uint32_t now = hub_port_status(h, p, phys); // as port_ack: the state after the clearing
        if (now != 0)
            st = now | (st & PC_CONNECTION << 16);
        if (h->child[p] != NULL && (!(st & PS_CONNECTION) || (st & PC_CONNECTION << 16)))
        {
            detach(h->child[p]);
            h->child[p] = NULL;
        }
        if ((st & PS_CONNECTION) && h->child[p] == NULL)
        {
            timer_sleep_ms(100); // connect debounce
            h->child[p] = hub_port_attach(h, p, phys);
        }
    }
    pmm_free(phys);
}

static void hotplug_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        uint64_t flags = spin_lock_irqsave(&hotplug_lock);
        while (!hotplug_pending)
            wait_on(&hotplug_wq, &hotplug_lock);
        hotplug_pending = false;
        spin_unlock_irqrestore(&hotplug_lock, flags);

        for (int i = 0; i < nctrls; i++)
            if (__atomic_load_n(&ctrls[i]->ready, __ATOMIC_ACQUIRE))
                hotplug_root(ctrls[i]);
        int n = __atomic_load_n(&nhubs, __ATOMIC_RELAXED);
        for (int i = 0; i < n && i < HUBS_MAX; i++)
        {
            struct usb_dev *h = __atomic_load_n(&hubs[i], __ATOMIC_ACQUIRE);
            if (h != NULL)
                hotplug_hub(h);
        }
    }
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
                        .rt = cap + (rd32(cap, CAP_RTSOFF) & ~0x1Fu), .lock = SPINLOCK_INIT,
                        .cmd_lock = MUTEX_INIT };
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
    x->root = kmalloc((x->max_ports + 1) * sizeof(*x->root));
    memset(x->root, 0, (x->max_ports + 1) * sizeof(*x->root));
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
            x->root[p] = enumerate(x, NULL, p, speed);
    }
    __atomic_store_n(&x->ready, true, __ATOMIC_RELEASE);
    if (!hotplug_started) // probes run one at a time, at boot
    {
        hotplug_started = true;
        thread_create("usb-hotplug", hotplug_thread, NULL, 0);
    }
    hotplug_notify(); // anything plugged in while we enumerated
    return 0;

fail:
    kprintf("xhci: controller did not start\n");
    kfree(x); // shortcut: pages already allocated stay allocated
    return -1;
}

static const struct pci_id xhci_ids[] = { { PCI_ANY, PCI_ANY, 0x0C, 0x03 }, { 0 } };
const struct pci_driver xhci_driver = { "xhci", xhci_ids, xhci_probe };
