// The registers of a stopped or interrupted program (ptrace, signal handlers), by what they are for on this cpu.
#pragma once
#ifdef __aarch64__
#define R_PC     pc
#define R_SP     sp
#define R_ARG0   regs[0]
#define R_NR     regs[8] // the system call it is in
#define R_RESULT regs[0]
#define R_ARGS(r) { (r)->regs[0], (r)->regs[1], (r)->regs[2], (r)->regs[3], (r)->regs[4], (r)->regs[5] }
#define UC_PC(uc) ((uc)->uc_mcontext.pc)
#define WITH_BREAKPOINT(word) (((word) & ~0xffffffffl) | 0xd4200000) // brk #0
#define BREAKPOINT_SIZE 0 // how far the pc is past it when it stops
#else
#define R_PC     rip
#define R_SP     rsp
#define R_ARG0   rdi
#define R_NR     orig_rax
#define R_RESULT rax
#define R_ARGS(r) { (r)->rdi, (r)->rsi, (r)->rdx, (r)->r10, (r)->r8, (r)->r9 }
#define UC_PC(uc) ((uc)->uc_mcontext.gregs[REG_RIP])
#define WITH_BREAKPOINT(word) (((word) & ~0xffl) | 0xcc) // int3
#define BREAKPOINT_SIZE 1
#endif
