#include <stdint.h>
#include <stddef.h>
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "core/kprintf.h"

// Intel 82574 (e1000e), QEMU's default network card on q35.
// shortcut: no networking yet (M18). Binding it only checks that MSI-X works, by making the
// card raise a "link status change" interrupt; until then nothing else uses the card.

#define REG_ICR   0x00C0 // interrupt causes; reading clears them
#define REG_ICS   0x00C8 // write: raise these causes
#define REG_IMS   0x00D0 // write: enable these causes
#define REG_IMC   0x00D8 // write: disable these causes
#define REG_IVAR  0x00E4 // which MSI-X vector each cause uses
#define ICR_LSC   (1 << 2)
#define ICR_OTHER (1 << 24) // with MSI-X: any cause that isn't a queue's, like LSC
#define IVAR_OTHER_VECTOR0 (1 << 19) // "other" causes -> vector 0 (bit 19 = entry valid)

static volatile uint32_t *regs;
static volatile uint32_t interrupts;

static void e1000e_irq(void)
{
    (void)regs[REG_ICR / 4];
    interrupts++;
}

static int e1000e_probe(struct pci_device *d)
{
    volatile uint32_t *r = pci_map_bar(d, 0, NULL);
    if (regs != NULL || r == NULL)
        return -1; // the irq handler serves one card only
    regs = r;

    regs[REG_IMC / 4] = 0xFFFFFFFF;
    (void)regs[REG_ICR / 4];
    int irq = pci_enable_irq(d, e1000e_irq);
    if (irq < 0)
        return -1;

    regs[REG_IVAR / 4] = IVAR_OTHER_VECTOR0;
    regs[REG_IMS / 4] = ICR_LSC | ICR_OTHER;
    regs[REG_ICS / 4] = ICR_LSC;
    for (int i = 0; i < 100 && interrupts == 0; i++)
        timer_sleep_ms(10);
    regs[REG_IMC / 4] = 0xFFFFFFFF;

    if (interrupts == 0)
    {
        kprintf("e1000e: no test interrupt through MSI-X\n");
        return -1;
    }
    kprintf("e1000e: test interrupt arrived through MSI-X (irq %d)\n", irq);
    return 0;
}

static const struct pci_id e1000e_ids[] = { { 0x8086, 0x10d3, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver e1000e_driver = { "e1000e (MSI-X check only)", e1000e_ids, e1000e_probe };
