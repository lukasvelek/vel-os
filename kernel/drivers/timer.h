#pragma once
#include <stdint.h>

void timer_init(uint32_t hz); // after apic_init
void timer_init_ap(void); // starts the timer on another cpu, same rate
uint64_t timer_ticks(void);
uint64_t timer_ns(void); // since boot; shortcut: tick resolution (10 ms), use the TSC for finer time
void timer_sleep_ms(uint64_t ms); // needs interrupts enabled