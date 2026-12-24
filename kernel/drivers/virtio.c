#include <stdint.h>
#include <stddef.h>
#include "drivers/virtio.h"
#include "core/kprintf.h"

#define CAP_VENDOR      0x09
#define CFG_COMMON      1
#define CFG_NOTIFY      2
#define CFG_DEVICE      4

// common configuration registers
#define C_DFSELECT      0x00
#define C_DF            0x04
#define C_GFSELECT      0x08
#define C_GF            0x0C
#define C_MSIX_CONFIG   0x10
#define C_STATUS        0x14
#define C_Q_SELECT      0x16
#define C_Q_SIZE        0x18
#define C_Q_MSIX        0x1A
#define C_Q_ENABLE      0x1C
#define C_Q_NOTIFY_OFF  0x1E
#define C_Q_DESC        0x20
#define C_Q_DRIVER      0x28
#define C_Q_DEVICE      0x30

#define S_ACKNOWLEDGE   1
#define S_DRIVER        2
#define S_DRIVER_OK     4
#define S_FEATURES_OK   8

#define NO_VECTOR       0xFFFF

#define reg16(v, off) (*(volatile uint16_t *)((v)->common + (off)))
#define reg32(v, off) (*(volatile uint32_t *)((v)->common + (off)))
#define reg64(v, off) (*(volatile uint64_t *)((v)->common + (off)))

// the BAR area a virtio capability points at
static volatile uint8_t *cap_area(struct pci_device *pd, uint8_t cap)
{
    volatile uint8_t *bar = pci_map_bar(pd, pci_read8(pd, cap + 4), NULL);
    return bar == NULL ? NULL : bar + pci_read32(pd, cap + 8);
}

int virtio_start(struct pci_device *pd, struct virtio *v, uint32_t features)
{
    *v = (struct virtio){ 0 };
    for (uint8_t cap = pci_find_cap(pd, CAP_VENDOR, 0); cap != 0; cap = pci_find_cap(pd, CAP_VENDOR, cap))
    {
        uint8_t type = pci_read8(pd, cap + 3);
        if (type == CFG_COMMON && v->common == NULL)
            v->common = cap_area(pd, cap);
        else if (type == CFG_NOTIFY && v->notify == NULL)
        {
            v->notify = cap_area(pd, cap);
            v->notify_mul = pci_read32(pd, cap + 16);
        }
        else if (type == CFG_DEVICE && v->device == NULL)
            v->device = cap_area(pd, cap);
    }
    if (v->common == NULL || v->notify == NULL || v->device == NULL)
        return -1;

    // reset, then the handshake of virtio 1.x section 3.1.1
    v->common[C_STATUS] = 0;
    while (v->common[C_STATUS] != 0)
        ;
    v->common[C_STATUS] = S_ACKNOWLEDGE | S_DRIVER;
    reg32(v, C_DFSELECT) = 1;
    if (!(reg32(v, C_DF) & 1)) // VIRTIO_F_VERSION_1 (bit 32)
        return -1;
    reg32(v, C_DFSELECT) = 0;
    if ((reg32(v, C_DF) & features) != features)
        return -1;
    reg32(v, C_GFSELECT) = 0;
    reg32(v, C_GF) = features;
    reg32(v, C_GFSELECT) = 1;
    reg32(v, C_GF) = 1;          // VERSION_1
    v->common[C_STATUS] = S_ACKNOWLEDGE | S_DRIVER | S_FEATURES_OK;
    if (!(v->common[C_STATUS] & S_FEATURES_OK))
        return -1;
    reg16(v, C_MSIX_CONFIG) = NO_VECTOR; // no interrupts for configuration changes
    return 0;
}

volatile uint16_t *virtio_queue(struct virtio *v, uint16_t q, uint16_t size, uint64_t ring_phys)
{
    kassert(size <= VIRTQ_MAX);
    return virtio_queue_at(v, q, size, ring_phys, ring_phys + VIRTQ_AVAIL, ring_phys + VIRTQ_USED);
}

volatile uint16_t *virtio_queue_at(struct virtio *v, uint16_t q, uint16_t size, uint64_t desc, uint64_t avail, uint64_t used)
{
    reg16(v, C_Q_SELECT) = q;
    if (reg16(v, C_Q_SIZE) < size)
        return NULL; // the largest queue it offers; QEMU offers 256
    reg16(v, C_Q_SIZE) = size;
    reg64(v, C_Q_DESC) = desc;
    reg64(v, C_Q_DRIVER) = avail;
    reg64(v, C_Q_DEVICE) = used;
    reg16(v, C_Q_MSIX) = 0; // MSI-X table entry 0, which pci_enable_irq set up
    if (reg16(v, C_Q_MSIX) != 0)
    {
        kprintf("virtio: device refused MSI-X vector 0 for queue %u\n", q);
        return NULL;
    }
    volatile uint16_t *notify = (volatile uint16_t *)(v->notify + reg16(v, C_Q_NOTIFY_OFF) * v->notify_mul);
    reg16(v, C_Q_ENABLE) = 1;
    return notify;
}

void virtio_ready(struct virtio *v)
{
    v->common[C_STATUS] = S_ACKNOWLEDGE | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK;
}
