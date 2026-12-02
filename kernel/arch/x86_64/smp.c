#include <stdint.h>
#include <limine.h>
#include "arch/x86_64/smp.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/percpu.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/vmm.h"

static uint32_t cpus_online = 1; // the bsp

// limine start here each ap here: 64-bit mode, interrupts off, on a limine stack (in the hhdm)
static void ap_main(struct limine_mp_info *info)
{
    // limine's page table don't map our heap, where this cpu's struct cpu lives
    __asm__ volatile ("mov %0, %%cr3" : : "r"(vmm_kernel_pml4()) : "memory");

    struct cpu *cpu = (struct cpu *)info->extra_argument;

    cpu_init(cpu, cpu->id); // gdt, tss, gs base: locks and kprintf work from here on
    idt_load();
    syscall_init();
    lapic_init();
    sched_init_ap();
    timer_init_ap();

    kprintf("cpu %u online (LAPIC id %u)\n", cpu->id, info->lapic_id);
    __atomic_fetch_add(&cpus_online, 1, __ATOMIC_RELEASE);

    sti();
    for (;;)
        wait_for_interrupt(); // this is now the cpu's idle thread
}

uint32_t smp_init(struct limine_mp_response *mp)
{
    if (mp == NULL)
    {
        kprintf("SMP: limine gave no mp response, running on 1 cpu\n");
        return 1;
    }

    uint32_t next_id = 1;
    for (uint64_t i = 0; i < mp->cpu_count; i++)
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

    while (__atomic_load_n(&cpus_online, __ATOMIC_ACQUIRE) < mp->cpu_count)
        __builtin_ia32_pause();
    
    kprintf("smp: %lu cpus online\n", mp->cpu_count);
    return (uint32_t)mp->cpu_count;
}