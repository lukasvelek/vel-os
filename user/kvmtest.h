#pragma once
// make test's own guests for /dev/kvm (M52b): one in real mode, as a cpu starts, and one in 64-bit mode. What they do with ports
// and devices is answered here; what they computed is in their registers and memory. Included by test.c only.
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

struct kvm_run_page {
    uint8_t want_window, immediate_exit, pad[6];
    uint32_t reason;
    uint8_t ready, if_flag;
    uint16_t flags;
    uint64_t cr8, apic_base;
    union {
        struct { uint8_t out, size; uint16_t port; uint32_t count; uint64_t offset; } io;
        struct { uint64_t gpa; uint8_t data[8]; uint32_t len; uint8_t write; } mmio;
    };
};
struct kvm_gregs { uint64_t rax, rbx, rcx, rdx, rsi, rdi, rsp, rbp, r[8], rip, rflags; };
struct kvm_seg { uint64_t base; uint32_t limit; uint16_t selector; uint8_t type, present, dpl, db, s, l, g, avl, unusable, pad; };
struct kvm_special { struct kvm_seg cs, ds, es, fs, gs, ss, tr, ldt; struct { uint64_t base; uint16_t limit, pad[3]; } gdt, idt;
                     uint64_t cr0, cr2, cr3, cr4, cr8, efer, apic_base, interrupts[4]; };
struct kvm_slot { uint32_t slot, flags; uint64_t gpa, size, hva; };

#define KVM_CREATE_VM 0xAE01
#define KVM_CHECK 0xAE03
#define KVM_RUN_SIZE 0xAE04
#define KVM_CREATE_VCPU 0xAE41
#define KVM_SET_SLOT 0x4020AE46
#define KVM_RUN 0xAE80
#define KVM_GET_REGS 0x8090AE81
#define KVM_SET_REGS 0x4090AE82
#define KVM_GET_SREGS 0x8138AE83
#define KVM_SET_SREGS 0x4138AE84
#define KVM_INTERRUPT 0x4004AE86
#define KVM_GET_EVENTS 0x8040AE9F
#define KVM_SET_EVENTS 0x4040AEA0
#define KVM_GET_XSAVE 0x9000AEA4
#define KVM_SET_XSAVE 0x5000AEA5
#define KVM_SUPPORTED_CPUID 0xC008AE05
#define KVM_SET_CPUID 0x4008AE90

__asm__(".pushsection .rodata\n"
        "guest16: .code16\n"
        "  mov $0x3f8, %dx\n  mov $'k', %al\n  out %al, %dx\n  in %dx, %al\n  inc %al\n  mov %al, 0x800\n"
        "  mov $0xd000, %bx\n  mov %bx, %es\n"
        "  mov %es:0x10, %ecx\n"        // a device's register: load
        "  addl $5, %es:0x14\n"         // load and store
        "  movw $0x1234, %es:0x20\n"
        "  mov $text16-guest16+0x1000, %si\n  mov $4, %cx\n  mov %ecx, %edi\n  rep outsb\n" // string output
        "  hlt\n"
        "text16: .ascii \"velo\"\n"
        "guest16_end:\n"
        "guest64: .code64\n"
        "  sti\n  hlt\n"                // the interrupt comes now
        "  mov $0x80000001, %eax\n  cpuid\n  mov %edx, %r8d\n"
        "  mov $0xc0000080, %ecx\n  rdmsr\n  mov %eax, %r9d\n"
        "  mov $0xc0000082, %ecx\n  mov $0x4567, %eax\n  xor %edx, %edx\n  wrmsr\n  xor %eax, %eax\n  rdmsr\n  mov %eax, %r10d\n"
        "  mov $0xd0000000, %esi\n"
        "  movzbl 3(%rsi), %r11d\n"
        "  movq $-2, 8(%rsi)\n"
        "  mov $0x77, %r12d\n  xchg %r12d, 16(%rsi)\n"
        "  testb $0x80, 24(%rsi)\n  setnz %r13b\n"
        "  lea 32(%rsi), %rdi\n  mov $3, %ecx\n  mov $0xab, %al\n  rep stosb\n"
        "  mov $0x12345678, %ecx\n  rdmsr\n"  // no such MSR: #GP
        "  movups 0x3000, %xmm3\n  hlt\n"
        "spin64: inc %r14\n  jmp spin64\n"
        "irq64: inc %rbp\n  iretq\n"
        "gp64: pop %r15\n  addq $2, (%rsp)\n  mov $0x99, %r15d\n  iretq\n"
        "guest64_end:\n"
        ".popsection\n");
