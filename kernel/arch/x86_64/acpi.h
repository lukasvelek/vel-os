#pragma once
#include <stdint.h>

#include <stdbool.h>

// Static ACPI tables (MADT, MCFG, ...) are parsed here; AML runs in uACPI (uacpi_port.c).

struct sdt_header {
    char signature[4];
    uint32_t length;        // including this header
    uint8_t revision, checksum;
    char oem_id[6], oem_table_id[8];
    uint32_t oem_revision, creator_id, creator_revision;
} __attribute__((packed));

void acpi_init(uint64_t rsdp_phys);               // BSP, before anything calls acpi_find
struct sdt_header *acpi_find(const char sig[4]);  // the first table with that signature, mapped; NULL if none
uint64_t acpi_rsdp_phys(void);

// uacpi_port.c. acpi_aml_init: after pci_init (AML reads PCI config space), with interrupts on;
// loads the namespace and enables the power button. false if the firmware's AML can't be used.
bool acpi_aml_init(void);
// both unmount the filesystems first, so call them from a thread, not an interrupt handler
__attribute__((noreturn)) void acpi_poweroff(void); // S5; panics if the machine stays on
__attribute__((noreturn)) void acpi_reboot(void);   // the FADT reset register, else the keyboard controller
