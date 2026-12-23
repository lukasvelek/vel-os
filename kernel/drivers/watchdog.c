#include <stdint.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "core/kprintf.h"
#include "core/sched.h"

// The hardware watchdog of Intel's 6300ESB, which QEMU has too (-device i6300esb) (M51a): a timer that resets the machine
// unless a thread here starts it over. A kernel that hangs or panics stops doing that, and the machine is back within
// half a minute with nobody there. shortcut: it sees a dead kernel, not a dead service: those are vsvc's to restart

#define TIMER1   0x00 // two stages, one after the other, in units of 1/1024 s
#define TIMER2   0x04
#define RELOAD   0x0C // write 0x80, 0x86, then RELOAD_NOW
#define RELOAD_NOW (1 << 8)
#define CONFIG   0x60 // config space
#define LOCK     0x68
#define LOCK_ENABLE (1 << 1)

#define STAGE_S  15

static volatile uint8_t *regs;

static void unlock(void)
{
    *(volatile uint16_t *)(regs + RELOAD) = 0x80;
    *(volatile uint16_t *)(regs + RELOAD) = 0x86;
}

static void feed(void *arg)
{
    (void)arg;
    for (;;)
    {
        unlock();
        *(volatile uint16_t *)(regs + RELOAD) = RELOAD_NOW;
        timer_sleep_ms(5000);
    }
}

static int watchdog_probe(struct pci_device *d)
{
    volatile uint8_t *r = pci_map_bar(d, 0, NULL);
    if (regs != NULL || r == NULL)
        return -1;
    regs = r;
    pci_write16(d, CONFIG, 0x0003); // resets when the second stage ends, no interrupt after the first, the slow clock
    unlock();
    *(volatile uint32_t *)(regs + TIMER1) = STAGE_S * 1024;
    unlock();
    *(volatile uint32_t *)(regs + TIMER2) = STAGE_S * 1024;
    unlock();
    *(volatile uint16_t *)(regs + RELOAD) = RELOAD_NOW;
    d->cfg[LOCK] = LOCK_ENABLE; // a byte: the device takes no other size
    thread_create("watchdog", feed, NULL, 0);
    kprintf("watchdog: 6300ESB, resets the machine %d s after the kernel stops\n", 2 * STAGE_S);
    return 0;
}

static const struct pci_id watchdog_ids[] = { { 0x8086, 0x25ab, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver watchdog_driver = { "watchdog", watchdog_ids, watchdog_probe };
