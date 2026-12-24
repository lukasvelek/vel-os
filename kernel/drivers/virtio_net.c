#include <stdint.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "drivers/virtio.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "net/net.h"

// virtio-net over modern virtio-pci (device 1af4:1041; QEMU: disable-legacy=on). Queue 0
// receives into QSIZE buffers of 2 KiB, queue 1 sends from QSIZE more; every frame starts
// with a 12-byte virtio-net header (all zero: no offloads).

#define QSIZE    256 // a descriptor page; avail and used ring share a second one (M51b)
#define AVAIL    0
#define USED     1024
#define BUF_SIZE 2048
#define HDR_SIZE 12
#define F_MAC    (1 << 5) // the device config starts with the MAC address
#define RXQ      0
#define TXQ      1
#define AVAIL_F_NO_INTERRUPT 1
#define USED_F_NO_NOTIFY 1

// where a queue's rings are in their page
#define avail_flags(r)   ((volatile uint16_t *)((r) + AVAIL))
#define avail_idx(r)     ((volatile uint16_t *)((r) + AVAIL + 2))
#define avail_ring(r)    ((volatile uint16_t *)((r) + AVAIL + 4))
#define used_flags(r)    ((volatile uint16_t *)((r) + USED))
#define used_idx(r)      ((volatile uint16_t *)((r) + USED + 2))
#define used_elem(r, i)  ((volatile uint32_t *)((r) + USED + 4 + 8 * (i)))

struct vnet {
    struct nic nic;             // first, so a nic * is a vnet *
    spinlock_t lock;            // guards the queues; the irq handler takes it too
    struct waitq rx_wait;
    volatile struct virtq_desc *desc[2]; // the queues' descriptors (RXQ, TXQ)
    uint8_t *ring[2];           // and rings
    volatile uint16_t *notify[2];
    uint8_t *buf[2][QSIZE];     // buffer i belongs to descriptor i
    uint16_t avail[2];          // our next avail index
    uint16_t rx_seen;           // used entries of RXQ taken so far
};

static struct vnet *card; // the irq handler serves one card

static void vnet_irq(void)
{
    struct vnet *v = card;
    spin_lock(&v->lock);
    if (*used_idx(v->ring[RXQ]) != v->rx_seen)
    {
        *avail_flags(v->ring[RXQ]) = AVAIL_F_NO_INTERRUPT; // vnet_recv turns them on again once it has taken all
        wake_all(&v->rx_wait);
    }
    spin_unlock(&v->lock);
}

// puts descriptor id in queue q's avail ring and tells the device (lock held)
static void post(struct vnet *v, int q, uint16_t id)
{
    avail_ring(v->ring[q])[v->avail[q] % QSIZE] = id;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // descriptor visible before the index
    *avail_idx(v->ring[q]) = ++v->avail[q];
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!(*used_flags(v->ring[q]) & USED_F_NO_NOTIFY)) // it is at work on the queue already
        *v->notify[q] = q;
}

static size_t vnet_recv(struct nic *nic, void *frame)
{
    struct vnet *v = (struct vnet *)nic;
    uint64_t flags = spin_lock_irqsave(&v->lock);
    while (*used_idx(v->ring[RXQ]) == v->rx_seen)
    {
        *avail_flags(v->ring[RXQ]) = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (*used_idx(v->ring[RXQ]) == v->rx_seen) // none came in between
            wait_on(&v->rx_wait, &v->lock);
    }

    volatile uint32_t *e = used_elem(v->ring[RXQ], v->rx_seen % QSIZE);
    uint16_t id = e[0] % QSIZE;
    uint32_t len = e[1] < HDR_SIZE ? 0 : e[1] - HDR_SIZE;
    if (len > NIC_FRAME_MAX)
        len = NIC_FRAME_MAX;
    v->rx_seen++;
    memcpy(frame, v->buf[RXQ][id] + HDR_SIZE, len);
    post(v, RXQ, id); // the buffer is free again
    spin_unlock_irqrestore(&v->lock, flags);
    return len;
}

