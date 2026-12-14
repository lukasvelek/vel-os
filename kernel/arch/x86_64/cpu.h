#pragma once
#include <stdint.h>
#include <stdbool.h>

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outw(uint16_t port, uint16_t value)
{
    __asm__ volatile ("outw %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint16_t inw(uint16_t port)
{
    uint16_t value;
    __asm__ volatile ("inw %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outl(uint16_t port, uint32_t value)
{
    __asm__ volatile ("outl %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint32_t inl(uint16_t port)
{
    uint32_t value;
    __asm__ volatile ("inl %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

__attribute__((noreturn)) static inline void halt(void)
{
    for (;;) __asm__ volatile ("cli; hlt");
}

static inline void sti(void)
{
    __asm__ volatile ("sti");
}


// sleeps until the next interrupt
static inline void wait_for_interrupt(void)
{
    __asm__ volatile ("hlt");
}

// a write to unused port 0x80 takes long enough for old hardware like the PIC to settle
static inline void io_wait(void)
{
    outb(0x80, 0);
}

// drops this cpu's TLB entry for one page; other cpus need smp_tlb_shootdown
static inline void invlpg(uint64_t virt)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
}

static inline void cli(void)
{
    __asm__ volatile ("cli" : : : "memory");
}

// disables interrupts and returns the previous state for irq_restore
// on one cpu this is our lock: nothing can preempt code between the two calls
static inline uint64_t irq_save(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags)
{
    if (flags & (1 << 9)) // IF bit: interrupts were enabled before irq_save
        __asm__ volatile ("sti" : : : "memory");
}

static inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t value)
{
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
}

// Set by cpu_init (percpu.c) from CPUID; the same on every cpu.
extern bool smep_enabled; // the kernel can't run code in user pages
extern bool smap_enabled; // the kernel can't touch user pages outside user_access_begin/end

// Brackets kernel code that reads or writes user memory on purpose (SMAP's stac/clac, which
// fault on cpus without SMAP). The region may sleep: switch_context keeps each thread's AC flag.
static inline void user_access_begin(void)
{
    if (smap_enabled)
        __asm__ volatile ("stac" : : : "memory");
}

// Copies len bytes between kernel and checked user memory (usercopy.S): 0, or -EFAULT if a user
// page was unmapped since the check. Prefer it to a user_access_begin region, whose late fault
// can only kill the process.
int64_t user_copy(void *dst, const void *src, uint64_t len);

static inline void user_access_end(void)
{
    if (smap_enabled)
        __asm__ volatile ("clac" : : : "memory");
}

uint64_t random_u64(void); // RDRAND if the cpu has it (percpu.c)