// Exception entry stubs. Each pushes a uniform frame and jumps to isr_common.

// The CPU pushes an error code only for some exceptions; push a fake 0 for the rest.
.macro ISR_NOERR n
isr\n:
    pushq $0
    pushq $\n
    jmp isr_common
.endm

.macro ISR_ERR n
isr\n:
    pushq $\n
    jmp isr_common
.endm

.text

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31
// Hardware IRQs 0-15 (vectors 32-47) never push an error code.
ISR_NOERR 32
ISR_NOERR 33
ISR_NOERR 34
ISR_NOERR 35
ISR_NOERR 36
ISR_NOERR 37
ISR_NOERR 38
ISR_NOERR 39
ISR_NOERR 40
ISR_NOERR 41
ISR_NOERR 42
ISR_NOERR 43
ISR_NOERR 44
ISR_NOERR 45
ISR_NOERR 46
ISR_NOERR 47
ISR_NOERR 48  // local apic timer
ISR_NOERR 49  // reschedule IPI
ISR_NOERR 50  // TLB shootdown IPI
// vectors 51-82: MSI/MSI-X interrupts handed out by irq_alloc()
.irp n, 51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82
ISR_NOERR \n
.endr
ISR_NOERR 255 // local apic spurious interrupt
.global isr255

isr_common:
    // AC may be set (by user code, or in a user_access_begin region): SMAP back on for the
    // handler; iretq restores AC for whatever was interrupted
    cmpb $0, smap_enabled(%rip)
    je 0f
    clac
0:
    // Coming from user mode? Then GS base is the user's: switch to our struct cpu.
    // (Stack here: vector, error code, then the CPU's frame: RIP, CS, ...)
    testb $3, 24(%rsp)
    jz 1f
    swapgs
1:
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

    cld                     // the C ABI expects the direction flag clear
    movq %rsp, %rdi         // argument: pointer to struct interrupt_frame
    call isr_handler        // stack is 16-byte aligned here (22 pushed qwords)

// Restores a struct interrupt_frame at rsp and returns to where it points.
// Also used by syscall_entry and to enter user mode for the first time.
.global isr_return
isr_return:
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp          // drop vector and error code
    testb $3, 8(%rsp)       // returning to user mode? (stack: RIP, CS, ...)
    jz 2f
    swapgs
2:
    iretq

.section .data.rel.ro, "aw" // addresses Limine relocates (M46a: KASLR)
.global isr_stub_table
isr_stub_table:
.irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,\
       32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,\
       51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82
    .quad isr\n
.endr