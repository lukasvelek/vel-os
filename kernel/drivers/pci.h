#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/idt.h"

// PCI Express through ECAM (the ACPI MCFG table), and the driver registry.

struct pci_driver;

struct pci_device {
    uint16_t segment;
    uint8_t bus, dev, fn;
    uint16_t vendor, device;
    uint8_t class, subclass, prog_if;
    volatile uint8_t *cfg;              // this function's 4 KiB of config space
    const struct pci_driver *driver;    // NULL if none bound
    void *priv;                         // the driver's
    struct pci_device *parent;          // the bridge whose bus it is on; NULL on a root bus
    struct pci_device *next;
    int msi_irq;                        // its MSI or MSI-X irq; 0: none (pci_move_msi)
    uint8_t msi_cap;                    // MSI's capability; 0 with MSI-X
    volatile uint32_t *msix_entry;      // MSI-X table entry 0
};

#define PCI_ANY 0xFFFF

// A driver binds to a device whose vendor/device match, or whose class/subclass match
// (PCI_ANY matches anything). The id list ends with an all-zero entry.
struct pci_id {
    uint16_t vendor, device;
    uint16_t class, subclass;
};

struct pci_driver {
    const char *name;
    const struct pci_id *ids;
    int (*probe)(struct pci_device *dev); // 0 = bound; anything else and the next driver may try
};

void pci_init(void); // BSP, with interrupts on: finds every device, then binds drivers (list in pci.c)
struct pci_device *pci_devices(void); // the first device; follow ->next
void pci_move_msi(void); // every MSI again, to where apic_msi_message now sends it
// 4 KiB of config space for any address ECAM covers, present or not (absent: reads all ones); NULL if none
volatile uint8_t *pci_config(uint16_t segment, uint8_t bus, uint8_t dev, uint8_t fn);

uint8_t  pci_read8(struct pci_device *d, uint16_t off);
uint16_t pci_read16(struct pci_device *d, uint16_t off);
uint32_t pci_read32(struct pci_device *d, uint16_t off);
void pci_write16(struct pci_device *d, uint16_t off, uint16_t v);
void pci_write32(struct pci_device *d, uint16_t off, uint32_t v);

// offset in config space of the first capability id after offset after (0: from the start), or 0
uint8_t pci_find_cap(struct pci_device *d, uint8_t id, uint8_t after);

// maps memory BAR n uncached and turns on memory decoding and bus mastering;
// NULL for an I/O or missing BAR. *size may be NULL.
volatile void *pci_map_bar(struct pci_device *d, int n, uint64_t *size);

// gives the device an interrupt: MSI-X entry 0 if it has MSI-X, else MSI, else its legacy INTx
// line (level triggered: the handler must clear its device's cause). Returns the irq
// (handler already registered) or -1. With MSI, INTx is turned off; an INTx line only delivers
// once pci_route_intx (after acpi_aml_init) has looked it up in the ACPI _PRT.
int pci_enable_irq(struct pci_device *d, irq_handler_t handler);
void pci_route_intx(void);
