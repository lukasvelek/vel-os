#include <stdint.h>
#include <stddef.h>
#include "drivers/audio.h"
#include "core/syscall.h"
#include "core/process.h"
#include "core/kprintf.h"
#include "lib/string.h"
#include "mm/pmm.h"

static spinlock_t list_lock = SPINLOCK_INIT;
static struct audio_dev *devices;

void audio_register(struct audio_dev *d)
{
    d->lock = (spinlock_t)SPINLOCK_INIT;
    d->wq = (struct waitq)WAITQ_INIT;
    d->writer = (struct mutex)MUTEX_INIT;
    d->head = d->queued = d->fill = 0;
    d->played = 0;
    d->next = NULL;

    uint64_t flags = spin_lock_irqsave(&list_lock);
    struct audio_dev **p = &devices;
    while (*p != NULL)
        p = &(*p)->next;
    *p = d;
    spin_unlock_irqrestore(&list_lock, flags);
    kprintf("audio: %s plays 48 kHz 16-bit stereo%s\n", d->name, d == devices ? " (/dev/dsp)" : "");
}

struct audio_dev *audio_devices(void)
{
    return __atomic_load_n(&devices, __ATOMIC_ACQUIRE);
}

void audio_done(struct audio_dev *d)
{
    spin_lock(&d->lock);
    if (d->queued > 0)
    {
        // silence: a card that runs past the last full period (cyclic DMA) plays nothing old
        memset(PHYS_TO_VIRT(d->ring[d->head]), 0, AUDIO_PERIOD);
        d->head = (d->head + 1) % AUDIO_PERIODS;
        d->queued--;
        d->played++;
        wake_all(&d->wq);
    }
    spin_unlock(&d->lock);
}

// the period being filled is full: hand it to the driver. Holding d->writer.
static void queue_fill(struct audio_dev *d)
{
    uint64_t flags = spin_lock_irqsave(&d->lock);
    unsigned i = (d->head + d->queued) % AUDIO_PERIODS;
    d->queued++;
    spin_unlock_irqrestore(&d->lock, flags);
    d->fill = 0;
    d->play(d, i);
}

int64_t audio_write(struct audio_dev *d, const void *buf, uint64_t len, bool nonblock)
{
    uint64_t done = 0;
    int64_t err = 0;
    mutex_lock(&d->writer);
    while (done < len)
    {
        uint64_t flags = spin_lock_irqsave(&d->lock);
        while (d->queued == AUDIO_PERIODS && err == 0)
        {
            if (nonblock)
                err = -EAGAIN;
            else if (signal_pending())
                err = -EINTR;
            else
                wait_on(&d->wq, &d->lock);
        }
        unsigned i = (d->head + d->queued) % AUDIO_PERIODS;
        spin_unlock_irqrestore(&d->lock, flags);
        if (err != 0)
            break;

        // the period being filled is the driver's only once queue_fill hands it over
        uint64_t n = len - done < AUDIO_PERIOD - d->fill ? len - done : AUDIO_PERIOD - d->fill;
        memcpy((uint8_t *)PHYS_TO_VIRT(d->ring[i]) + d->fill, (const uint8_t *)buf + done, n);
        d->fill += n;
        done += n;
        if (d->fill == AUDIO_PERIOD)
            queue_fill(d);
    }
    mutex_unlock(&d->writer);
    return done > 0 ? (int64_t)done : err;
}

void audio_flush(struct audio_dev *d)
{
    mutex_lock(&d->writer);
    if (d->fill > 0) // then that period is not queued, so the ring has room for it
    {
        uint64_t flags = spin_lock_irqsave(&d->lock);
        unsigned i = (d->head + d->queued) % AUDIO_PERIODS;
        spin_unlock_irqrestore(&d->lock, flags);
        memset((uint8_t *)PHYS_TO_VIRT(d->ring[i]) + d->fill, 0, AUDIO_PERIOD - d->fill);
        queue_fill(d);
    }
    mutex_unlock(&d->writer);
}
