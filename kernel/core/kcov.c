#ifdef KCOV
#include "core/kcov.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "lib/string.h"

#define BLOCKS 65536
static uint32_t blocks[BLOCKS];
static uint32_t count;
static char program[4096]; // what the fuzzer runs now: panic() prints it
static struct thread *owner; // shortcut: one thread at a time; the fuzzer runs one program after another

// the compiler calls this at the start of every basic block, from early boot on and in interrupts too
void __sanitizer_cov_trace_pc(void)
{
    if (__builtin_expect(owner == NULL, 1) || owner != thread_current())
        return;
    uint32_t n = count;
    if (n < BLOCKS)
    {
        blocks[n] = (uint32_t)((uint64_t)__builtin_return_address(0) - (uint64_t)&kcov_ops); // KASLR moves both
        count = n + 1;
    }
}

static int64_t kcov_write(struct file *f, const void *buf, uint64_t len)
{
    (void)f;
    if (len > 1)
    {
        uint64_t n = len < sizeof(program) ? len : sizeof(program) - 1;
        memcpy(program, buf, n);
        program[n] = '\0';
        return (int64_t)len;
    }
    count = 0;
    owner = thread_current();
    return (int64_t)len;
}

static int64_t kcov_read(struct file *f, void *buf, uint64_t len)
{
    (void)f;
    owner = NULL;
    uint64_t n = count * sizeof(blocks[0]);
    n = n < len ? n : len;
    memcpy(buf, blocks, n);
    return (int64_t)n;
}

const char *kcov_program(void) { return program; }

const struct file_ops kcov_ops = { .read = kcov_read, .write = kcov_write };
#endif
