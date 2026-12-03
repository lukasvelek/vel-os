#include <stdint.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "core/kprintf.h"

// QEMU's "edu" teaching device (-device edu). Nothing uses it; binding it checks at boot that a
// device interrupt really arrives through MSI, which every later driver relies on.

#define EDU_IDENT  0x00 // 0xMMmm00ed: version and the magic 0xed
#define EDU_STATUS 0x24 // pending interrupt bits
#define EDU_RAISE  0x60 // write: sets these bits and interrupts
#define EDU_ACK    0x64 // write: clears these bits

static volatile uint32_t *regs;
static volatile uint32_t interrupts;

static void edu_irq(void)
{
    regs[EDU_ACK / 4] = regs[EDU_STATUS / 4];
    interrupts++;
}

static int edu_probe(struct pci_device *d)
{
    volatile uint32_t *r = pci_map_bar(d, 0, NULL);
    if (regs != NULL || r == NULL || (r[EDU_IDENT / 4] & 0xFF) != 0xED)
        return -1; // the irq handler serves one device only
    regs = r;

    int irq = pci_enable_irq(d, edu_irq);
    if (irq < 0)
        return -1;

    regs[EDU_RAISE / 4] = 1;
    for (int i = 0; i < 100 && interrupts == 0; i++)
        timer_sleep_ms(10);
    if (interrupts != 1 || regs[EDU_STATUS / 4] != 0)
    {
        kprintf("edu: no test interrupt through MSI\n");
        return -1;
    }
    kprintf("edu: test interrupt arrived through MSI (irq %d)\n", irq);
    return 0;
}

static const struct pci_id edu_ids[] = { { 0x1234, 0x11e8, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver edu_driver = { "edu", edu_ids, edu_probe };
