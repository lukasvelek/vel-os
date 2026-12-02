#pragma once

#define SYS_EXIT     0 // exit(code)
#define SYS_WRITE    1 // write(buf, len) -> len, or -1 if buf is not readable by user memory
#define SYS_SLEEP_MS 2 // sleep_ms(ms)

#ifndef __ASSEMBLER__ // this header is also included by user/programs.S
void syscall_init(void);
#endif