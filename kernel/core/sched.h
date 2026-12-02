#pragma once

void sched_init(void); // turns the running code (kmain) into the first thread
void thread_create(const char *name, void (*entry)(void *), void *arg);
void thread_yield(void);
__attribute__((noreturn)) void thread_exit(void);
void schedule(void); // switch to the next thread; call with interrupts disabled