extern const uint8_t guest16[], guest16_end[], guest64[], guest64_end[], spin64[], irq64[], gp64[];

#define GUEST_MEM (4u << 20)

static int kvm_guest(int kvm, uint8_t **mem, int *vm, struct kvm_run_page **run) // -> its first cpu
{
    *mem = mmap(NULL, GUEST_MEM, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    *vm = ioctl(kvm, KVM_CREATE_VM, 0);
    struct kvm_slot slot = { .size = GUEST_MEM, .hva = (uint64_t)*mem };
    slot.size = 0xA0000;
    if (*vm < 0 || ioctl(*vm, KVM_SET_SLOT, &slot) < 0)
        return -1;
    slot = (struct kvm_slot){ .slot = 1, .gpa = 0x100000, .size = GUEST_MEM - 0x100000, .hva = (uint64_t)*mem + 0x100000 };
    int cpu = ioctl(*vm, KVM_SET_SLOT, &slot) < 0 ? -1 : ioctl(*vm, KVM_CREATE_VCPU, 0);
    if (cpu >= 0)
        *run = mmap(NULL, (size_t)ioctl(kvm, KVM_RUN_SIZE, 0), PROT_READ | PROT_WRITE, MAP_SHARED, cpu, 0);
    return cpu;
}

static void kvm_log(char *log, size_t size, const struct kvm_run_page *r) // what it wrote where, for comparing
{
    size_t n = strlen(log);
    const uint8_t *io = (const uint8_t *)r + r->io.offset;
    if (r->reason == 2 && r->io.out)
        snprintf(log + n, size - n, "p%x:%.*s ", r->io.port, (int)(r->io.count * r->io.size), io);
    else if (r->reason == 6 && r->mmio.write)
        snprintf(log + n, size - n, "%lx/%u=%lx ", (unsigned long)r->mmio.gpa, r->mmio.len, *(const unsigned long *)r->mmio.data);
}

static int kvm_until(int cpu, struct kvm_run_page *r, char *log, size_t size, uint32_t reason) // runs, answering devices, to an exit of that kind
{
    for (int i = 0; i < 100; i++)
    {
        if (ioctl(cpu, KVM_RUN, 0) < 0)
            return -1;
        if (r->reason == reason)
            return 0;
        if (r->reason != 2 && r->reason != 6)
            break;
        kvm_log(log, size, r);
        if (r->reason == 2 && !r->io.out)
            memset((uint8_t *)r + r->io.offset, 0x41, r->io.size);
        else if (r->reason == 6 && !r->mmio.write)
            memset(r->mmio.data, 0x81 + (int)(r->mmio.gpa & 0xF), 8);
    }
    printf("test: kvm: it ended with %u, not %u\n", r->reason, reason);
    return -1;
}

static void kvm_long_mode(uint8_t *mem, struct kvm_special *s) // 64-bit, with the first 4 GiB mapped as they are
{
    uint64_t *t = (uint64_t *)(mem + 0x4000);
    memset(t, 0, 6 * 4096);
    t[0] = 0x5003;
    for (uint64_t i = 0; i < 4; i++)
        t[512 + i] = (0x6000 + i * 4096) | 3;
    for (uint64_t i = 0; i < 2048; i++)
        t[1024 + i] = i << 21 | 0x83;
    s->cr3 = 0x4000, s->cr4 = 0x220 /* PAE, OSFXSR */, s->cr0 = 0x80000011, s->efer = 0x500;
    s->cs = (struct kvm_seg){ .selector = 8, .type = 11, .present = 1, .s = 1, .l = 1, .g = 1, .limit = 0xFFFFFFFF };
    s->ds = s->es = s->ss = (struct kvm_seg){ .selector = 16, .type = 3, .present = 1, .s = 1, .db = 1, .g = 1, .limit = 0xFFFFFFFF };
    uint64_t *gdt = (uint64_t *)(mem + 0x2000), *idt = (uint64_t *)(mem + 0x2800);
    gdt[1] = 0x00AF9B000000FFFF, gdt[2] = 0x00CF93000000FFFF;
    s->gdt.base = 0x2000, s->gdt.limit = 23, s->idt.base = 0x2800, s->idt.limit = 0x7FF;
    idt[2 * 0x40] = 0x8E0000080000 | (0x1000 + (uint64_t)(irq64 - guest64)), idt[2 * 13] = 0x8E0000080000 | (0x1000 + (uint64_t)(gp64 - guest64));
}

static void kvm_alarm(int sig) { (void)sig; }

static void *kvm_spin(void *arg) // another cpu of the guest's, for a moment
{
    int cpu = *(int *)arg;
    long r = 0;
    while (r == 0)
        r = ioctl(cpu, KVM_RUN, 0);
    return (void *)(long)errno;
}

static volatile int kvm_kicks;
static void *kvm_kicked(void *arg) // counts the signals that end its run
{
    while (kvm_kicks < 100)
        if (ioctl(*(int *)arg, KVM_RUN, 0) < 0 && errno == EINTR)
            kvm_kicks++;
    return NULL;
}

static void test_kvm(void)
{
    int kvm = open("/dev/kvm", O_RDWR), vm;
    if (kvm < 0)
    {
        check(errno == ENODEV, "/dev/kvm: ENODEV without AMD-V");
        printf("test: kvm: this cpu has no AMD-V\n");
        return;
    }
    check(ioctl(kvm, 0xAE00, 0) == 12 && ioctl(kvm, KVM_CHECK, 3) == 1, "/dev/kvm: Linux's version 12, and guests made of the program's memory");
    uint8_t *mem;
    struct kvm_run_page *run;
    struct kvm_gregs g;
    struct kvm_special s;
    char log[512] = "";
    int cpu = kvm_guest(kvm, &mem, &vm, &run);
    check(cpu >= 0 && run != MAP_FAILED, "kvm: a machine with memory and a cpu");
    if (cpu < 0 || run == MAP_FAILED)
        return;

    memcpy(mem + 0x1000, guest16, (size_t)(guest16_end - guest16));
    ioctl(cpu, KVM_GET_SREGS, &s);
    check(s.cs.base == 0xFFFF0000 && s.cr0 == 0x60000010, "kvm: a new cpu is in the state after a reset");
    s.cs.base = 0, s.cs.selector = 0;
    memset(&g, 0, sizeof(g));
    g.rip = 0x1000, g.rflags = 2, g.rsp = 0xF00;
    check(ioctl(cpu, KVM_SET_SREGS, &s) == 0 && ioctl(cpu, KVM_SET_REGS, &g) == 0 && kvm_until(cpu, run, log, sizeof(log), 5) == 0
          && strcmp(log, "p3f8:k d0014/4=8585858a d0020/2=1234 p3f8:velo ") == 0 && mem[0x800] == 0x42,
          "kvm: a real-mode guest: ports, a device's registers, a string and its memory, until it halts");
    if (strcmp(log, "p3f8:k d0014/4=8585858a d0020/2=1234 p3f8:velo ") != 0)
        printf("test: kvm: it did %s\n", log);
    ioctl(cpu, KVM_GET_REGS, &g);
    check((uint32_t)g.rdi == 0x81810004 && (uint16_t)g.rcx == 0, "kvm: its registers hold what the device answered");

    // 64-bit
    memcpy(mem + 0x1000, guest64, (size_t)(guest64_end - guest64));
    memcpy(mem + 0x3000, "sixteen bytes...", 16);
    static struct { uint32_t n, pad; struct { uint32_t w[10]; } e[100]; } ids;
    ids.n = 100;
    check(ioctl(kvm, KVM_SUPPORTED_CPUID, &ids) == 0 && ids.n > 2 && ioctl(cpu, KVM_SET_CPUID, &ids) == 0, "kvm: what the guest's CPUID says");
    kvm_long_mode(mem, &s);
    memset(&g, 0, sizeof(g));
    g.rip = 0x1000, g.rflags = 2, g.rsp = 0xF00;
    log[0] = 0;
    uint32_t vector = 0x40;
    bool ok = ioctl(cpu, KVM_SET_SREGS, &s) == 0 && ioctl(cpu, KVM_SET_REGS, &g) == 0 && kvm_until(cpu, run, log, sizeof(log), 5) == 0;
    ioctl(cpu, KVM_GET_REGS, &g);
    check(ok && g.rbp == 0 && run->ready && run->if_flag, "kvm: a 64-bit guest halts, and can take an interrupt");
    // QEMU reads a cpu's state and writes it back at any time: an interrupt that waits must live through that
    uint8_t events[64];
    ok = ioctl(cpu, KVM_INTERRUPT, &vector) == 0 && ioctl(cpu, KVM_GET_EVENTS, events) == 0 && ioctl(cpu, KVM_GET_SREGS, &s) == 0;
    check(ok && events[8] == 1 && events[9] == vector, "kvm: a waiting interrupt is among the events");
    memset(s.interrupts, 0, sizeof(s.interrupts));
    ok = ok && ioctl(cpu, KVM_SET_SREGS, &s) == 0 && ioctl(cpu, KVM_SET_EVENTS, events) == 0 && kvm_until(cpu, run, log, sizeof(log), 5) == 0;
    ioctl(cpu, KVM_GET_REGS, &g);
    check(ok && g.rbp == 1, "kvm: an interrupt reaches its handler, once");
    check((g.r[0] & 1 << 29) && g.r[1] == 0x500 && g.r[2] == 0x4567, "kvm: CPUID and the model-specific registers");
    check(g.r[3] == 0x84 && g.r[4] == 0x81818181 && g.r[5] == 1
          && strcmp(log, "d0000008/8=fffffffffffffffe d0000010/4=77 d0000020/1=ab d0000021/1=ab d0000022/1=ab ") == 0,
          "kvm: every kind of access to a device");
    if (g.r[4] != 0x81818181 || strncmp(log, "d0000008/8=fffffffffffffffe d", 29) != 0)
        printf("test: kvm: r11 %lx r12 %lx r13 %lx, %s\n", (unsigned long)g.r[3], (unsigned long)g.r[4], (unsigned long)g.r[5], log);
    check(g.r[7] == 0x99, "kvm: a register that isn't there is a #GP in the guest");

    static uint8_t xsave[4096], again[4096];
    ok = ioctl(cpu, KVM_GET_XSAVE, xsave) == 0 && xsave[512] == 3 && memcmp(xsave + 160 + 3 * 16, "sixteen bytes...", 16) == 0;
    memset(xsave + 160, 0x5A, 16);
    ok = ok && ioctl(cpu, KVM_SET_XSAVE, xsave) == 0 && ioctl(cpu, KVM_GET_XSAVE, again) == 0 && memcmp(xsave, again, sizeof(xsave)) == 0;
    xsave[512] = 1; // no SSE part: as after a reset
    ok = ok && ioctl(cpu, KVM_SET_XSAVE, xsave) == 0 && ioctl(cpu, KVM_GET_XSAVE, again) == 0 && again[160] == 0 && again[512] == 3;
    check(ok, "kvm: XSAVE's registers, out and in");

    // it spins: only a signal gets this thread back
    struct sigaction old, act = { .sa_handler = kvm_alarm };
    sigaction(SIGALRM, &act, &old);
    pid_t alarm = fork();
    if (alarm == 0)
    {
        usleep(200000);
        kill(getppid(), SIGALRM);
        _exit(0);
    }
    int ran = ioctl(cpu, KVM_RUN, 0), why = errno;
    ok = ran == -1 && why == EINTR && run->reason == 10;
    ioctl(cpu, KVM_GET_REGS, &g);
    if (!ok || g.r[6] <= 1000)
        printf("test: kvm: %d, errno %d, reason %u, rip %lx, r14 %lu\n", ran, why, run->reason, (unsigned long)g.rip, (unsigned long)g.r[6]);
    check(ok && g.r[6] > 1000, "kvm: a signal ends the run of a guest that never stops");
    waitpid(alarm, NULL, 0);
    run->immediate_exit = 1;
    check(ioctl(cpu, KVM_RUN, 0) == -1 && errno == EINTR, "kvm: immediate_exit");
    run->immediate_exit = 0;

    // each signal has to get there at once: QEMU stops its cpus and hands them interrupts so
    struct timespec from, to;
    pthread_t kicked;
    clock_gettime(CLOCK_MONOTONIC, &from);
    ok = pthread_create(&kicked, NULL, kvm_kicked, &cpu) == 0;
    for (int n = 0; ok && n < 100; n = kvm_kicks)
    {
        usleep(1000); // it is in the guest again
        pthread_kill(kicked, SIGALRM);
        for (int t = 1; kvm_kicks == n && t <= 2000; t++)
        {
            usleep(500);
            if (t % 100 == 0) // it was not back in the guest yet and took the signal outside; if the kernel lost them all, 3 s would not do
                pthread_kill(kicked, SIGALRM);
        }
        ok = kvm_kicks > n;
    }
    clock_gettime(CLOCK_MONOTONIC, &to);
    long ms = (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000;
    kvm_kicks = 100;
    pthread_kill(kicked, SIGALRM);
    pthread_join(kicked, NULL);
    printf("test: kvm: 100 signals in %ld ms\n", ms);
    check(ok && ms < 3000, "kvm: a signal ends the run at once");

    // a second cpu runs while its memory is taken away: it must find a device there, not the old page
    int cpu2 = ioctl(vm, KVM_CREATE_VCPU, 1);
    struct kvm_run_page *run2 = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, cpu2, 0);
    g.rip = 0x1000 + (uint64_t)(spin64 - guest64);
    pthread_t thread;
    void *err = NULL;
    ok = cpu2 >= 0 && run2 != MAP_FAILED && ioctl(cpu2, KVM_SET_SREGS, &s) == 0 && ioctl(cpu2, KVM_SET_REGS, &g) == 0
         && pthread_create(&thread, NULL, kvm_spin, &cpu2) == 0;
    if (ok)
    {
        usleep(50000);
        run2->immediate_exit = 0;
        struct kvm_slot gone = { .slot = 0 };
        ok = ioctl(vm, KVM_SET_SLOT, &gone) == 0;
        usleep(50000);
        run2->immediate_exit = 1;
        pthread_kill(thread, SIGALRM);
        pthread_join(thread, &err);
        ok = ok && (long)err != 0 && run2->reason != 5;
    }
    check(ok, "kvm: memory taken away while a cpu runs in it");
    check(mmap(NULL, 4096, PROT_READ, MAP_SHARED, vm, 0) == MAP_FAILED, "kvm: a machine itself has nothing to map");
    // a state no cpu can be in: refused by the cpu, not by a crash
    s.cr0 = 0x80000000, s.efer = 0x500;
    ioctl(cpu, KVM_SET_SREGS, &s);
    check(ioctl(cpu, KVM_RUN, 0) == 0 && run->reason == 9, "kvm: an impossible state is KVM_EXIT_FAIL_ENTRY");
    sigaction(SIGALRM, &old, NULL);
    munmap(run, 8192);
    if (run2 != MAP_FAILED)
        munmap(run2, 8192);
    munmap(mem, GUEST_MEM);
    close(cpu2), close(cpu), close(vm), close(kvm);
}
