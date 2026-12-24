// uint64_t efi_enter(uint64_t function, const uint64_t args[5], uint64_t pml4, void *stack_top): calls the firmware (the C
// calling convention) on its own page tables and stack; interrupts are off (drivers/efi.c)
.global efi_enter
efi_enter:
    stp x29, x30, [sp, #-48]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    str x21, [sp, #32]
    mov x19, x0
    mov x20, x1
    mov x21, x3
    mrs x0, ttbr0_el1
    str x0, [sp, #40]
    mov x0, x2
    bl page_table_load
    mov x9, x19
    mov x10, x20
    mov x19, sp             // the firmware keeps x19 to x28
    mov sp, x21
    ldp x0, x1, [x10]
    ldp x2, x3, [x10, #16]
    ldr x4, [x10, #32]
    blr x9
    mov sp, x19
    mov x20, x0
    ldr x0, [sp, #40]
    bl page_table_load_raw
    mov x0, x20
    ldp x19, x20, [sp, #16]
    ldr x21, [sp, #32]
    ldp x29, x30, [sp], #48
    ret
