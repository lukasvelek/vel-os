// Throws random system calls with garbage numbers and pointers at the kernel. Each batch
// runs in a child, which may well kill itself; the kernel must survive all of it.
// Usage: fuzz [children] [calls per child] [seed]
//        fuzz -c SECONDS [seed]  guided by coverage (M46a): needs root and the kernel of make test-fuzz, see below
//        fuzz -r PROGRAM         runs one of its programs again, as the panic printed it
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "raw_syscall.h"

static uint64_t rng;
#define CALLS 128 // the kernel's numbers end below this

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
        uint64_t n = next() % 4 == 0 ? next() : next() % CALLS;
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
#ifdef __aarch64__
        __asm__ volatile ("mov sp, %0; mov x8, %1; svc #0" : : "r"(buffer + 4096), "r"((uint64_t)SYS_SIGRETURN) : "x8", "memory");
#else
        __asm__ volatile ("mov %0, %%rsp; syscall" : : "r"(buffer + 4096), "a"((uint64_t)SYS_SIGRETURN) : "memory");
#endif
    }
    _exit(0);
}

// ---- guided by coverage ----
//
// A program is a few system calls whose arguments may be results of earlier ones, so it can open something and then use it.
// Each runs in a process of its own, as an ordinary user, while /dev/kcov (kernel/core/kcov.c) notes what the kernel runs.
// One that made it take a branch nobody had taken is kept, and later programs are changes to those kept. Before each run
// the kernel is told the program: a panic prints it.
enum { VALUE, DATA, RESULT, PATH, KINDS };
#define PROG_CALLS 10
#define PROG_DATA  128
struct prog {
    uint32_t n;
    struct { uint8_t nr, kind[6]; uint64_t arg[6]; } call[PROG_CALLS];
    uint8_t data[PROG_DATA];
};
static const char *const paths[] = { "a", "b", "a/b", ".", "..", "", "/tmp/fuzz/a", "/dev/null", "/dev/zero", "/dev/tty", "/dev/ptmx", "/dev/tap", "/dev/kvm",
                                     "/proc/self/maps", "/proc/self/mem", "/proc/self/fd/3", "/proc/meminfo", "/proc/net/status", "/etc/passwd", "/bin", "/dev/kmsg" };
#define PATHS (sizeof(paths) / sizeof(paths[0]))
#define KEPT 4096
static struct prog kept[KEPT];
static uint32_t nkept;
static uint8_t seen[1 << 20]; // a bit per branch (hashed)

static void new_arg(struct prog *p, uint32_t c, int i)
{
    static const uint8_t kinds[] = { VALUE, VALUE, VALUE, DATA, DATA, RESULT, RESULT, PATH };
    int k = kinds[next() % sizeof(kinds)];
    if (k == RESULT && c == 0)
        k = PATH;
    p->call[c].kind[i] = (uint8_t)k;
    p->call[c].arg[i] = k == DATA ? next() % PROG_DATA : k == RESULT ? next() % c : k == PATH ? next() % PATHS
        : next() % 3 == 0 ? 1ull << next() % 64 : next() % 2 == 0 ? next() % 256 : garbage();
}

static bool useless(uint64_t n) // ends or stalls the program, or outlives it
{
    return n == SYS_REBOOT || n == SYS_FORK || n == SYS_NANOSLEEP || n == SYS_EXIT;
}

static void new_call(struct prog *p, uint32_t c)
{
    do
        p->call[c].nr = (uint8_t)(next() % CALLS);
    while (useless(p->call[c].nr));
    for (int i = 0; i < 6; i++)
        new_arg(p, c, i);
}

static void change(struct prog *p)
{
    do
        switch (next() % 8)
        {
            case 0: case 1:
                if (p->n < PROG_CALLS)
                    new_call(p, p->n++);
                break;
            case 2:
                if (p->n > 1)
                    p->n--;
                break;
            case 3: // the end of another
                if (nkept > 0)
                {
                    const struct prog *q = &kept[next() % nkept];
                    for (uint32_t i = next() % q->n; i < q->n && p->n < PROG_CALLS; i++)
                        p->call[p->n++] = q->call[i];
                }
                break;
            case 4:
                new_call(p, (uint32_t)(next() % p->n));
                break;
            case 5:
                for (int i = 0; i < 4; i++)
                    p->data[next() % PROG_DATA] = (uint8_t)(next() % 3 ? next() % 8 : next());
                break;
            default:
                new_arg(p, (uint32_t)(next() % p->n), (int)(next() % 6));
        }
    while (next() % 2);
}

static size_t to_text(const struct prog *p, char *out)
{
    char *o = out;
    for (uint32_t c = 0; c < p->n; c++)
    {
        o += sprintf(o, "%d", p->call[c].nr);
        for (int i = 0; i < 6; i++)
            o += sprintf(o, "%c%lx", "vdrp"[p->call[c].kind[i]], (unsigned long)p->call[c].arg[i]);
        *o++ = ';';
    }
    *o++ = '=';
    for (int i = 0; i < PROG_DATA; i++)
        o += sprintf(o, "%02x", p->data[i]);
    return (size_t)(o - out);
}

