#include <stddef.h>
#include <stdint.h>
#include "arch/trap.h"
#include "drivers/acpi.h"
#include "drivers/serial.h"
#include "drivers/tty.h"
#include "lib/string.h"
#include "mm/vmm.h"

// The PL011, where ACPI's SPCR table says the firmware's console is. What is written before that is known waits.

static volatile uint32_t *uart;
static uint32_t intid;
static char early[8192];
static size_t early_len;

void serial_init(void) {}

static void put(char c)
{
    while (uart[0x18 / 4] & (1 << 5)) // UARTFR.TXFF
        ;
    uart[0] = (uint8_t)c;
}

void serial_write(const char *buf, size_t len)
{
    for (size_t i = 0; i < len; i++)
    {
        if (uart == NULL)
        {
            if (early_len < sizeof(early))
                early[early_len++] = buf[i];
            continue;
        }
        if (buf[i] == '\n')
            put('\r');
        put(buf[i]);
    }
}

void serial_map(void)
{
    uint8_t *spcr = (uint8_t *)acpi_find("SPCR");
    if (spcr == NULL)
        return;
    uint64_t base;
    memcpy(&base, spcr + 44, 8);
    // 3: PL011, 0xD, 0xE: its subset without the modem lines
    if (spcr[40] != 0 || base == 0 || (spcr[36] != 3 && spcr[36] != 0x0D && spcr[36] != 0x0E))
        return;
    if (spcr[52] & (1 << 3)) // the GIC's
        memcpy(&intid, spcr + 54, 4);
    uart = vmm_map_phys(base, 0x1000, PTE_WRITE | PTE_PCD | PTE_PWT);
    serial_write(early, early_len);
}

static void serial_irq(void)
{
    for (int i = 0; i < 64 && !(uart[0x18 / 4] & (1 << 4)); i++) // UARTFR.RXFE
    {
        char c = (char)uart[0];
        tty_input(&console_tty, c == '\r' ? "\n" : c == 0x7F ? "\b" : &c, 1);
    }
    uart[0x44 / 4] = 1 << 4 | 1 << 6; // UARTICR
}

void serial_input_init(void)
{
    extern void irq_enable_line(uint32_t intid, int irq);
    if (uart == NULL || intid < 32)
        return;
    irq_register(IRQ_SERIAL, serial_irq);
    irq_enable_line(intid, IRQ_SERIAL);
    uart[0x38 / 4] |= 1 << 4 | 1 << 6; // UARTIMSC: a byte came, or a few and then a pause
}
