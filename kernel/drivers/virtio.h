#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "drivers/pci.h"

// Modern virtio-pci (virtio 1.x), shared by the virtio drivers: the handshake and split queues.
// Each queue is one page: descriptors at 0, the avail ring at 256, the used ring at 512
// (room for up to 16 entries).

#define VIRTQ_AVAIL 256
#define VIRTQ_USED  512
#define VIRTQ_MAX   16

#define VIRTQ_DESC_NEXT  1
#define VIRTQ_DESC_WRITE 2 // the device writes this buffer

struct virtq_desc { uint64_t addr; uint32_t len; uint16_t flags, next; };

#define virtq_avail_flags(ring) ((volatile uint16_t *)((uint8_t *)(ring) + VIRTQ_AVAIL))
#define virtq_avail_idx(ring)   ((volatile uint16_t *)((uint8_t *)(ring) + VIRTQ_AVAIL + 2))
#define virtq_avail_ring(ring)  ((volatile uint16_t *)((uint8_t *)(ring) + VIRTQ_AVAIL + 4))
#define virtq_used_idx(ring)    ((volatile uint16_t *)((uint8_t *)(ring) + VIRTQ_USED + 2))
// entry i of the used ring: the descriptor id, then the bytes the device wrote
#define virtq_used_elem(ring, i) ((volatile uint32_t *)((uint8_t *)(ring) + VIRTQ_USED + 4 + 8 * (i)))

struct virtio {
    volatile uint8_t *common, *device; // common and device-specific configuration
    volatile uint8_t *notify;
    uint32_t notify_mul;
};

// Finds the device's configuration, resets it and agrees on VERSION_1 plus features (bits
// 0-31), which the device must all offer. 0 or -1. Call pci_enable_irq after it.
int virtio_start(struct pci_device *pd, struct virtio *v, uint32_t features);
// Sets up queue q with size entries (<= VIRTQ_MAX) in the page at ring_phys, interrupting on
// MSI-X entry 0. Returns its notify register (write the queue number to it), or NULL.
volatile uint16_t *virtio_queue(struct virtio *v, uint16_t q, uint16_t size, uint64_t ring_phys);
// The same for a bigger queue, whose three parts lie where the driver says.
volatile uint16_t *virtio_queue_at(struct virtio *v, uint16_t q, uint16_t size, uint64_t desc, uint64_t avail, uint64_t used);
void virtio_ready(struct virtio *v); // the queues are set up: the device may start
