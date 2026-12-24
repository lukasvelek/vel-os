#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>
#include "arch/cpu.h"

#define MAX_CPUS 64 // cpu sets are one uint64_t bitmask

uint32_t smp_init(struct limine_mp_response *mp); // starts the other cpus; returns how many there are
void smp_spread_irqs(void);
uint32_t smp_boot_stacks(uint64_t *out);
void smp_reschedule(uint32_t cpu_id); // makes that cpu call schedule()

#define SMP_TLB_ALL UINT64_MAX
// The hardware tells every cpu; nobody has to answer an interrupt as on x86
static inline void smp_tlb_shootdown(uint64_t virt)
{
    if (virt != SMP_TLB_ALL)
        invlpg(virt);
    else
        __asm__ volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" : : : "memory");
}
static inline void smp_tlb_flush_pending(void) {}

bool smp_stop_others(void); // for panic(): false if another cpu is already panicking
void smp_stopped(void);     // the interrupt it sends
