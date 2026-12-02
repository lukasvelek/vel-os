#pragma once
#include <stdint.h>

// Local APIC (one per CPU: timer, EOI, IPIs later) and IOAPIC (routes device IRQs),
// found through the ACPI MADT. They replace the legacy 8259 PIC and the PIT.

void apic_init(uint64_t rsdp_phys); // BSP only: parses the MADT, turns off the PIC, then lapic_init()
void lapic_init(void);              // every CPU: enables its local APIC
uint32_t lapic_id(void);
void lapic_eoi(void);
void lapic_timer_start(uint32_t hz); // every CPU: periodic interrupt on IRQ_LAPIC_TIMER
void ioapic_route(int isa_irq);     // delivers an ISA IRQ (0-15) to the BSP as vector IRQ_BASE + isa_irq