static bool from_text(const char *s, struct prog *p)
{
    memset(p, 0, sizeof(*p));
    for (char *end; *s != '\0' && *s != '='; s = end + 1)
    {
        if (p->n == PROG_CALLS)
            return false;
        p->call[p->n].nr = (uint8_t)strtoul(s, &end, 10);
        for (int i = 0; i < 6; i++)
        {
            const char *kind = strchr("vdrp", *end);
            if (*end == '\0' || kind == NULL)
                return false;
            p->call[p->n].kind[i] = (uint8_t)(kind - "vdrp");
            p->call[p->n].arg[i] = strtoull(end + 1, &end, 16);
            if (p->call[p->n].kind[i] == RESULT && p->call[p->n].arg[i] >= PROG_CALLS)
                return false;
        }
        if (*end != ';')
            return false;
        p->n++;
    }
    for (int i = 0; i < PROG_DATA && *s == '='; i++)
        if (sscanf(s + 1 + 2 * i, "%2hhx", &p->data[i]) != 1)
            break;
    return p->n > 0;
}

static void run(const struct prog *p, int cov) // in the child
{
    setsid();
    // the data ends where its page does: a kernel that reads further meets a page that isn't there
    uint8_t *page = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(page + 4096, 4096);
    uint8_t *data = page + 4096 - PROG_DATA;
    memcpy(data, p->data, PROG_DATA);
    setrlimit(RLIMIT_AS, &(struct rlimit){ 256 << 20, 256 << 20 });
    setrlimit(RLIMIT_NPROC, &(struct rlimit){ 20, 20 });
    if (setgid(1000) < 0 || setuid(1000) < 0)
        _exit(1);
    long result[PROG_CALLS] = { 0 };
    if (cov >= 0)
        write(cov, "1", 1);
    for (uint32_t c = 0; c < p->n; c++)
    {
        uint64_t a[6];
        for (int i = 0; i < 6; i++)
        {
            uint64_t v = p->call[c].arg[i];
            int k = p->call[c].kind[i];
            a[i] = k == DATA ? (uint64_t)data + v % PROG_DATA : k == RESULT ? (uint64_t)result[v % PROG_CALLS] : k == PATH ? (uint64_t)paths[v % PATHS] : v;
        }
        result[c] = raw_syscall(p->call[c].nr, a[0], a[1], a[2], a[3], a[4], a[5]);
    }
    _exit(0);
}

static void work_folder(void)
{
    int pid = fork();
    if (pid == 0)
    {
        execl("/bin/rm", "rm", "-rf", "/tmp/fuzz", (char *)NULL);
        _exit(1);
    }
    waitpid(pid, NULL, 0);
    mkdir("/tmp/fuzz", 0700);
    chown("/tmp/fuzz", 1000, 1000);
    chdir("/tmp/fuzz");
}

static int start(const struct prog *p, int cov)
{
    int pid = fork();
    if (pid == 0)
        run(p, cov);
    for (int waited = 0; pid > 0 && waitpid(pid, NULL, WNOHANG) == 0; waited++)
    {
        if (waited == 200) // it waits for something: enough of it
            kill(pid, SIGKILL);
        usleep(waited < 200 ? 500 : 5000);
    }
    return pid;
}

static int guided(int seconds, uint64_t seed)
{
    static uint32_t blocks[65536];
    static char text[4096];
    int cov = open("/dev/kcov", O_RDWR | O_CLOEXEC);
    if (cov < 0)
        return fprintf(stderr, "fuzz: /dev/kcov: %s\n", strerror(errno)), 1;
    int high = fcntl(cov, F_DUPFD, 900), null = open("/dev/null", O_RDWR);
    close(cov);
    dup2(null, 0);
    signal(SIGCHLD, SIG_DFL);
    rng = seed * 0x9E3779B97F4A7C15ull + 1;
    time_t begin = time(NULL), told = begin;
    unsigned long runs = 0, branches = 0;
    for (; time(NULL) - begin < seconds; runs++)
    {
        if (runs % 500 == 0)
            work_folder();
        struct prog p = { 0 };
        if (nkept > 0 && next() % 20 != 0)
            p = kept[next() % 3 ? nkept - 1 - next() % (nkept < 50 ? nkept : 50) : next() % nkept]; // the new ones more often
        else
            new_call(&p, p.n++);
        change(&p);
        write(high, text, to_text(&p, text));
        if (start(&p, high) < 0)
            return perror("fuzz: fork"), 1;
        long n = read(high, blocks, sizeof(blocks)) / 4;
        bool found = false;
        for (long i = 1; i < n; i++)
        {
            uint32_t h = (blocks[i - 1] * 31 ^ blocks[i]) * 2654435761u >> 9; // 23 bits
            if (!(seen[h / 8] & 1 << h % 8))
            {
                seen[h / 8] |= (uint8_t)(1 << h % 8);
                branches++;
                found = true;
            }
        }
        if (found)
            kept[nkept < KEPT ? nkept++ : next() % KEPT] = p;
        if (time(NULL) - told >= 10)
        {
            told = time(NULL);
            printf("fuzz: %ld s: %lu programs run, %u kept, %lu branches\n", (long)(told - begin), runs, nkept, branches);
            fflush(stdout);
        }
    }
    printf("fuzz: done: %lu programs run, %u kept, %lu branches, seed %lu\n", runs, nkept, branches, (unsigned long)seed);
    return branches > 1000 ? 0 : 1; // else it saw nothing
}

int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "-c") == 0)
        return guided(atoi(argv[2]), argc > 3 ? strtoull(argv[3], NULL, 10) : (uint64_t)time(NULL));
    if (argc == 3 && strcmp(argv[1], "-r") == 0)
    {
        struct prog p;
        if (!from_text(argv[2], &p))
            return fprintf(stderr, "fuzz: this is no program\n"), 2;
        work_folder();
        return start(&p, -1) < 0;
    }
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
