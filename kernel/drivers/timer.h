#pragma once
#include <stdint.h>

void timer_init(uint32_t hz); // after apic_init and acpi_init (calibrates the TSC against the HPET)
void timer_init_ap(void); // starts the timer on another cpu, same rate
uint64_t timer_ticks(void);
uint64_t timer_ns(void); // since timer_init, from the TSC (tick resolution if there is no HPET); any cpu, any context
void timer_sleep_ms(uint64_t ms); // needs interrupts enabled