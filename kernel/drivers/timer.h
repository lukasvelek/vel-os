#pragma once
#include <stdint.h>

void timer_init(uint32_t hz); // after apic_init
uint64_t timer_ticks(void);
void timer_sleep_ms(uint64_t ms); // needs interrupts enabled