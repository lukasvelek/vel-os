#include "arch/percpu.h"
#include "arch/cpu.h"
#include "arch/fpu.h"
#include "arch/pte.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

static struct cpu bsp;   // the CPU we booted on; smp_init allocates the others
bool smep_enabled = true; // the kernel's PTE_KERNEL_NX on every user page
bool smap_enabled;        // see user_access_begin
struct fpu_state fpu_default;

static uint64_t empty_root[512] __attribute__((aligned(4096))); // user half of what has none
static uint64_t kernel_root;

void page_table_load_raw(uint64_t ttbr0)
{
    __asm__ volatile("msr ttbr0_el1, %0; isb; tlbi aside1, xzr; dsb nsh; isb" : : "r"(ttbr0) : "memory"); // all but the kernel's
}

// shortcut: no ASIDs, so every switch of address space empties the TLB of the user's entries; number them when it shows
void page_table_load(uint64_t phys)
{
    page_table_load_raw(phys == kernel_root ? vmm_symbol_phys(empty_root) : phys);
}

uint64_t page_table_current(void)
{
    uint64_t t = read_sysreg(ttbr0_el1) & PTE_ADDR;
    return t == vmm_symbol_phys(empty_root) ? kernel_root : t;
}

void page_table_load_kernel(uint64_t phys)
{
    kernel_root = phys;
    // 48-bit addresses in both halves, 4 KiB pages, tables in cached shared memory; the physical size is the firmware's
    uint64_t tcr = (read_sysreg(tcr_el1) & (7ULL << 32)) | 16 | 1 << 8 | 1 << 10 | 3 << 12 | 16ULL << 16 | 1 << 24 | 1 << 26
                 | 3ULL << 28 | 2ULL << 30;
    __asm__ volatile("dsb ish" : : : "memory");
    write_sysreg(mair_el1, MAIR_VALUE); // type 0 is normal memory in Limine's too, which is all we run on here
    write_sysreg(tcr_el1, tcr);
    write_sysreg(ttbr0_el1, vmm_symbol_phys(empty_root));
    write_sysreg(ttbr1_el1, phys);
    __asm__ volatile("isb; tlbi vmalle1; dsb nsh; ic iallu; dsb nsh; isb" : : : "memory");
}

void code_sync(uint64_t phys)
{
    uint64_t ctr = read_sysreg(ctr_el0);
    uint64_t dline = 4ULL << ((ctr >> 16) & 15), iline = 4ULL << (ctr & 15);
    uint8_t *page = PHYS_TO_VIRT(phys);
    if (!(ctr & (1 << 28))) // IDC: not needed
        for (uint64_t i = 0; i < PAGE_SIZE; i += dline)
            __asm__ volatile("dc cvau, %0" : : "r"(page + i));
    __asm__ volatile("dsb ish");
    if (!(ctr & (1 << 29))) // DIC
        for (uint64_t i = 0; i < PAGE_SIZE; i += iline)
            __asm__ volatile("ic ivau, %0" : : "r"(page + i));
    __asm__ volatile("dsb ish; isb");
}

uint64_t random_u64(void)
{
    static uint64_t state;
    uint64_t v = 0, ok = 0;
    if ((read_sysreg(id_aa64isar0_el1) >> 60) != 0) // FEAT_RNG
        for (int i = 0; i < 10 && !ok; i++)
            __asm__ volatile("mrs %0, s3_3_c2_c4_0; cset %1, ne" : "=r"(v), "=r"(ok) : : "cc"); // RNDR
    // shortcut: without RNDR this is the counter through splitmix64, which an attacker can guess; take the firmware's
    // random numbers (EFI_RNG_PROTOCOL) or virtio-rng's when such a machine matters
    uint64_t z = __atomic_add_fetch(&state, read_sysreg(cntvct_el0) | 1, __ATOMIC_RELAXED) * 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31) ^ v;
}

void cpu_init(struct cpu *cpu, uint32_t id)
{
    cpu->self = cpu;
    cpu->id = id;
    cpu->emergency_top = (uint64_t)cpu->emergency_stack + sizeof(cpu->emergency_stack);
    cpu->mpidr = read_sysreg(mpidr_el1) & 0xFF00FFFFFFULL;
    write_sysreg(tpidr_el1, (uint64_t)cpu);
    write_sysreg(sp_el0, 0);
    write_sysreg(tpidr_el0, 0);
    write_sysreg(tpidrro_el0, 0);
    write_sysreg(cpacr_el1, 3 << 20);     // vector registers for everyone
    write_sysreg(cntkctl_el1, 1 << 1);    // programs may read the virtual counter
    write_sysreg(mdscr_el1, 0);
    // programs may flush caches for code they write, read the cache type, clear with dc zva; no W^X by hardware
    // (efi.c's pages are both), no alignment checks
    uint64_t sctlr = read_sysreg(sctlr_el1);
    sctlr |= 1 << 26 | 1 << 15 | 1 << 14 | 1 << 18 | 1 << 16;
    sctlr &= ~(1ULL << 19 | 1ULL << 1);
    write_sysreg(sctlr_el1, sctlr);
    isb();
}

void cpu_init_bsp(void)
{
    cpu_init(&bsp, 0);
}
