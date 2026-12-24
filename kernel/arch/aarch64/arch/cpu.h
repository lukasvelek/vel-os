#pragma once
#include <stdint.h>
#include <stdbool.h>

// The same functions as kernel/arch/x86_64/arch/cpu.h, for what shared code does with the cpu.

#define read_sysreg(r) ({ uint64_t v_; __asm__ volatile("mrs %0, " #r : "=r"(v_)); v_; })
#define write_sysreg(r, v) __asm__ volatile("msr " #r ", %0" : : "r"((uint64_t)(v)))
#define isb() __asm__ volatile("isb" : : : "memory")

__attribute__((noreturn)) static inline void halt(void)
{
    for (;;) __asm__ volatile("msr daifset, #2; wfi");
}

static inline void sti(void) { __asm__ volatile("msr daifclr, #2" : : : "memory"); }
static inline void cli(void) { __asm__ volatile("msr daifset, #2" : : : "memory"); }
static inline void wait_for_interrupt(void) { __asm__ volatile("wfi"); }
static inline void cpu_relax(void) { __asm__ volatile("yield"); }

static inline bool irqs_enabled(void) { return !(read_sysreg(daif) & (1 << 7)); }

// with interrupts off: turns them on and sleeps until one comes. A masked one ends wfi too, so none slips in between
static inline void irq_wait(void) { __asm__ volatile("dsb sy; wfi; msr daifclr, #2; isb" : : : "memory"); }

static inline uint64_t irq_save(void)
{
    uint64_t flags = read_sysreg(daif);
    cli();
    return flags;
}

static inline void irq_restore(uint64_t flags)
{
    if (!(flags & (1 << 7)))
        sti();
}

static inline uint64_t rdtsc(void) { return read_sysreg(cntvct_el0); } // a counter to tell durations apart with

// User memory is TTBR0's half, the kernel's TTBR1's. The kernel's own table has no user half: an empty one stands in.
void page_table_load(uint64_t phys);
uint64_t page_table_current(void);
void page_table_load_kernel(uint64_t phys); // on each cpu once: Limine's tables end here

// Every cpu drops its TLB entry for the page: the hardware tells the others
static inline void invlpg(uint64_t virt)
{
    __asm__ volatile("dsb ishst; tlbi vaae1is, %0; dsb ish; isb" : : "r"((virt >> 12) & 0xFFFFFFFFFFFULL) : "memory");
}

// shortcut: no PAN, so a stray kernel pointer into user memory is not caught as SMAP does; set PSTATE.PAN outside these
// two on cpus that have it (ARMv8.1)
extern bool smep_enabled, smap_enabled;
static inline void user_access_begin(void) {}
static inline void user_access_end(void) {}
int64_t user_copy(void *dst, const void *src, uint64_t len); // usercopy.S: 0, or -EFAULT

uint64_t random_u64(void); // RNDR if the cpu has it (percpu.c)

// A program sets its TLS pointer itself, so the scheduler reads it back
#define TLS_SET_BY_USER true
static inline void tls_set(uint64_t base) { write_sysreg(tpidr_el0, base); }
static inline uint64_t tls_get(void) { return read_sysreg(tpidr_el0); }

// PSCI, the firmware's calls (psci.c)
__attribute__((noreturn)) void machine_reset(void);
void machine_off(void); // returns if the firmware can't
void machine_test_exit(bool pass);
