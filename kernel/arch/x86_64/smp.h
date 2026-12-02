#pragma once
#include <stdint.h>
#include <limine.h>

// Starts the other CPUs (application processors) and waits until all of them are
// running their idle loop. Call after sched_init, timer_init and syscall_init.
// Returns the number of CPUs, including the BSP.
uint32_t smp_init(struct limine_mp_response *mp);