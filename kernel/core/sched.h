#pragma once
#include <stdint.h>

void sched_init(void); // turns the running code (kmain) into the first thread
void sched_init_ap(void); // on another cpu: turns the running code into its idle thread
// cr3 = address space to run in (0 = kernel only).
void thread_create(const char *name, void (*entry)(void *), void *arg, uint64_t cr3);
const char *thread_current_name(void);
struct process;
void thread_set_process(struct process *p); // marks the current thread as running p
struct process *thread_current_process(void); // NULL in kernel threads
void thread_yield(void);
__attribute__((noreturn)) void thread_exit(void);
void schedule(void); // switch to the next thread; call with interrupts disabled