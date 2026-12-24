#include <stdint.h>
#include <stddef.h>
#include "arch/x86_64/idt.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/apic.h"
#include "core/profile.h"
#include "core/kprintf.h"
#include "arch/x86_64/smp.h"
#include "core/sched.h"
#include "core/process.h"
#include "core/syscall_impl.h"
#include "core/syscall.h"
#include "mm/vmm.h"
#include "mm/uspace.h"
#include "fs/pcache.h"
#include "drivers/timer.h"

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;            // which TSS IST stack to use (0 = none)
    uint8_t type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed));

struct idtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

_Static_assert(sizeof(struct idt_entry) == 16, "IDT entry must be 16 bytes");
_Static_assert(sizeof(struct interrupt_frame) == 22 * 8, "must match isr.S");

static struct idt_entry idt[256];

#define STUB_COUNT (IRQ_BASE + IRQ_COUNT)
extern const uint64_t isr_stub_table[STUB_COUNT]; // defined in isr.S
extern const char isr255[];
extern const char int80_entry[]; // usermode.S

static void idt_set(int vector, uint64_t handler, uint8_t ist)
{
    idt[vector] = (struct idt_entry){
        .offset_low     = handler & 0xFFFF,
        .selector       = GDT_KERNEL_CODE,
        .ist            = ist,
        .type_attr      = 0x8E, // present, ring 0, 64-bit interrupt gate (interrupts off on entry)
        .offset_mid     = (handler >> 16) & 0xFFFF,
        .offset_high    = handler >> 32,
        .zero           = 0,
    };
}

void idt_init(void)
{
    // double fault and NMI run on IST1: an NMI can arrive in syscall_entry before it has switched
    // off the user stack. They can share it because both end in halt().
    for (int i = 0; i < STUB_COUNT; i++)
        idt_set(i, isr_stub_table[i], i == 8 || i == 2 ? 1 : 0);

    idt[3].type_attr = 0xEE; // int3 is a debugger's breakpoint: ring 3 may raise it (M62)

    idt_set(SPURIOUS_VECTOR, (uint64_t)isr255, 0);
    idt_set(0x80, (uint64_t)int80_entry, 0); // 32-bit Linux programs' system calls (M50b)
    idt[0x80].type_attr = 0xEE;

    idt_load();
}

void idt_load(void)
{
    struct idtr idtr = { sizeof(idt) - 1, (uint64_t)idt };

    __asm__ volatile ("lidt %0" : : "m"(idtr));
}

static const char *const exception_names[32] = {
    "Divide error", "Debug", "NMI", "Breakpoint",
    "Overflow", "Bound range exceeded", "Invalid opcode", "Device not available",
    "Double fault", "Coprocessor segment overrun", "Invalid TSS", "Segment not present",
    "Stack-segment fault", "General protection fault", "Page fault", "Reserved",
    "x87 floating-point error", "Alignment check", "Machine check", "SIMD floating-point error",
    "Virtualization exception", "Control protection exception", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Hypervisor injection exception", "VMM communication exception", "Security exception", "Reserved",
};

static irq_handler_t irq_handlers[IRQ_COUNT];

void irq_register(int irq, irq_handler_t handler)
{
    irq_handlers[irq] = handler;
    if (irq < 16)
        ioapic_route(irq);
}

int irq_alloc(irq_handler_t handler)
{
    for (int irq = IRQ_MSI_FIRST; irq < IRQ_COUNT; irq++)
        if (__sync_bool_compare_and_swap(&irq_handlers[irq], NULL, handler))
            return irq;
    return -1;
}

