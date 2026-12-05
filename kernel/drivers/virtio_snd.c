#include <stdint.h>
#include <stdbool.h>
#include "drivers/pci.h"
#include "drivers/virtio.h"
#include "drivers/audio.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "mm/pmm.h"

// virtio-sound (1af4:1059; QEMU: virtio-sound-pci), output stream 0 only. Set up once at boot
// (48 kHz S16 stereo, started); then each full period goes to the tx queue as a three-part
// transfer (header, the period's page, status) and is done when the device hands it back, which
// QEMU does once it has played it. Five transfers fit the 16-entry queue; later periods wait.

#define QSIZE     16
#define SLOTS     5     // transfers in flight: three descriptors each
#define Q_CONTROL 0
#define Q_TX      2
#define OFF_CMD   1024  // control queue page: request, then response
#define OFF_RESP  2048
#define OFF_XFER  1024  // tx queue page: the transfer header (stream 0), then one status per slot
#define OFF_STAT  1088

#define R_PCM_INFO       0x0100
#define R_PCM_SET_PARAMS 0x0101
#define R_PCM_PREPARE    0x0102
#define R_PCM_START      0x0104
#define S_OK             0x8000
#define FMT_S16          5
#define RATE_48000       7
#define DIR_OUTPUT       0

// packed: it follows the 4-byte response header, so its 64-bit fields are only 4-byte aligned
struct __attribute__((packed)) pcm_info { uint32_t hda_nid, features; uint64_t formats, rates; uint8_t direction, ch_min, ch_max, pad[5]; };

static struct {
    spinlock_t lock;        // guards everything below
    struct waitq wq;
    bool ctl_done;
    uint8_t *ctl, *tx;      // the queues' pages
    uint64_t ctl_phys, tx_phys;
    volatile uint16_t *ctl_notify, *tx_notify;
    uint16_t ctl_avail, ctl_seen, tx_avail, tx_seen;
    unsigned inflight;      // transfers the device has
    unsigned waiting, next; // periods played but not yet sent for want of a slot; the first of them
    struct audio_dev dev;
} snd = { .lock = SPINLOCK_INIT, .wq = WAITQ_INIT };

// hands period snd.next to the device in the next slot. Holding snd.lock, with a free slot.
static void send_period(void)
{
    unsigned slot = snd.tx_avail % SLOTS;
    volatile struct virtq_desc *desc = (volatile struct virtq_desc *)snd.tx + 3 * slot;
    desc[0] = (struct virtq_desc){ snd.tx_phys + OFF_XFER, 4, VIRTQ_DESC_NEXT, 3 * slot + 1 };
    desc[1] = (struct virtq_desc){ snd.dev.ring[snd.next], AUDIO_PERIOD, VIRTQ_DESC_NEXT, 3 * slot + 2 };
    desc[2] = (struct virtq_desc){ snd.tx_phys + OFF_STAT + 8 * slot, 8, VIRTQ_DESC_WRITE, 0 };
    virtq_avail_ring(snd.tx)[snd.tx_avail % QSIZE] = 3 * slot;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // descriptors visible before the index
    *virtq_avail_idx(snd.tx) = ++snd.tx_avail;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *snd.tx_notify = Q_TX;
    snd.next = (snd.next + 1) % AUDIO_PERIODS;
    snd.waiting--;
    snd.inflight++;
}

static void snd_play(struct audio_dev *d, unsigned i)
{
    (void)d;
    uint64_t flags = spin_lock_irqsave(&snd.lock);
    if (snd.waiting == 0)
        snd.next = i;
    snd.waiting++;
    if (snd.inflight < SLOTS)
        send_period();
    spin_unlock_irqrestore(&snd.lock, flags);
}

static void snd_irq(void)
{
    spin_lock(&snd.lock);
    if (*virtq_used_idx(snd.ctl) != snd.ctl_seen)
    {
        snd.ctl_seen = *virtq_used_idx(snd.ctl);
        snd.ctl_done = true;
        wake_all(&snd.wq);
    }
    // transfers come back in the order they were sent, each one a period played
    for (; snd.tx_seen != *virtq_used_idx(snd.tx); snd.tx_seen++)
    {
        snd.inflight--;
        audio_done(&snd.dev);
        if (snd.waiting > 0)
            send_period();
    }
    spin_unlock(&snd.lock);
}

