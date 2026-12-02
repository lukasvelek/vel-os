// void switch_context(uint64_t *old_rsp, uint64_t new_rsp)
// Saves the callee-saved registers on the current stack, stores the stack pointer
// in *old_rsp, then loads new_rsp and restores that thread's registers.
// The C compiler already saves all other registers around the call.
.global switch_context
switch_context:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq %rsi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret

// First code a new thread runs. thread_create puts the entry function in r12
// and its argument in r13.
.global thread_trampoline
thread_trampoline:
    call sched_thread_start // finish the schedule() call that switched to us (releases its lock)
    sti                     // we arrive here from the scheduler with interrupts off
    movq %r13, %rdi
    call *%r12
    call thread_exit        // never returns