static int vnet_send(struct nic *nic, const void *frame, size_t len)
{
    struct vnet *v = (struct vnet *)nic;
    uint64_t flags = spin_lock_irqsave(&v->lock);
    // shortcut: assumes the device finishes sends in order (QEMU does, at once), so a slot is
    // free once fewer than QSIZE are outstanding; track free descriptors if a device reorders
    while ((uint16_t)(v->avail[TXQ] - *used_idx(v->ring[TXQ])) == QSIZE)
    {
        spin_unlock_irqrestore(&v->lock, flags);
        thread_yield();
        flags = spin_lock_irqsave(&v->lock);
    }

    uint16_t slot = v->avail[TXQ] % QSIZE;
    memset(v->buf[TXQ][slot], 0, HDR_SIZE);
    memcpy(v->buf[TXQ][slot] + HDR_SIZE, frame, len);
    v->desc[TXQ][slot].len = HDR_SIZE + len;
    post(v, TXQ, slot);
    spin_unlock_irqrestore(&v->lock, flags);
    return 0;
}

static int vnet_probe(struct pci_device *pd)
{
    struct virtio vio;
    if (card != NULL || virtio_start(pd, &vio, F_MAC) < 0)
        return -1;

    struct vnet *v = kmalloc(sizeof(*v));
    *v = (struct vnet){ .nic = { .driver = "virtio-net", .send = vnet_send, .recv = vnet_recv },
                        .lock = SPINLOCK_INIT, .rx_wait = WAITQ_INIT };
    for (int i = 0; i < 6; i++)
        v->nic.mac[i] = vio.device[i];

    uint64_t desc_phys[2], ring_phys[2];
    for (int q = 0; q < 2; q++)
    {
        ring_phys[q] = pmm_alloc();
        v->ring[q] = PHYS_TO_VIRT(ring_phys[q]);
        desc_phys[q] = pmm_alloc();
        volatile struct virtq_desc *desc = v->desc[q] = PHYS_TO_VIRT(desc_phys[q]);
        for (int i = 0; i < QSIZE; i += 2) // two buffers per page
        {
            uint64_t page = pmm_alloc();
            for (int k = 0; k < 2; k++)
            {
                v->buf[q][i + k] = (uint8_t *)PHYS_TO_VIRT(page) + k * BUF_SIZE;
                desc[i + k] = (struct virtq_desc){ page + k * BUF_SIZE, BUF_SIZE, q == RXQ ? VIRTQ_DESC_WRITE : 0, 0 };
            }
        }
    }
    *avail_flags(v->ring[TXQ]) = AVAIL_F_NO_INTERRUPT; // sends are reaped by vnet_send

    card = v; // before the irq can come
    if (pci_enable_irq(pd, vnet_irq) < 0
        || (v->notify[RXQ] = virtio_queue_at(&vio, RXQ, QSIZE, desc_phys[RXQ], ring_phys[RXQ] + AVAIL, ring_phys[RXQ] + USED)) == NULL
        || (v->notify[TXQ] = virtio_queue_at(&vio, TXQ, QSIZE, desc_phys[TXQ], ring_phys[TXQ] + AVAIL, ring_phys[TXQ] + USED)) == NULL)
    {
        card = NULL;
        return -1; // shortcut: the pages, the struct and the irq stay allocated
    }
    virtio_ready(&vio);

    uint64_t flags = spin_lock_irqsave(&v->lock);
    for (uint16_t i = 0; i < QSIZE; i++)
        post(v, RXQ, i); // every receive buffer to the device
    spin_unlock_irqrestore(&v->lock, flags);

    pd->priv = v;
    net_register(&v->nic);
    return 0;
}

static const struct pci_id vnet_ids[] = { { 0x1af4, 0x1041, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver virtio_net_driver = { "virtio-net", vnet_ids, vnet_probe };
