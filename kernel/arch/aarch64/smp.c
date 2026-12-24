#include <stdint.h>
#include <stdbool.h>
#include <limine.h>
#include "arch/percpu.h"
#include "arch/smp.h"
#include "arch/trap.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

static uint64_t mpidrs[MAX_CPUS];  // by cpu id
static volatile uint64_t online;   // cpus that are up and take interrupts from others
static uint64_t boot_stacks[MAX_CPUS]; // physical: where each cpu's limine stack is (pmm_reclaim keeps them)

static void set_online(uint32_t id)
{
    mpidrs[id] = this_cpu()->mpidr;
    __atomic_fetch_or(&online, 1ULL << id, __ATOMIC_SEQ_CST);
}

// every other cpu, from ap_start (vectors.S): interrupts off, on a limine stack (in the hhdm)
void ap_main(struct limine_mp_info *info)
{
    struct cpu *cpu = (struct cpu *)info->extra_argument;
    page_table_load_kernel(vmm_kernel_pml4()); // limine's tables don't map our heap, where cpu lives
    boot_stacks[cpu->id] = (uint64_t)__builtin_frame_address(0) - hhdm_offset;
    cpu_init(cpu, cpu->id);
    trap_init();
    irqchip_init_cpu();
    sched_init_ap();
    timer_init_ap();
    kprintf("cpu %u online (mpidr %lx)\n", cpu->id, cpu->mpidr);
    set_online(cpu->id);
    sched_idle();
}

uint32_t smp_init(struct limine_mp_response *mp)
{
    extern void ap_start(struct limine_mp_info *);
    irq_register(IRQ_RESCHEDULE, schedule);
    set_online(0);
    if (mp == NULL)
    {
        kprintf("SMP: limine gave no mp response, running on 1 cpu\n");
        return 1;
    }
    uint32_t next_id = 1;
    for (uint64_t i = 0; i < mp->cpu_count && next_id < MAX_CPUS; i++)
    {
        struct limine_mp_info *info = mp->cpus[i];
        if (info->mpidr == mp->bsp_mpidr)
            continue;
        struct cpu *cpu = kmalloc(sizeof(*cpu));
        memset(cpu, 0, sizeof(*cpu));
        cpu->id = next_id++;
        info->extra_argument = (uint64_t)cpu;
        __atomic_store_n(&info->goto_address, ap_start, __ATOMIC_SEQ_CST);
    }
    while ((uint32_t)__builtin_popcountll(__atomic_load_n(&online, __ATOMIC_ACQUIRE)) < next_id)
        cpu_relax();
    kprintf("smp: %u cpus online\n", next_id);
    return next_id;
}

void smp_reschedule(uint32_t cpu_id)
{
    if (online & (1ULL << cpu_id))
        irq_send(mpidrs[cpu_id], SGI_RESCHEDULE);
}

static volatile bool panicking;
static volatile uint32_t stopped;

// shortcut: an ordinary interrupt, so a cpu stuck with them off goes on; the GIC's pseudo-NMIs reach those too
bool smp_stop_others(void)
{
    if (__atomic_exchange_n(&panicking, true, __ATOMIC_SEQ_CST))
        return false;
    uint64_t others = online & ~(1ULL << this_cpu()->id);
    for (uint32_t id = 0; id < MAX_CPUS; id++)
        if (others & (1ULL << id))
            irq_send(mpidrs[id], SGI_STOP);
    for (uint32_t i = 0; i < (1u << 26) && stopped < (uint32_t)__builtin_popcountll(others); i++)
        cpu_relax();
    return true;
}

void smp_stopped(void)
{
    if (!panicking)
        return;
    __atomic_fetch_add(&stopped, 1, __ATOMIC_SEQ_CST);
    halt();
}

uint32_t smp_boot_stacks(uint64_t *out)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (boot_stacks[i] != 0)
            out[n++] = boot_stacks[i];
    return n;
}

void smp_spread_irqs(void) {} // shortcut: device interrupts stay on the first cpu (irq.c)
