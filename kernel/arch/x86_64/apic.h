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
// One-shot mode instead (M26b): IRQ_LAPIC_TIMER comes once, when armed. tsc_deadline: armed with
// lapic_timer_at_tsc (the TSC-deadline mode, CPUID.1:ECX[24]), else with lapic_timer_in.
void lapic_timer_oneshot_start(bool tsc_deadline);
void lapic_timer_at_tsc(uint64_t tsc); // when the TSC reaches tsc; 0 disarms
void lapic_timer_in(uint64_t ns);      // in about ns (at least one timer count); UINT64_MAX disarms
void lapic_send_ipi(uint32_t dest_lapic_id, uint8_t vector);
void lapic_send_nmi(uint32_t dest_lapic_id); // arrives even when the target has interrupts off
void ioapic_route(int isa_irq);    // delivers an ISA IRQ (0-15) to the BSP as vector IRQ_BASE + isa_irq
// delivers a PCI legacy interrupt line (gsi) to the BSP as irq; false if no IOAPIC has it
bool ioapic_route_pci(uint32_t gsi, int irq, bool level, bool active_low);
void apic_msi_message(int irq, uint64_t *addr, uint32_t *data); // what a device writes, and where, to raise irq
void apic_spread_irqs(const uint32_t *lapic_ids, uint32_t n); // device irqs round robin over these cpus
