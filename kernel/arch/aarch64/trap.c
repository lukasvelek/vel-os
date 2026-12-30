#include <stdint.h>
#include "arch/cpu.h"
#include "arch/percpu.h"
#include "arch/smp.h"
#include "arch/trap.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/profile.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "mm/uspace.h"
#include "mm/vmm.h"

extern const char vectors[];
void irq_dispatch(struct interrupt_frame *f); // irq.c
void syscall_dispatch(struct interrupt_frame *f);

void trap_init(void)
{
    write_sysreg(vbar_el1, (uint64_t)vectors);
    isb();
}

void syscall_init(void) {} // svc comes to the vectors like everything else

// ESR_EL1's exception classes
#define EC_SVC        0x15
#define EC_CODE_ABORT 0x20
#define EC_PC_ALIGN   0x22
#define EC_DATA_ABORT 0x24
#define EC_SP_ALIGN   0x26
#define EC_FP         0x2C
#define EC_STEP       0x32
#define EC_BRK        0x3C
#define EC(esr) ((uint32_t)((esr) >> 26) & 0x3F)

static bool is_write(uint64_t esr) { return (esr & (1 << 6)) && !(esr & (1 << 8)); } // cache maintenance says write, but reads

static const char *fault_name(uint32_t ec, int sig)
{
    if (sig == SIGKILL)
        return "out of memory";
    switch (ec)
    {
        case EC_CODE_ABORT: case EC_CODE_ABORT + 1:
        case EC_DATA_ABORT: case EC_DATA_ABORT + 1: return "Page fault";
        case EC_PC_ALIGN: case EC_SP_ALIGN: return "Alignment check";
        case EC_FP:   return "Floating-point error";
        case EC_BRK:  return "Breakpoint";
        case EC_STEP: return "Debug";
        default:      return "Invalid opcode";
    }
}

static void user_fault(struct interrupt_frame *f, uint64_t far)
{
    uint32_t ec = EC(f->esr), status = f->esr & 0x3F;
    int sig = SIGILL, code = 1; // ILL_ILLOPC, and for the misaligned BUS_ADRALN
    if (ec == EC_CODE_ABORT || ec == EC_DATA_ABORT)
    {
        if (status == 0x21)
            sig = SIGBUS; // misaligned
        else if ((status & 0x3C) == 0x08 && vmm_user_touched(far))
            return;       // only its access flag was clear
        else
            sig = process_page_fault(far, ec == EC_DATA_ABORT && is_write(f->esr), ec == EC_CODE_ABORT, &code);
        if (sig == 0)
            return;
    }
    else if (ec == EC_PC_ALIGN || ec == EC_SP_ALIGN)
        sig = SIGBUS;
    else if (ec == EC_FP)
        sig = SIGFPE, code = 14; // FPE_FLTUNK
    else if (ec == EC_STEP || ec == EC_BRK)
        sig = SIGTRAP, code = ec == EC_STEP ? 2 : 0x80; // TRAP_TRACE, SI_KERNEL

    bool abort = ec == EC_CODE_ABORT || ec == EC_DATA_ABORT;
    if (sig != SIGKILL && signal_fault(f, sig, code, abort ? far : f->pc))
        return; // its handler runs

    struct process *p = thread_current_process();
    kprintf("\n");
    process_backtrace(f);
    kprintf("[%s killed (pid %ld, uid %u): %s at RIP=%lx", thread_current_name(), p->pid, p->cred.ruid, fault_name(ec, sig), f->pc); // crashd reads it
    if (abort)
        kprintf(", address %p", (void *)far);
    kprintf(", esr %lx]\n", f->esr);
    process_exit(W_SIGNALED(sig) | (process_core_dump(f, sig) ? 0x80 : 0)); // WCOREDUMP
}

// a system call touched user memory that isn't there (any more): as on x86 (idt.c). false: the kernel's own mistake
static bool kernel_touched_user(struct interrupt_frame *f, uint64_t far)
{
    extern char user_copy_end[], user_copy_fixup[];
    if (EC(f->esr) != EC_DATA_ABORT + 1 || far >= USER_LIMIT || thread_current_process() == NULL)
        return false;
    if (((f->esr & 0x3C) == 0x08 && vmm_user_touched(far))
        || uspace_fault(&thread_current_process()->mem, far, is_write(f->esr), false) == FAULT_OK)
        return true;
    if (f->pc >= (uint64_t)user_copy && f->pc < (uint64_t)user_copy_end)
    {
        f->pc = (uint64_t)user_copy_fixup;
        return true;
    }
    vmm_user_map_zero(far & ~0xFFFULL, PTE_USER | PTE_WRITE | PTE_NX);
    process_kill(thread_current_process()->pid, SIGKILL);
    return true;
}

static __attribute__((noreturn)) void kernel_fault(struct interrupt_frame *f, uint64_t kind, uint64_t far)
{
    kprintf("\n*** EXCEPTION: kind %lu, class %x (ESR %lx) ***\n", kind, EC(f->esr), f->esr);
    kprintf("PC=%lx SP=%lx PSTATE=%lx FAR=%lx\n", f->pc, f->sp, f->pstate, far);
    symbols_print(f->pc);
    for (int i = 0; i < 28; i += 4)
        kprintf("x%d=%lx x%d=%lx x%d=%lx x%d=%lx\n", i, f->x[i], i + 1, f->x[i + 1], i + 2, f->x[i + 2], i + 3, f->x[i + 3]);
    kprintf("x28=%lx x29=%lx x30=%lx\n", f->x[28], f->x[29], f->x[30]);
    symbols_print(f->x[30]);
    panic("exception in kernel mode");
}

// from vectors.S, with interrupts off, and it returns with them off
void trap_handler(struct interrupt_frame *f, uint64_t kind)
{
    uint64_t far = read_sysreg(far_el1); // before anything else can fault
    bool user = kind & 4;
    // stepping belongs to the cpu, not to the program: left on, it would trap the next one that runs here
    if (user && (read_sysreg(mdscr_el1) & 1))
        write_sysreg(mdscr_el1, 0);
    switch (kind & 3)
    {
        case 0:
            if (!user)
            {
                if (!kernel_touched_user(f, far))
                    kernel_fault(f, kind, far);
                return;
            }
            if (EC(f->esr) == EC_SVC)
            {
                sti();
                syscall_dispatch(f);
                cli();
            }
            else
                user_fault(f, far);
            break;
        case 1:
            irq_dispatch(f);
            if (user)
                signal_deliver(f);
            break;
        default:
            kernel_fault(f, kind, far);
    }
    if (user && thread_user(thread_current())->stepping)
        write_sysreg(mdscr_el1, 1);
}

__attribute__((noreturn)) void trap_stack_overflow(uint64_t far, uint64_t pc, uint64_t esr)
{
    if (sched_is_stack_guard(far))
        panic("kernel stack overflow in thread %s (address %p)", thread_current_name(), (void *)far);
    panic("the kernel's stack is gone in thread %s: address %p, pc %lx, esr %lx", thread_current_name(), (void *)far, pc, esr);
}
