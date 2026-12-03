// Throws random system calls with garbage numbers and pointers at the kernel. Each batch
// runs in a child, which may well kill itself; the kernel must survive all of it.
// Usage: fuzz [children] [calls per child] [seed]
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#include "raw_syscall.h"

static uint64_t rng;

static uint64_t next(void)
{
    rng ^= rng << 13; // xorshift64
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static char buffer[8192];

// an argument that is likely to hit an edge somewhere
static uint64_t garbage(void)
{
    static const uint64_t special[] = {
        0, 1, 2, 3, 31, 32, 4095, 4096, 0x7fffffff, 0x80000000, 0xffffffff,
        (uint64_t)-1, (uint64_t)-2, (uint64_t)-4096,
        0xffffffff80000000, 0xffff800000000000, 0xfffffffffffff000, // kernel half
        0x0000800000000000, 0x00007ffffffff000, 0x00007fffffff0000, 0x8000000000000000, // the hole and its edges
        0x1000, 0x400000, 0x100000000,
    };
    switch (next() % 6)
    {
        case 0:  return special[next() % (sizeof(special) / sizeof(special[0]))];
        case 1:  return (uint64_t)buffer + next() % sizeof(buffer);          // valid memory
        case 2:  return (uint64_t)buffer + sizeof(buffer) - next() % 64;     // runs off the end
        case 3:  return (uint64_t)&rng - next() % 65536;                     // stack and data
        case 4:  return next() % 64;
        default: return next();
    }
}

// calls that would stop the run instead of testing the kernel
static int skipped(uint64_t n)
{
    return n == SYS_EXIT || n == SYS_REBOOT || n == SYS_FORK || n == SYS_KILL || n == SYS_TCSETPGRP || n == SYS_EXECVE
        || n == SYS_SIGRETURN; // garbage registers: the child crashes at once, so test it rarely (below)
}

static void child(int calls)
{
    for (int i = 0; i < calls; i++)
    {
        uint64_t n = next() % 4 == 0 ? next() : next() % 64;
        if (skipped(n))
            continue;
        if (n == SYS_NANOSLEEP)
        {
            raw_syscall(n, next() % 5000000, 0, 0, 0, 0, 0);
            continue;
        }
        for (int j = 0; j < 16; j++) // scribble into the buffer, so it also holds garbage pointers
            ((uint64_t *)buffer)[next() % (sizeof(buffer) / 8)] = garbage();
        raw_syscall(n, garbage(), garbage(), garbage(), garbage(), garbage(), garbage());
    }

    // every other child ends with a sigreturn from a stack of garbage: the kernel must
    // sanitize the registers it restores (kernel rip, cs, rflags...), so only the child dies
    if (next() % 2 == 0)
    {
        for (size_t i = 0; i < sizeof(buffer) / 8; i++)
            ((uint64_t *)buffer)[i] = garbage();
        __asm__ volatile ("mov %0, %%rsp; syscall" : : "r"(buffer + 4096), "a"((uint64_t)SYS_SIGRETURN) : "memory");
    }
    _exit(0);
}

int main(int argc, char **argv)
{
    int children = argc > 1 ? (int)atol(argv[1]) : 100;
    int calls = argc > 2 ? (int)atol(argv[2]) : 1000;
    uint64_t seed = argc > 3 ? (uint64_t)atol(argv[3]) : 1;
    int finished = 0, killed = 0, timed_out = 0;

    // the children's stdin/stdout/stderr: a pipe's read end, with no writer, so reads see EOF and writes fail
    int fds[2];
    pipe(fds);
    close(fds[1]);

    for (int c = 0; c < children; c++)
    {
        rng = seed * 0x9E3779B97F4A7C15ULL + (uint64_t)c + 1;
        int pid = fork();
        if (pid == 0)
        {
            for (int fd = 0; fd < 3; fd++)
                dup2(fds[0], fd);
            child(calls);
        }

        int status = 0, waited = 0;
        while (waitpid(pid, &status, WNOHANG) == 0)
        {
            if (++waited == 300) // 3 seconds: stuck in something like pause()
            {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                timed_out++;
                break;
            }
            usleep(10000);
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
            finished++;
        else
            killed++;
    }

    printf("fuzz: %d children, %d calls each: %d finished, %d died (%d timed out)\n",
           children, calls, finished, killed, timed_out);
    return 0;
}
