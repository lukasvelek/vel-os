#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>

#define MAX_CPUS 64 // cpu sets are one uint64_t bitmask

// Starts the other CPUs (application processors) and waits until all of them are
// running their idle loop. Call after sched_init, timer_init and syscall_init.
// Returns the number of CPUs, including the BSP.
uint32_t smp_init(struct limine_mp_response *mp);
void smp_spread_irqs(void); // device irqs over every cpu that is up (M45b)
uint32_t smp_boot_stacks(uint64_t *out); // the aps' stacks from limine (physical addresses in them), at most MAX_CPUS

void smp_reschedule(uint32_t cpu_id); // IPI: makes that cpu call schedule()

// Invalidates virt in the TLB of every cpu, waiting until all have done it.
// Any spinlock waiter with interrupts off must call smp_tlb_flush_pending() while it spins
// (spin_lock does), or a shootdown started by the lock's holder never finishes.
#define SMP_TLB_ALL UINT64_MAX // for smp_tlb_shootdown: every user entry (the cpu's whole TLB)
void smp_tlb_shootdown(uint64_t virt);
void smp_tlb_flush_pending(void); // also the TLB IPI handler

// For panic(): stops every other online cpu with an NMI. Returns false if another cpu
// is already panicking; that one will stop this cpu.
bool smp_stop_others(void);
void smp_nmi(void); // NMI handler: halts if a panic is under way, else returns
