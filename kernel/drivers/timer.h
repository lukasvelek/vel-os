#pragma once
#include <stdint.h>

// With an HPET to calibrate the TSC against, the timer is one-shot (M26b): each cpu's fires when
// the scheduler last armed it (timer_arm). Without one it ticks hz times a second, as before.
void timer_init(uint32_t hz); // after irqchip_init and acpi_init (calibrates the TSC against the HPET)
void timer_init_ap(void); // starts the timer on another cpu
uint64_t timer_ticks(void); // 1/hz seconds since timer_init
uint64_t timer_slice_ns(void); // 1/hz seconds: how long a thread runs before another gets its turn
void timer_arm(uint64_t deadline); // this cpu's next timer interrupt at timer_ns() == deadline (UINT64_MAX: none); interrupts off
uint64_t timer_ns(void); // since timer_init, from the TSC (tick resolution if there is no HPET); any cpu, any context
void timer_sleep_ms(uint64_t ms); // sleeps (in a thread, holding no spinlock) for ms