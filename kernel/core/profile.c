// The kernel profiler (M45b): every timer interrupt records where its cpu was, and /proc/profile
// shows the functions those samples fall in, the busiest first. Writing to /proc/profile starts over.
// shortcut: samples only come with the timer, which (one-shot) fires at slice ends and sleepers'
// deadlines, so an idle cpu is barely sampled and short hot paths between ticks can be missed; a
// fixed-rate sampling timer (or perf counters' overflow NMI) if that skews a measurement
#include <stdint.h>
#include <stdbool.h>
#include "core/kprintf.h"
#include "core/profile.h"
#include "lib/string.h"
#include "mm/heap.h"

#define SAMPLES 16384 // a ring: the newest SAMPLES samples

static uint64_t samples[SAMPLES]; // the rip; 0: user mode
static uint64_t count;            // samples taken since the last reset

void profile_sample(uint64_t rip, bool user)
{
    uint64_t i = __atomic_fetch_add(&count, 1, __ATOMIC_RELAXED);
    samples[i % SAMPLES] = user ? 0 : rip;
}

void profile_reset(void)
{
    __atomic_store_n(&count, 0, __ATOMIC_RELAXED);
}

static void sort(uint64_t *a, uint64_t n) // shell sort: no recursion on the kernel stack
{
    for (uint64_t gap = n / 2; gap > 0; gap /= 2)
        for (uint64_t i = gap; i < n; i++)
            for (uint64_t j = i; j >= gap && a[j - gap] > a[j]; j -= gap)
            {
                uint64_t t = a[j];
                a[j] = a[j - gap];
                a[j - gap] = t;
            }
}

struct hit {
    const char *name; // NULL: user mode, or no symbol
    uint64_t addr;    // the function's start, or the rip without a symbol
    uint64_t n;
};

size_t profile_format(char *buf, size_t size)
{
    uint64_t total = __atomic_load_n(&count, __ATOMIC_RELAXED);
    uint64_t n = total < SAMPLES ? total : SAMPLES;
    uint64_t *s = kmalloc((n + 1) * sizeof(*s));
    memcpy(s, samples, n * sizeof(*s)); // racy against new samples: a few may be from after the read began
    sort(s, n);

    // one hit per function: sorted rips of one function are next to each other
    struct hit *hits = kmalloc((n + 1) * sizeof(*hits));
    uint64_t nhits = 0;
    for (uint64_t i = 0; i < n;)
    {
        uint64_t off = 0;
        const char *name = s[i] == 0 ? NULL : symbols_name(s[i], &off);
        uint64_t start = s[i] - off, j = i;
        while (j < n && (s[j] == s[j > i ? j - 1 : i] || (name != NULL && symbols_name(s[j], &off) == name)))
            j++;
        hits[nhits++] = (struct hit){ .name = name, .addr = s[i] == 0 ? 0 : start, .n = j - i };
        i = j;
    }
    for (uint64_t gap = nhits / 2; gap > 0; gap /= 2) // the busiest first
        for (uint64_t i = gap; i < nhits; i++)
            for (uint64_t j = i; j >= gap && hits[j - gap].n < hits[j].n; j -= gap)
            {
                struct hit t = hits[j];
                hits[j] = hits[j - gap];
                hits[j - gap] = t;
            }

    size_t len = ksnprintf(buf, size, "%lu samples\n", n);
    for (uint64_t i = 0; i < nhits && len < size; i++)
    {
        uint64_t tenths = hits[i].n * 1000 / n;
        if (hits[i].addr == 0)
            len += ksnprintf(buf + len, size - len, "%6lu %3lu.%lu%% (user)\n", hits[i].n, tenths / 10, tenths % 10);
        else if (hits[i].name != NULL)
            len += ksnprintf(buf + len, size - len, "%6lu %3lu.%lu%% %s\n", hits[i].n, tenths / 10, tenths % 10, hits[i].name);
        else
            len += ksnprintf(buf + len, size - len, "%6lu %3lu.%lu%% %lx\n", hits[i].n, tenths / 10, tenths % 10, hits[i].addr);
    }
    kfree(hits);
    kfree(s);
    return len;
}
