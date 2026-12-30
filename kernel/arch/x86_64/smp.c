#include <stdint.h>
#include <stdbool.h>
#include <limine.h>
#include "arch/smp.h"
#include "arch/apic.h"
#include "arch/cpu.h"
#include "arch/trap.h"
#include "arch/percpu.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "drivers/keyboard.h"
#include "drivers/timer.h"
#include "drivers/pci.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/vmm.h"
#include "mm/pmm.h"

static uint32_t lapic_ids[MAX_CPUS];       // by cpu id
static volatile uint64_t online;           // cpus that are up and take IPIs

static void set_online(uint32_t id)
{
    lapic_ids[id] = lapic_id();
    __atomic_fetch_or(&online, 1ULL << id, __ATOMIC_SEQ_CST);
}

// limine start here each ap here: 64-bit mode, interrupts off, on a limine stack (in the hhdm)
static uint64_t boot_stacks[MAX_CPUS]; // physical: where each ap's limine stack is (pmm_reclaim keeps them)

static void ap_main(struct limine_mp_info *info)
{
    // limine's page table don't map our heap, where this cpu's struct cpu lives
    page_table_load(vmm_kernel_pml4());

    struct cpu *cpu = (struct cpu *)info->extra_argument;
    boot_stacks[cpu->id] = (uint64_t)__builtin_frame_address(0) - hhdm_offset;

    cpu_init(cpu, cpu->id); // gdt, tss, gs base: locks and kprintf work from here on
    idt_load();
    syscall_init();
    lapic_init();
    sched_init_ap();
    timer_init_ap();

    kprintf("cpu %u online (LAPIC id %u)\n", cpu->id, info->lapic_id);
    set_online(cpu->id);

    sched_idle(); // this is now the cpu's idle thread
}

uint32_t smp_init(struct limine_mp_response *mp)
{
    irq_register(IRQ_RESCHEDULE, schedule);
    irq_register(IRQ_TLB_FLUSH, smp_tlb_flush_pending);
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
        if (info->lapic_id == mp->bsp_lapic_id)
            continue;

        // allocated here because the ap can't kmalloc before it has a struct cpu (locks need it)
        struct cpu *cpu = kmalloc(sizeof(*cpu));
        memset(cpu, 0, sizeof(*cpu));

        cpu->id = next_id++;
        info->extra_argument = (uint64_t)cpu;

        __atomic_store_n(&info->goto_address, ap_main, __ATOMIC_SEQ_CST); // the ap starts now
    }

    while ((uint32_t)__builtin_popcountll(__atomic_load_n(&online, __ATOMIC_ACQUIRE)) < next_id)
        cpu_relax();

    kprintf("smp: %u cpus online\n", next_id);
    return next_id;
}

void smp_reschedule(uint32_t cpu_id)
{
    if (online & (1ULL << cpu_id)) // not yet if it's still starting up
        lapic_send_ipi(lapic_ids[cpu_id], IRQ_BASE + IRQ_RESCHEDULE);
}

// ---- TLB shootdown ----

static spinlock_t tlb_lock = SPINLOCK_INIT_LEVEL(LOCK_TLB);  // one shootdown at a time
static volatile uint64_t tlb_addr;
static volatile uint64_t tlb_waiting;        // cpus that still have to flush tlb_addr

static void flush(uint64_t virt)
{
    if (virt != SMP_TLB_ALL) {
        invlpg(virt);
        return;
    }
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) : : "memory"); // every non-global entry
}

void smp_tlb_flush_pending(void)
{
    uint64_t me = 1ULL << this_cpu()->id;

    if (__atomic_load_n(&tlb_waiting, __ATOMIC_ACQUIRE) & me)
    {
        flush(tlb_addr);
        __atomic_fetch_and(&tlb_waiting, ~me, __ATOMIC_RELEASE);
    }
}

void smp_tlb_shootdown(uint64_t virt)
{
    flush(virt);

    uint64_t flags = spin_lock_irqsave(&tlb_lock);
    uint64_t others = online & ~(1ULL << this_cpu()->id);

    if (others != 0)
    {
        tlb_addr = virt;
        __atomic_store_n(&tlb_waiting, others, __ATOMIC_RELEASE);

        for (uint32_t id = 0; id < MAX_CPUS; id++)
            if (others & (1ULL << id))
                lapic_send_ipi(lapic_ids[id], IRQ_BASE + IRQ_TLB_FLUSH);

        while (__atomic_load_n(&tlb_waiting, __ATOMIC_ACQUIRE) != 0)
            cpu_relax();
    }

    spin_unlock_irqrestore(&tlb_lock, flags);
}

// ---- panic: stop everyone ----

static volatile bool panicking;
static volatile uint32_t stopped;           // cpus halted by the panic NMI

bool smp_stop_others(void)
{
    if (__atomic_exchange_n(&panicking, true, __ATOMIC_SEQ_CST))
        return false;

    uint64_t others = online & ~(1ULL << this_cpu()->id);

    for (uint32_t id = 0; id < MAX_CPUS; id++)
        if (others & (1ULL << id))
            lapic_send_nmi(lapic_ids[id]);

    // bounded: a wedged cpu must not keep the panic message from printing
    for (uint32_t i = 0; i < (1u << 26) && stopped < (uint32_t)__builtin_popcountll(others); i++)
        cpu_relax();

    return true;
}

// Doesn't use this_cpu(): the NMI may arrive where GS base is still the user's.
void smp_nmi(void)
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

void smp_spread_irqs(void)
{
    uint32_t ids[MAX_CPUS], n = 0;
    uint64_t up = __atomic_load_n(&online, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (up & (1ULL << i))
            ids[n++] = lapic_ids[i];
    apic_spread_irqs(ids, n);
    keyboard_poll(); // the i8042's interrupt is lost if it came while its pin was masked, and no other follows
    pci_move_msi();
}
