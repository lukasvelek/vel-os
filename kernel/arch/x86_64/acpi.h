#pragma once
#include <stdint.h>

// Static ACPI tables (MADT, MCFG, ...). No AML: that comes with uACPI (M16).

struct sdt_header {
    char signature[4];
    uint32_t length;        // including this header
    uint8_t revision, checksum;
    char oem_id[6], oem_table_id[8];
    uint32_t oem_revision, creator_id, creator_revision;
} __attribute__((packed));

void acpi_init(uint64_t rsdp_phys);               // BSP, before anything calls acpi_find
struct sdt_header *acpi_find(const char sig[4]);  // the first table with that signature, mapped; NULL if none
