#pragma once
#include <stdint.h>
#include <stdbool.h>

// Local APIC (one per CPU: timer, EOI, IPIs) and IOAPIC (routes device IRQs),
// found through the ACPI MADT. They replace the legacy 8259 PIC and the PIT.

void apic_init(void);               // BSP only, after acpi_init: parses the MADT, turns off the PIC, then lapic_init()
void lapic_init(void);              // every CPU: enables its local APIC
uint32_t lapic_id(void);
void lapic_eoi(void);
void lapic_timer_start(uint32_t hz); // every CPU: periodic interrupt on IRQ_LAPIC_TIMER
void lapic_send_ipi(uint32_t dest_lapic_id, uint8_t vector);
void lapic_send_nmi(uint32_t dest_lapic_id); // arrives even when the target has interrupts off
void ioapic_route(int isa_irq);    // delivers an ISA IRQ (0-15) to the BSP as vector IRQ_BASE + isa_irq
// delivers a PCI legacy interrupt line (gsi) to the BSP as irq; false if no IOAPIC has it
bool ioapic_route_pci(uint32_t gsi, int irq, bool level, bool active_low);
void apic_msi_message(int irq, uint64_t *addr, uint32_t *data); // what a device writes, and where, to raise irq