// called from isr.S for every vector. IRQs return; exceptions are still fatal
void isr_handler(struct interrupt_frame *f)
{
    if (f->vector == SPURIOUS_VECTOR)
        return;

    if (f->vector == 2)
        smp_nmi(); // halts here if another cpu panicked

    if (f->vector >= IRQ_BASE)
    {
        int irq = (int)(f->vector - IRQ_BASE);

        if (irq == IRQ_LAPIC_TIMER)
            profile_sample(f->rip, (f->cs & 3) == 3);

        // EOI first: the timer handler may switch to another thread and not come back here for a while.
        lapic_eoi();

        if (irq_handlers[irq] != NULL)
            irq_handlers[irq]();

        if ((f->cs & 3) == 3)
            signal_deliver(f); // e.g. Ctrl-C while the process was computing, not in a syscall
        return;
    }

    // A fault in user mode runs the process's handler for the signal (SIGSEGV, SIGBUS, SIGFPE,
    // SIGILL), or kills it, unless it was a page to fill in (demand-zero or copy-on-write).
    if ((f->cs & 3) == 3) {
        uint64_t cr2 = 0;
        int sig = f->vector == 0 || f->vector == 16 || f->vector == 19 ? SIGFPE
                : f->vector == 6 ? SIGILL : SIGSEGV;
        if (f->vector == 14) {
            __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
            enum fault_result r = uspace_fault(&thread_current_process()->mem, cr2,
                                               f->error_code & 2, f->error_code & 16);
            // out of memory: drop unmapped file pages, else kill the biggest process and wait for
            // its memory, then try again (M45b); the caller dies if it is the biggest
            for (int tries = 0; r == FAULT_OOM && tries < 50; tries++)
            {
                if (pcache_evict() == 0)
                {
                    if (tries % 10 == 0 && process_oom_kill())
                        break;
                    timer_sleep_ms(20);
                }
                r = uspace_fault(&thread_current_process()->mem, cr2, f->error_code & 2, f->error_code & 16);
            }
            if (r == FAULT_OK)
                return;
            if (r == FAULT_OOM)
                sig = SIGKILL;
            if (r == FAULT_BUS)
                sig = SIGBUS;
        }
        if (f->vector == 1 || f->vector == 3)
            sig = SIGTRAP;
        // si_code: Linux's TRAP_TRACE for a single step, SI_KERNEL for a breakpoint
        if (sig != SIGKILL && signal_fault(f, sig, f->vector == 1 ? 2 : f->vector == 3 ? 0x80 : 0, f->vector == 14 ? cr2 : f->rip))
            return; // its handler runs

        struct process *p = thread_current_process(); // M53c: pid and uid for crashd's report
        kprintf("\n");
        process_backtrace(f); // before the line crashd acts on
        kprintf("[%s killed (pid %ld, uid %u): %s at RIP=%lx", thread_current_name(), p->pid, p->cred.ruid,
                sig == SIGKILL ? "out of memory" : exception_names[f->vector], f->rip);
        if (f->vector == 14)
            kprintf(", address %p, error %lx", (void *)cr2, f->error_code);
        uint8_t code[8];
        if (f->vector == 6 && copy_from_user(code, f->rip, sizeof(code)) == 0) // a program's own trap is 0f 0b
            kprintf(", code %02x %02x %02x %02x %02x %02x %02x %02x", code[0], code[1], code[2], code[3], code[4], code[5], code[6], code[7]);
        kprintf("]\n");
        process_exit(W_SIGNALED(sig));
    }

    // a system call touching user memory (AC set: user_access_begin, or user_copy) that another thread
    // unmapped or protected since user_readable checked it (M26b): fill it in as a user fault would
    extern char user_copy_insn[], user_copy_tail[], user_copy_fixup[];
    if (f->vector == 14 && ((f->rflags & (1ULL << 18)) || f->rip == (uint64_t)user_copy_insn || f->rip == (uint64_t)user_copy_tail)
        && thread_current_process() != NULL) {
        uint64_t cr2;
        __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
        if (cr2 < USER_LIMIT) {
            if (uspace_fault(&thread_current_process()->mem, cr2, f->error_code & 2, false) == FAULT_OK)
                return;
            if (f->rip == (uint64_t)user_copy_insn || f->rip == (uint64_t)user_copy_tail) {
                f->rip = (uint64_t)user_copy_fixup; // user_copy returns -EFAULT
                return;
            }
            // shortcut: a file's read or write into the user's buffer (a user_access_begin region) can't
            // fail back to the system call, so it gets a page of its own and the process is killed; such
            // reads would need a copy through user_copy to return -EFAULT
            vmm_user_map_zero(cr2 & ~0xFFFULL, PTE_USER | PTE_WRITE | PTE_NX);
            process_kill(thread_current_process()->pid, SIGKILL);
            return;
        }
    }

    // a page fault on a kernel stack's guard page can't push its frame there: it becomes a double
    // fault, which runs on IST1, and CR2 still says where the stack ran out
    if (f->vector == 8) {
        uint64_t cr2;
        __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
        if (sched_is_stack_guard(cr2))
            panic("kernel stack overflow in thread %s (address %p)", thread_current_name(), (void *)cr2);
    }

    kprintf("\n*** EXCEPTION %lu: %s (error code 0x%lx) ***\n",
        f->vector, exception_names[f->vector], f->error_code);

    if (f->vector == 14)
    {
        uint64_t cr2;

        __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));

        kprintf("faulting address (CR2): %p\n", (void *)cr2);
    }

    kprintf("RIP=%lx CS=%lx RFLAGS=%lx RSP=%lx SS=%lx\n", f->rip, f->cs, f->rflags, f->rsp, f->ss);
    symbols_print(f->rip);
    kprintf("RAX=%lx RBX=%lx RCX=%lx RDX=%lx\n", f->rax, f->rbx, f->rcx, f->rdx);
    kprintf("RSI=%lx RDI=%lx RBP=%lx\n", f->rsi, f->rdi, f->rbp);
    kprintf("R8=%lx R9=%lx R10=%lx R11=%lx\n", f->r8, f->r9, f->r10, f->r11);
    kprintf("R12=%lx R13=%lx R14=%lx R15=%lx\n", f->r12, f->r13, f->r14, f->r15);

    panic("exception in kernel mode"); // stops the other cpus too
}