// sends the len-byte request at OFF_CMD, waits for the resp_len-byte response; true if S_OK
static bool command(uint32_t len, uint32_t resp_len)
{
    volatile uint32_t *status = (volatile uint32_t *)(snd.ctl + OFF_RESP);
    *status = 0;
    volatile struct virtq_desc *desc = (volatile struct virtq_desc *)snd.ctl;
    desc[0] = (struct virtq_desc){ snd.ctl_phys + OFF_CMD, len, VIRTQ_DESC_NEXT, 1 };
    desc[1] = (struct virtq_desc){ snd.ctl_phys + OFF_RESP, resp_len, VIRTQ_DESC_WRITE, 0 };

    uint64_t flags = spin_lock_irqsave(&snd.lock);
    snd.ctl_done = false;
    virtq_avail_ring(snd.ctl)[snd.ctl_avail % QSIZE] = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *virtq_avail_idx(snd.ctl) = ++snd.ctl_avail;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *snd.ctl_notify = Q_CONTROL;
    while (!snd.ctl_done)
        wait_on(&snd.wq, &snd.lock);
    spin_unlock_irqrestore(&snd.lock, flags);
    return *status == S_OK;
}

#define CMD(resp_len, ...) ({ uint32_t c_[] = { __VA_ARGS__ }; \
    for (unsigned k_ = 0; k_ < sizeof(c_) / 4; k_++) ((uint32_t *)(snd.ctl + OFF_CMD))[k_] = c_[k_]; \
    command(sizeof(c_), resp_len); })

static int snd_probe(struct pci_device *pd)
{
    struct virtio vio;
    if (snd.ctl != NULL || virtio_start(pd, &vio, 0) < 0 || pci_enable_irq(pd, snd_irq) < 0)
        return -1;
    if (*(volatile uint32_t *)(vio.device + 4) == 0) // streams
        return -1;

    snd.ctl_phys = pmm_alloc();
    snd.tx_phys = pmm_alloc();
    snd.ctl = PHYS_TO_VIRT(snd.ctl_phys);
    snd.tx = PHYS_TO_VIRT(snd.tx_phys);
    snd.ctl_notify = virtio_queue(&vio, Q_CONTROL, QSIZE, snd.ctl_phys);
    snd.tx_notify = virtio_queue(&vio, Q_TX, QSIZE, snd.tx_phys);
    if (snd.ctl_notify == NULL || snd.tx_notify == NULL)
        return -1; // shortcut: the pages and irq stay allocated, and a second card can't bind
    virtio_ready(&vio);

    // stream 0 must be an output that takes our one format
    struct pcm_info *info = (struct pcm_info *)(snd.ctl + OFF_RESP + 4);
    if (!CMD(4 + sizeof(*info), R_PCM_INFO, 0, 1, sizeof(*info)) || info->direction != DIR_OUTPUT
        || !(info->formats & (1u << FMT_S16)) || !(info->rates & (1u << RATE_48000))
        || info->ch_min > 2 || info->ch_max < 2)
    {
        kprintf("virtio-snd: stream 0 is not a 48 kHz 16-bit stereo output\n");
        return -1;
    }
    // set params: stream, buffer bytes, period bytes, features, then channels, format, rate as bytes
    if (!CMD(4, R_PCM_SET_PARAMS, 0, AUDIO_PERIOD * AUDIO_PERIODS, AUDIO_PERIOD, 0, 2 | FMT_S16 << 8 | RATE_48000 << 16)
        || !CMD(4, R_PCM_PREPARE, 0) || !CMD(4, R_PCM_START, 0))
    {
        kprintf("virtio-snd: the device refused to start stream 0\n");
        return -1;
    }

    for (int i = 0; i < AUDIO_PERIODS; i++)
        snd.dev.ring[i] = pmm_alloc();
    snd.dev.name = "virtio-snd";
    snd.dev.play = snd_play;
    audio_register(&snd.dev);
    return 0;
}

static const struct pci_id snd_ids[] = { { 0x1af4, 0x1059, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver virtio_snd_driver = { "virtio-snd", snd_ids, snd_probe };
