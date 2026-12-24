#pragma once
#include <stdint.h>

void switch_context(uint64_t *old_sp, uint64_t new_sp); // switch.S
void thread_trampoline(void);

// the stack switch_context expects of a new thread: x19-x30
static inline uint64_t switch_first_stack(void *top, void (*entry)(void *), void *arg)
{
    uint64_t *sp = (uint64_t *)top - 12;
    for (int i = 0; i < 12; i++)
        sp[i] = 0;
    sp[0] = (uint64_t)entry;              // x19
    sp[1] = (uint64_t)arg;                // x20
    sp[11] = (uint64_t)thread_trampoline; // x30
    return (uint64_t)sp;
}
