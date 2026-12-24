#include "arch/percpu.h"
#include "arch/cpu.h"
#include "arch/fpu.h"

#define MSR_EFER           0xC0000080
#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102
#define EFER_NXE (1ULL << 11)
#define CR0_WP   (1ULL << 16)
#define CR4_SMEP (1ULL << 20)
#define CR4_SMAP (1ULL << 21)

static struct cpu bsp;   // the CPU we booted on; smp_init allocates the others

bool smep_enabled, smap_enabled;
static bool rdrand_supported, rdseed_supported;

static void cpuid(uint32_t leaf, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

// NX for data pages, write protection that holds in ring 0 too (W^X), and SMEP/SMAP if the cpu
// has them. Runs before kprintf works, so it can't complain; kmain logs what is on.
static void protection_init(void)
{
    uint32_t r[4];
    cpuid(0x80000001, r);
    if (r[3] & (1u << 20)) // Limine turns NX on already; the page tables have used PTE_NX since M4
        wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);
    cpuid(1, r);
    rdrand_supported = r[2] & (1u << 30);
    cpuid(7, r);
    rdseed_supported = r[1] & (1u << 18);
    smep_enabled = r[1] & (1u << 7);
    smap_enabled = r[1] & (1u << 20);
    // shortcut: no KPTI, retpolines, IBRS or STIBP (M46a: DESIGN.md has why); add them when untrusted users share a vulnerable cpu

    uint64_t cr0, cr4;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr0 |= CR0_WP;
    cr4 |= (smep_enabled ? CR4_SMEP : 0) | (smap_enabled ? CR4_SMAP : 0);
    __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0) : "memory");
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4) : "memory");
}

uint64_t random_u64(void)
{
    for (int i = 0; rdrand_supported && i < 10; i++) // RDRAND may run dry for a moment
    {
        uint64_t v;
        uint8_t ok;
        __asm__ volatile ("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
        if (ok)
        {
            // RDSEED (when the cpu has it) is mixed in: two independent hardware sources, so one
            // being weak does not make the result guessable
            for (int k = 0; rdseed_supported && k < 10; k++)
            {
                uint64_t s;
                __asm__ volatile ("rdseed %0; setc %1" : "=r"(s), "=qm"(ok));
                if (ok)
                    return v ^ s;
            }
            return v;
        }
    }

    // shortcut: without RDRAND this is the timestamp counter through splitmix64, which an
    // attacker can guess; seed a real generator (RTC, interrupt timing) if that matters
    static uint64_t state;
    uint64_t z = __atomic_add_fetch(&state, rdtsc() | 1, __ATOMIC_RELAXED) * 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

void cpu_init(struct cpu *cpu, uint32_t id)
{
    cpu->self = cpu;
    cpu->id = id;
    gdt_init(cpu);   // reloads the GS selector, which clears GS base, so set the base after
    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
    wrmsr(MSR_KERNEL_GS_BASE, 0);   // the user's GS base; swapgs exchanges the two
    wrmsr(0xC0000100, 0);           // FS base: threads start with 0, the scheduler keeps it in step
    fpu_init_cpu();
    protection_init();
}

void cpu_init_bsp(void)
{
    cpu_init(&bsp, 0);
}

void machine_reset(void)
{
    // the keyboard controller's reset line, then a triple fault
    outb(0x64, 0xFE);
    for (int i = 0; i < 100000; i++) // about a microsecond each
        io_wait();
    cli();
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) empty = { 0, 0 };
    __asm__ volatile ("lidt %0; int3" : : "m"(empty));
    halt();
}

void machine_test_exit(bool pass)
{
    outb(0xF4, pass ? 0 : 1); // QEMU exits with (value << 1) | 1
}
