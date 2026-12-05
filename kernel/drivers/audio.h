#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "core/spinlock.h"
#include "core/sched.h"

// Sound output (/dev/dsp). One format only: 48 kHz, 16-bit signed little-endian samples, two
// channels interleaved (left first). Each card plays from a ring of AUDIO_PERIODS one-page
// periods: writers fill them in ring order, the driver plays each full one and reports it done.

#define AUDIO_RATE    48000
#define AUDIO_FRAME   4     // bytes per frame: two 16-bit samples
#define AUDIO_PERIOD  4096  // bytes per period: one page, 1024 frames (21 ms)
#define AUDIO_PERIODS 8     // periods in the ring: 171 ms of sound ahead at most

struct audio_dev {
    const char *name;
    // Period i of the ring is full: play it after the ones before (they come in ring order).
    // Called from the writer's thread, no layer lock held; may not sleep.
    void (*play)(struct audio_dev *d, unsigned i);
    uint64_t ring[AUDIO_PERIODS]; // physical pages, allocated by the driver before audio_register

    // the layer's, set up by audio_register
    spinlock_t lock;     // guards head, queued and played
    struct waitq wq;     // writers waiting for a free period
    struct mutex writer; // one write at a time; guards fill
    unsigned head;       // the oldest period handed to play and not done yet
    unsigned queued;     // periods handed to play and not done; the one being filled is head + queued
    unsigned fill;       // bytes already in the period being filled
    uint64_t played;     // periods done since boot
    struct audio_dev *next;
};

// Publishes a card whose name, play and ring are filled in; the first one is /dev/dsp.
void audio_register(struct audio_dev *d);
// From the driver's IRQ (interrupts off): the oldest queued period has been played.
void audio_done(struct audio_dev *d);
struct audio_dev *audio_devices(void); // the registered cards, first registered first

// Copies len bytes of samples (buf: a checked user pointer, or kernel memory) into the ring.
// Waits for room unless nonblock; returns what fitted, -EAGAIN (nonblock) or -EINTR if nothing did.
int64_t audio_write(struct audio_dev *d, const void *buf, uint64_t len, bool nonblock);
// Pads the period being filled with silence and plays it (the end of a sound: close does this).
void audio_flush(struct audio_dev *d);
