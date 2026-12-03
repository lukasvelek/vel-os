#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/acpi.h"
#include "core/kprintf.h"
#include "lib/string.h"
#include "mm/vmm.h"

struct rsdp {
    char signature[8];      // "RSD PTR "
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;       // 0 = ACPI 1.0 (RSDT only), 2+ = has the XSDT
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
} __attribute__((packed));

static struct sdt_header *root; // the XSDT, or the RSDT on ACPI 1.0
static uint32_t entry_size;     // 8 in the XSDT, 4 in the RSDT
static uint64_t rsdp_phys_addr;

uint64_t acpi_rsdp_phys(void)
{
    return rsdp_phys_addr;
}

// ACPI tables can sit in memory the HHDM skips (e.g. reserved BIOS areas), so map them first.
// Same flags as the HHDM, so pages it already maps stay as they were.
static struct sdt_header *map_table(uint64_t phys)
{
    struct sdt_header *h = vmm_map_phys(phys, sizeof(*h), PTE_WRITE);
    return vmm_map_phys(phys, h->length, PTE_WRITE);
}

void acpi_init(uint64_t rsdp_phys)
{
    struct rsdp *rsdp = vmm_map_phys(rsdp_phys, sizeof(struct rsdp), PTE_WRITE);
    if (memcmp(rsdp->signature, "RSD PTR ", 8) != 0)
        panic("ACPI: bad RSDP signature");
    rsdp_phys_addr = rsdp_phys;

    bool xsdt = rsdp->revision >= 2 && rsdp->xsdt_address != 0;
    root = map_table(xsdt ? rsdp->xsdt_address : rsdp->rsdt_address);
    entry_size = xsdt ? 8 : 4;
}

struct sdt_header *acpi_find(const char sig[4])
{
    uint32_t count = (root->length - sizeof(*root)) / entry_size;
    uint8_t *entries = (uint8_t *)(root + 1);

    for (uint32_t i = 0; i < count; i++)
    {
        uint64_t phys = 0;
        memcpy(&phys, entries + i * entry_size, entry_size); // unaligned in the XSDT
        struct sdt_header *h = map_table(phys);
        if (memcmp(h->signature, sig, 4) == 0)
            return h;
    }
    return NULL;
}
