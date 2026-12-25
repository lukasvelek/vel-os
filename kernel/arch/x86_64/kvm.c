// Virtual machines with AMD-V (M52b): SVM runs a guest's code on the cpu itself, nested paging gives it memory of its own, and
// every access to a device ends the run, for user space to answer. The interface is Linux's KVM (structures and numbers), as
// far as QEMU needs it with kernel-irqchip=off: interrupts are injected with KVM_INTERRUPT.
//
// What keeps the host safe: the guest sees only pages its owner could write itself, each of which holds a reference for as long
// as the guest can reach it (so munmap or swap can't pull one away); the VMCB is the kernel's, user space only sets values that
// VMRUN checks again (a bad one gives KVM_EXIT_FAIL_ENTRY); every interrupt ends the run.
// shortcut: no VT-x: this machine's QEMU can't imitate it, so it could not be tried; when it runs on Intel hardware
// shortcut: guest breakpoints (DR0-7) are kept but don't stop it, and no task switches; when a guest needs them
#include "arch/kvm.h"
#include "arch/cpu.h"
#include "arch/fpu.h"
#include "arch/percpu.h"
#include "arch/smp.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/syscall.h"
#include "core/syscall_impl.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/uspace.h"
#include "mm/vmm.h"

#define VCPUS_MAX 16
#define SLOTS_MAX 64
#define CPUIDS_MAX 100

// ---- Linux's interface ----
enum { EXIT_IO = 2, EXIT_HLT = 5, EXIT_MMIO = 6, EXIT_IRQ_WINDOW = 7, EXIT_SHUTDOWN = 8, EXIT_FAIL_ENTRY = 9, EXIT_INTR = 10, EXIT_INTERNAL = 17 };

struct kvm_run {
    uint8_t request_interrupt_window, immediate_exit, pad1[6];
    uint32_t exit_reason;
    uint8_t ready_for_interrupt, if_flag;
    uint16_t flags;
    uint64_t cr8, apic_base;
    union {
        struct { uint64_t reason; uint32_t cpu; } fail_entry;
        struct { uint8_t direction, size; uint16_t port; uint32_t count; uint64_t data_offset; } io;
        struct { uint64_t gpa; uint8_t data[8]; uint32_t len; uint8_t is_write; } mmio;
        struct { uint32_t suberror, ndata; uint64_t data[16]; } internal;
    };
};
struct kvm_regs { uint64_t rax, rbx, rcx, rdx, rsi, rdi, rsp, rbp, r[8], rip, rflags; };
struct kvm_segment { uint64_t base; uint32_t limit; uint16_t selector; uint8_t type, present, dpl, db, s, l, g, avl, unusable, pad; };
struct kvm_dtable { uint64_t base; uint16_t limit, pad[3]; };
struct kvm_sregs {
    struct kvm_segment cs, ds, es, fs, gs, ss, tr, ldt;
    struct kvm_dtable gdt, idt;
    uint64_t cr0, cr2, cr3, cr4, cr8, efer, apic_base, interrupts[4];
};
struct kvm_fpu { uint8_t fpr[8][16]; uint16_t fcw, fsw; uint8_t ftwx, pad1; uint16_t last_opcode; uint64_t last_ip, last_dp; uint8_t xmm[16][16]; uint32_t mxcsr, pad2; };
struct kvm_msr { uint32_t index, pad; uint64_t data; };
struct kvm_cpuid { uint32_t function, index, flags, eax, ebx, ecx, edx, pad[3]; };
struct kvm_region { uint32_t slot, flags; uint64_t gpa, size, hva; };
struct kvm_events {
    struct { uint8_t injected, nr, has_error, pending; uint32_t error; } exception;
    struct { uint8_t injected, nr, soft, shadow; } interrupt;
    struct { uint8_t injected, pending, masked, pad; } nmi;
    uint32_t sipi, flags, rest[10];
};
struct kvm_debugregs { uint64_t db[4], dr6, dr7, flags, rest[9]; };
_Static_assert(sizeof(struct kvm_sregs) == 312 && sizeof(struct kvm_fpu) == 416 && sizeof(struct kvm_cpuid) == 40 && sizeof(struct kvm_regs) == 144
               && sizeof(struct kvm_events) == 64 && sizeof(struct kvm_debugregs) == 128, "Linux's sizes");
#define REGION_READONLY 2

// ---- the VMCB (AMD's manual, volume 2, appendix B) ----
struct seg { uint16_t selector, attrib; uint32_t limit; uint64_t base; };
struct vmcb {
    uint16_t cr_read, cr_write, dr_read, dr_write;
    uint32_t exceptions, intercept1, intercept2;
    uint8_t pad0[0x40 - 0x14];
    uint64_t iopm, msrpm, tsc_offset;
    uint32_t asid;
    uint8_t tlb_control, pad1[3];
    uint64_t int_ctl, int_shadow, exit_code, exit_info1, exit_info2, exit_int_info, nested;
    uint8_t pad2[0xA8 - 0x98];
    uint64_t event, nested_cr3;
    uint8_t pad3[0x400 - 0xB8];
    struct seg es, cs, ss, ds, fs, gs, gdt, ldt, idt, tr;
    uint8_t pad4[0x4CB - 0x4A0];
    uint8_t cpl;
    uint32_t pad5;
    uint64_t efer;
    uint8_t pad6[0x548 - 0x4D8];
    uint64_t cr4, cr3, cr0, dr7, dr6, rflags, rip;
    uint8_t pad7[0x5D8 - 0x580];
    uint64_t rsp;
    uint8_t pad8[0x5F8 - 0x5E0];
    uint64_t rax, star, lstar, cstar, sfmask, kernel_gs, sysenter_cs, sysenter_esp, sysenter_eip, cr2;
    uint8_t pad9[0x668 - 0x648];
    uint64_t pat;
};
_Static_assert(offsetof(struct vmcb, iopm) == 0x40 && offsetof(struct vmcb, int_ctl) == 0x60 && offsetof(struct vmcb, event) == 0xA8
               && offsetof(struct vmcb, cpl) == 0x4CB && offsetof(struct vmcb, efer) == 0x4D0 && offsetof(struct vmcb, cr4) == 0x548
               && offsetof(struct vmcb, rsp) == 0x5D8 && offsetof(struct vmcb, rax) == 0x5F8 && offsetof(struct vmcb, cr2) == 0x640
               && offsetof(struct vmcb, pat) == 0x668, "AMD's offsets");

#define INTERCEPT1 (1u << 0 /* INTR */ | 1u << 1 /* NMI */ | 1u << 15 /* RDPMC */ | 1u << 18 /* CPUID */ | 1u << 22 /* INVD */ | 1u << 24 /* HLT */ \
                    | 1u << 26 /* INVLPGA */ | 1u << 27 /* IN, OUT */ | 1u << 28 /* MSRs */ | 1u << 29 /* task switch */ | 1u << 31 /* shutdown */)
#define INTERCEPT1_VINTR (1u << 4)
#define INTERCEPT2 0x3FFFu // VMRUN and its kind, WBINVD, MONITOR, MWAIT, XSETBV...
#define V_IRQ (1u << 8)
#define V_WINDOW (V_IRQ | 0xFu << 16 | 1u << 20)
#define V_INTR_MASKING (1u << 24)
#define EVENT_VALID (1ULL << 31)
#define EVENT_ERROR (1ULL << 11)
#define EFER_SVME (1ULL << 12)
#define EFER_LMA (1ULL << 10)
#define EFER_ALLOWED 0x6D01ULL // SCE, LME, LMA, NXE, LMSLE and FFXSR: what a guest may have besides SVME
#define RFLAGS_IF (1ULL << 9)
#define CR0_PE 1ULL
#define CR0_PG (1ULL << 31)

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI };

struct vm {
    uint32_t refs;
    struct mutex lock;          // guards what follows
    struct { uint64_t gpa, size, hva; uint32_t flags; } slots[SLOTS_MAX]; // size 0: free
    uint64_t npt;               // the nested page tables' root; each page they map holds a reference
    struct vcpu *vcpus[VCPUS_MAX];
    struct uspace *us;          // whose memory hva is in: only that process may run it
    uint32_t changing;          // the tables are being replaced: no vcpu may enter
};

// an instruction that touched a device: what is left to do once the device answered
enum op { OP_NONE, OP_LOAD, OP_STORE, OP_ALU_TO_MEM, OP_ALU_TO_REG, OP_XCHG, OP_UNARY, OP_STOS, OP_MOVS };
struct mmio_op { enum op op; int alu, reg, size, dsize; bool sign, rex, rep; uint64_t src, gpa, next, mask; };

struct vcpu {
    struct vm *vm;
    struct mutex lock;          // one ioctl at a time
    struct vmcb *c;
    uint64_t vmcb;              // its physical address
    uint64_t pages[2];          // struct kvm_run, and the data of string I/O
    struct kvm_run *run;
    uint64_t gpr[16];
    struct fpu_state *fpu;      // the guest's; the one behind it holds the host's while it runs
    uint32_t ncpuid;
    struct kvm_cpuid cpuid[CPUIDS_MAX];
    uint64_t apic_base, misc_enable, mtrr[32], dr[4];
    int irq;                    // an interrupt to inject, or -1
    bool nmi, nmi_masked;
    enum { IDLE, IO_IN, IO_STRING_IN, MMIO_READ } waiting; // for user space's answer
    struct mmio_op op;
    uint32_t mp_state;
    uint32_t cpu, in_guest, asid_cpu, asid_gen;
};

void svm_run(uint64_t vmcb, uint64_t *gpr, uint64_t host);

static struct { uint64_t host, save; bool on; uint32_t gen, next; } cpus[MAX_CPUS]; // host: a page for svm_run; on: SVM is, there
static uint32_t asids; // how many address space numbers the cpus have; 0: no SVM
static uint8_t io_map[3 * PAGE_SIZE] __attribute__((aligned(4096))), msr_map[2 * PAGE_SIZE] __attribute__((aligned(4096))); // a set bit: ends the run

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

static bool svm_there(void)
{
    static bool asked;
    static struct mutex once = MUTEX_INIT;
    uint32_t r[4];
    mutex_lock(&once);
    if (asked)
    {
        mutex_unlock(&once);
        return asids != 0;
    }
    cpuid(0x80000000, 0, r);
    if (r[0] >= 0x8000000A && (cpuid(0x80000001, 0, r), r[2] & 1 << 2) && !(rdmsr(0xC0010114) & 1 << 4)) // VM_CR: the firmware turned it off
    {
        cpuid(0x8000000A, 0, r);
        if (r[3] & 1) // nested paging
        {
            memset(io_map, 0xFF, sizeof(io_map));
            memset(msr_map, 0xFF, sizeof(msr_map));
            static const uint32_t own[] = { 0xC0000081, 0xC0000082, 0xC0000083, 0xC0000084, 0xC0000100, 0xC0000101, 0xC0000102, 0x174, 0x175, 0x176 };
            for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); i++) // what the VMCB keeps apart, the guest has to itself
            {
                uint32_t bit = (own[i] & 0x1FFF) * 2;
                msr_map[(own[i] >= 0xC0000000 ? 0x800 : 0) + bit / 8] &= (uint8_t)~(3u << bit % 8);
            }
            __atomic_store_n(&asids, r[1] < 2 ? 0 : r[1], __ATOMIC_RELEASE);
        }
    }
    for (uint32_t i = 0; asids != 0 && i < sched_cpus(); i++) // all at once, so they never look like a leak to make test
        if ((cpus[i].save = pmm_alloc_user()) == 0 || (cpus[i].host = pmm_alloc_user()) == 0)
            asids = 0;
    asked = true;
    mutex_unlock(&once);
    return asids != 0;
}

static void svm_on(uint32_t cpu) // on this cpu; interrupts off
{
    if (cpus[cpu].on)
        return;
    wrmsr(0xC0000080, rdmsr(0xC0000080) | EFER_SVME);
    wrmsr(0xC0010117, cpus[cpu].save); // VM_HSAVE_PA: the cpu keeps our state there while a guest runs
    cpus[cpu].gen = cpus[cpu].next = 1;
    cpus[cpu].on = true;
}

// ---- the guest's memory ----

static uint64_t *npt_entry(struct vm *vm, uint64_t gpa, bool make) // vm->lock held
{
    if (gpa >> 48)
        return NULL;
    uint64_t *t = PHYS_TO_VIRT(vm->npt);
    for (int shift = 39; shift > 12; shift -= 9)
    {
        uint64_t *e = &t[gpa >> shift & 511];
        if (!(*e & PTE_PRESENT))
        {
            uint64_t p = make ? pmm_alloc_user() : 0;
            if (p == 0)
                return NULL;
            *e = p | PTE_PRESENT | PTE_WRITE | PTE_USER;
        }
        t = PHYS_TO_VIRT(*e & PTE_ADDR);
    }
    return &t[gpa >> 12 & 511];
}

static void npt_free(uint64_t table, int level) // level 1: its entries are the guest's pages
{
    uint64_t *t = PHYS_TO_VIRT(table);
    for (int i = 0; i < 512; i++)
        if (t[i] & PTE_PRESENT)
        {
            if (level > 1)
                npt_free(t[i] & PTE_ADDR, level - 1);
            else
                pmm_free(t[i] & PTE_ADDR);
        }
    pmm_free(table);
}

static int slot_of(struct vm *vm, uint64_t gpa) // or -1: a device
{
    for (int i = 0; i < SLOTS_MAX; i++)
        if (gpa - vm->slots[i].gpa < vm->slots[i].size)
            return i;
    return -1;
}

enum map { MAPPED, DEVICE, NO_MEMORY };

static enum map npt_map(struct vm *vm, uint64_t gpa, bool write)
{
    enum map r = NO_MEMORY;
    mutex_lock(&vm->lock);
    int s = slot_of(vm, gpa);
    if (s < 0 || (write && vm->slots[s].flags & REGION_READONLY))
    {
        mutex_unlock(&vm->lock);
        return DEVICE;
    }
    bool rw = !(vm->slots[s].flags & REGION_READONLY);
    uint64_t hva = ALIGN_DOWN(vm->slots[s].hva + (gpa - vm->slots[s].gpa), PAGE_SIZE);
    struct thread_user *me = thread_user(thread_current());
    for (int tries = 0; tries < 8 && r == NO_MEMORY; tries++) // another thread, or the swapper, may take it away again
    {
        uint32_t pins = me->npins;
        bool ok = rw ? user_writable(hva, PAGE_SIZE) : user_readable(hva, PAGE_SIZE);
        if (!ok)
            break;
        mutex_lock(&vm->us->lock);
        uint64_t e = vmm_user_entry(hva);
        if ((e & PTE_PRESENT) && (!rw || (e & PTE_WRITE)))
        {
            uint64_t *n = npt_entry(vm, gpa, true);
            if (n != NULL)
            {
                pmm_ref(e & PTE_ADDR); // from here on it can't be swapped out
                if (*n & PTE_PRESENT)
                    pmm_free(*n & PTE_ADDR);
                *n = (e & PTE_ADDR) | PTE_PRESENT | PTE_USER | PTE_ACCESSED | PTE_DIRTY | (rw ? PTE_WRITE : 0);
                r = MAPPED;
            }
            else
                tries = 8;
        }
        mutex_unlock(&vm->us->lock);
        me->npins = pins;
    }
    mutex_unlock(&vm->lock);
    return r;
}

// the guest's physical memory, by the kernel: false where there is none
static bool guest_copy(struct vm *vm, uint64_t gpa, void *buf, size_t len, bool write)
{
    struct thread_user *me = thread_user(thread_current());
    while (len > 0)
    {
        size_t n = PAGE_SIZE - gpa % PAGE_SIZE < len ? PAGE_SIZE - gpa % PAGE_SIZE : len;
        mutex_lock(&vm->lock);
        int s = slot_of(vm, gpa);
        uint64_t hva = s < 0 || (write && vm->slots[s].flags & REGION_READONLY) ? 0 : vm->slots[s].hva + (gpa - vm->slots[s].gpa);
        mutex_unlock(&vm->lock);
        uint32_t pins = me->npins;
        bool ok = hva != 0 && (write ? user_writable(hva, n) : user_readable(hva, n))
                  && (write ? user_copy((void *)hva, buf, n) : user_copy(buf, (void *)hva, n)) == 0;
        me->npins = pins;
        if (!ok)
            return false;
        gpa += n, buf = (char *)buf + n, len -= n;
    }
    return true;
}

static bool long_mode(const struct vcpu *v) { return (v->c->efer & EFER_LMA) && (v->c->cs.attrib & 1 << 9); }

// through the guest's own page tables; false: they have nothing there
static bool guest_virt(struct vcpu *v, uint64_t va, uint64_t *gpa)
{
    const struct vmcb *c = v->c;
    if (!(c->cr0 & CR0_PG))
        return *gpa = (uint32_t)va, true;
    bool pae = c->cr4 & 1 << 5, lma = c->efer & EFER_LMA;
    if (!lma)
        va = (uint32_t)va;
    uint64_t table = lma ? c->cr3 & PTE_ADDR : pae ? c->cr3 & 0xFFFFFFE0 : c->cr3 & 0xFFFFF000, e = 0;
    int bits = pae || lma ? 9 : 10, shift = lma ? 39 : pae ? 30 : 22; // shortcut: no five levels; when CPUID offers them
    for (;; shift -= bits)
    {
        size_t size = bits == 9 ? 8 : 4;
        e = 0;
        if (!guest_copy(v->vm, table + (va >> shift & ((1u << bits) - 1)) * size, &e, size, false) || !(e & PTE_PRESENT))
            return false;
        uint64_t mask = (1ULL << shift) - 1;
        if (shift == 12 || (e & 1 << 7 && (shift == 21 || shift == 22 || (shift == 30 && lma))))
        {
            *gpa = (e & PTE_ADDR & ~mask) | (va & mask); // shortcut: no PSE-36
            return true;
        }
        table = e & PTE_ADDR;
    }
}

static bool virt_copy(struct vcpu *v, uint64_t va, void *buf, size_t len, bool write)
{
    while (len > 0)
    {
        size_t n = PAGE_SIZE - va % PAGE_SIZE < len ? PAGE_SIZE - va % PAGE_SIZE : len;
        uint64_t gpa;
        if (!guest_virt(v, va, &gpa) || !guest_copy(v->vm, gpa, buf, n, write))
            return false;
        va += n, buf = (char *)buf + n, len -= n;
    }
    return true;
}

// ---- instructions that ended a run ----

struct insn { uint8_t b[15]; int n, at; bool rep, opsize, adsize, rex_there; uint8_t rex; const struct seg *seg; };

static uint64_t inject(struct vcpu *v, int vector, bool has_error, uint32_t error)
{
    v->c->event = (uint64_t)vector | 3 << 8 | (has_error ? EVENT_ERROR : 0) | EVENT_VALID | (uint64_t)error << 32;
    return 0;
}

static void fetch(struct vcpu *v, struct insn *i) // the instruction at rip, up to its first opcode byte at i->at
{
    const struct vmcb *c = v->c;
    uint64_t at = long_mode(v) ? c->rip : (uint32_t)(c->cs.base + c->rip);
    memset(i, 0, sizeof(*i));
    int first = (int)(PAGE_SIZE - at % PAGE_SIZE);
    if (first >= 15)
        i->n = virt_copy(v, at, i->b, 15, false) ? 15 : 0;
    else if (virt_copy(v, at, i->b, (size_t)first, false))
        i->n = virt_copy(v, at + (uint64_t)first, i->b + first, (size_t)(15 - first), false) ? 15 : first;
    for (; i->at < i->n; i->at++)
        switch (i->b[i->at])
        {
        case 0x66: i->opsize = true; break;
        case 0x67: i->adsize = true; break;
        case 0xF2: case 0xF3: i->rep = true; break;
        case 0x26: i->seg = &c->es; break;
        case 0x2E: i->seg = &c->cs; break;
        case 0x36: i->seg = &c->ss; break;
        case 0x3E: i->seg = &c->ds; break;
        case 0x64: i->seg = &c->fs; break;
        case 0x65: i->seg = &c->gs; break;
        case 0xF0: break;
        default:
            if (long_mode(v) && (i->b[i->at] & 0xF0) == 0x40)
                i->rex = i->b[i->at++], i->rex_there = true;
            return;
        }
}

static void go_to(struct vcpu *v, uint64_t rip)
{
    v->c->rip = long_mode(v) ? rip : (uint32_t)rip;
    v->c->int_shadow = 0;
}

static void skip(struct vcpu *v, int opcode) // past this instruction, whose opcode has that many bytes
{
    struct insn i;
    fetch(v, &i);
    go_to(v, v->c->rip + (uint64_t)(i.at + opcode));
}

static uint64_t mask_of(int size) { return size == 8 ? ~0ULL : (1ULL << size * 8) - 1; }

static uint64_t reg_get(const struct vcpu *v, int reg, int size, bool rex)
{
    if (size == 1 && !rex && reg >= 4 && reg < 8) // ah, ch, dh, bh
        return v->gpr[reg - 4] >> 8 & 0xFF;
    return v->gpr[reg] & mask_of(size);
}

static void reg_set(struct vcpu *v, int reg, int size, bool rex, uint64_t value)
{
    if (size == 1 && !rex && reg >= 4 && reg < 8)
        v->gpr[reg - 4] = (v->gpr[reg - 4] & ~0xFF00ULL) | (value & 0xFF) << 8;
    else if (size >= 4) // a 32-bit result clears the upper half
        v->gpr[reg] = value & mask_of(size);
    else
        v->gpr[reg] = (v->gpr[reg] & ~mask_of(size)) | (value & mask_of(size));
}

static uint64_t alu(struct vcpu *v, int op, uint64_t a, uint64_t b, int size) // add or adc sbb and sub xor cmp, and the flags
{
    uint64_t m = mask_of(size), top = 1ULL << (size * 8 - 1), carry = v->c->rflags & 1, r;
    bool cf = false, of = false;
    switch (op)
    {
    case 0: case 2:
        carry = op == 2 ? carry : 0;
        r = (a + b + carry) & m;
        cf = r < a || (carry && r == a);
        of = (a ^ r) & (b ^ r) & top;
        break;
    case 1: r = a | b; break;
    case 4: r = a & b; break;
    case 6: r = a ^ b; break;
    default:
        carry = op == 3 ? carry : 0;
        r = (a - b - carry) & m;
        cf = a < b || (carry && a == b);
        of = (a ^ b) & (a ^ r) & top;
    }
    uint64_t f = v->c->rflags & ~0x8D5ULL;
    f |= cf | (__builtin_parity((unsigned)(r & 0xFF)) ? 0 : 4) | ((a ^ b ^ r) & 0x10) | (r == 0 ? 0x40 : 0) | (r & top ? 0x80 : 0) | (of ? 0x800 : 0);
    v->c->rflags = f;
    return r;
}

static int modrm_length(const struct insn *i, int at, bool wide) // ModRM, SIB and displacement; wide: 32- and 64-bit addresses
{
    int mod = i->b[at] >> 6, rm = i->b[at] & 7;
    if (mod == 3)
        return 1;
    if (!wide)
        return 1 + (mod == 1 ? 1 : mod == 2 || rm == 6 ? 2 : 0);
    int n = 1;
    bool disp32 = mod == 2 || (mod == 0 && rm == 5);
    if (rm == 4)
        n++, disp32 = disp32 || (mod == 0 && (i->b[at + 1] & 7) == 5);
    return n + (mod == 1 ? 1 : disp32 ? 4 : 0);
}

static int exit_with(struct vcpu *v, uint32_t reason) { v->run->exit_reason = reason; return 1; }

static int internal_error(struct vcpu *v)
{
    v->run->internal.suberror = 1, v->run->internal.ndata = 0; // KVM_INTERNAL_ERROR_EMULATION
    return exit_with(v, EXIT_INTERNAL);
}

static int device(struct vcpu *v, uint64_t gpa, int len, bool write, uint64_t value)
{
    v->run->mmio.gpa = gpa;
    memset(v->run->mmio.data, 0, 8);
    if (write)
        memcpy(v->run->mmio.data, &value, (size_t)len);
    v->run->mmio.len = (uint32_t)len;
    v->run->mmio.is_write = write;
    v->waiting = write ? IDLE : MMIO_READ;
    return exit_with(v, EXIT_MMIO);
}

static void step(struct vcpu *v, int reg, int size, uint64_t mask) // rsi, rdi or (size -1, always down) rcx of a string instruction
{
    uint64_t d = reg == RCX || (v->c->rflags & 1 << 10) ? -(uint64_t)size : (uint64_t)size, r = (v->gpr[reg] & mask) + d;
    v->gpr[reg] = mask == 0xFFFFFFFF ? (uint32_t)r : (v->gpr[reg] & ~mask) | (r & mask);
}

static void string_done(struct vcpu *v, const struct mmio_op *o) // one element of it: the instruction runs again for the next
{
    if (o->rep)
        step(v, RCX, 1, o->mask);
    if (!o->rep || (v->gpr[RCX] & o->mask) == 0)
        go_to(v, o->next);
}

static int movs_store(struct vcpu *v, const struct mmio_op *o, uint64_t value) // where MOVS puts what it read
{
    uint64_t to = (v->gpr[RDI] & o->mask) + (long_mode(v) ? 0 : v->c->es.base), gpa;
    if (!guest_virt(v, to, &gpa))
        return v->c->cr2 = to, inject(v, 14, true, 2), 0;
    step(v, RSI, o->size, o->mask), step(v, RDI, o->size, o->mask);
    string_done(v, o);
    return guest_copy(v->vm, gpa, &value, (size_t)o->size, true) ? 0 : device(v, gpa, o->size, true, value);
}

static int mmio_answer(struct vcpu *v) // the device's data is there; 1: there is something for it again
{
    const struct mmio_op o = v->op;
    uint64_t data = 0;
    memcpy(&data, v->run->mmio.data, (size_t)o.size);
    v->waiting = IDLE;
    switch (o.op)
    {
    case OP_LOAD:
        if (o.sign && data >> (o.size * 8 - 1) & 1)
            data |= ~mask_of(o.size);
        reg_set(v, o.reg, o.dsize, o.rex, data);
        break;
    case OP_ALU_TO_REG:
        data = alu(v, o.alu, reg_get(v, o.reg, o.size, o.rex), data, o.size);
        if (o.alu != 7)
            reg_set(v, o.reg, o.size, o.rex, data);
        break;
    case OP_ALU_TO_MEM:
        data = alu(v, o.alu == 8 ? 4 : o.alu, data, o.src, o.size); // 8: TEST
        go_to(v, o.next);
        return o.alu < 7 ? device(v, o.gpa, o.size, true, data) : 0;
    case OP_XCHG:
        reg_set(v, o.reg, o.size, o.rex, data);
        go_to(v, o.next);
        return device(v, o.gpa, o.size, true, o.src);
    case OP_UNARY: // inc, dec, not, neg
    {
        uint64_t carry = v->c->rflags & 1;
        data = o.alu == 2 ? ~data & mask_of(o.size) : o.alu == 3 ? alu(v, 5, 0, data, o.size) : alu(v, o.alu == 0 ? 0 : 5, data, 1, o.size);
        if (o.alu < 2)
            v->c->rflags = (v->c->rflags & ~1ULL) | carry;
        go_to(v, o.next);
        return device(v, o.gpa, o.size, true, data);
    }
    case OP_MOVS:
        return movs_store(v, &o, data);
    default:
        break;
    }
    go_to(v, o.next);
    return 0;
}

// The guest touched gpa, where there is no memory: what its instruction does with a device's register. 0: go on, 1: exit
static int mmio(struct vcpu *v, uint64_t gpa)
{
    struct insn i;
    fetch(v, &i);
    const uint8_t *b = i.b;
    int at = i.at;
    if (i.n == 0 || at + 2 > i.n)
        return internal_error(v);
    bool lm = long_mode(v), big = v->c->cs.attrib & 1 << 10;
    int word = i.rex & 8 ? 8 : (lm || big) != i.opsize ? 4 : 2, code = b[at++];
    bool wide = lm || big != i.adsize;
    struct mmio_op o = { .gpa = gpa, .rex = i.rex_there, .rep = i.rep, .size = word, .dsize = word,
                         .mask = lm ? (i.adsize ? 0xFFFFFFFF : ~0ULL) : wide ? 0xFFFFFFFF : 0xFFFF };
    if (code == 0x0F)
    {
        code = b[at++];
        if ((code & 0xF6) != 0xB6) // movzx, movsx
            return internal_error(v);
        o.op = OP_LOAD, o.size = code & 1 ? 2 : 1, o.sign = code & 8;
    }
    else if (code >= 0xA0 && code <= 0xA3) // rax and an address in the instruction
    {
        o.size = o.dsize = code & 1 ? word : 1;
        o.op = code & 2 ? OP_STORE : OP_LOAD;
        o.src = reg_get(v, RAX, o.size, true), o.rex = true;
        at += lm ? (i.adsize ? 4 : 8) : wide ? 4 : 2;
        o.next = v->c->rip + (uint64_t)at;
        goto run;
    }
    else if (code == 0xAA || code == 0xAB || code == 0xA4 || code == 0xA5)
    {
        o.size = code & 1 ? word : 1;
        o.next = v->c->rip + (uint64_t)at;
        if (code >= 0xAA)
        {
            step(v, RDI, o.size, o.mask);
            string_done(v, &o);
            return device(v, gpa, o.size, true, reg_get(v, RAX, o.size, true));
        }
        o.op = OP_MOVS;
        uint64_t from = (v->gpr[RSI] & o.mask) + (lm && i.seg != &v->c->fs && i.seg != &v->c->gs ? 0 : (i.seg ? i.seg : &v->c->ds)->base), where, value = 0;
        if (!guest_virt(v, from, &where))
            return v->c->cr2 = from, inject(v, 14, true, 0), 0;
        if (guest_copy(v->vm, where, &value, (size_t)o.size, false))
            return movs_store(v, &o, value);
        v->op = o;
        return device(v, where, o.size, false, 0);
    }
    else if (code < 0x40 && (code & 7) < 4) // the eight of alu
        o.op = code & 2 ? OP_ALU_TO_REG : OP_ALU_TO_MEM, o.alu = code >> 3, o.size = code & 1 ? word : 1;
    else
        switch (code)
        {
        case 0x88: case 0x89: o.op = OP_STORE; break;
        case 0x8A: case 0x8B: o.op = OP_LOAD; break;
        case 0xC6: case 0xC7: o.op = OP_STORE; break;
        case 0x80: case 0x81: case 0x83: o.op = OP_ALU_TO_MEM; break;
        case 0x84: case 0x85: o.op = OP_ALU_TO_MEM, o.alu = 8; break;
        case 0x86: case 0x87: o.op = OP_XCHG; break;
        case 0xF6: case 0xF7: case 0xFE: case 0xFF: o.op = OP_UNARY; break;
        default: return internal_error(v);
        }
    if (code < 0x100 && !(b[i.at] == 0x0F))
        o.size = code & 1 ? word : 1, o.dsize = o.size;
    int digit = b[at] >> 3 & 7;
    o.reg = digit | (i.rex & 4 ? 8 : 0);
    if (b[at] >> 6 == 3)
        return internal_error(v); // no memory in it: the page went away meanwhile, or the code did
    at += modrm_length(&i, at, wide);
    o.src = reg_get(v, o.reg, o.size, o.rex);
    bool immediate = b[i.at] == 0xC6 || b[i.at] == 0xC7 || (b[i.at] >= 0x80 && b[i.at] <= 0x83);
    if (o.op == OP_UNARY)
    {
        if (b[i.at] >= 0xFE)
            o.alu = digit; // inc, dec
        else if (digit < 2)
            o.op = OP_ALU_TO_MEM, o.alu = 8, immediate = true; // test with a number
        else
            o.alu = digit; // 2 not, 3 neg
        if (o.op == OP_UNARY && (digit > 3 || (b[i.at] >= 0xFE && digit > 1)))
            return internal_error(v);
    }
    else if (immediate && b[i.at] < 0xC0)
        o.alu = digit;
    if (immediate)
    {
        int n = o.size == 1 || b[i.at] == 0x83 ? 1 : o.size == 2 ? 2 : 4;
        int64_t value = 0;
        if (at + n > i.n)
            return internal_error(v);
        memcpy(&value, b + at, (size_t)n);
        value = (int64_t)((uint64_t)value << (64 - 8 * n)) >> (64 - 8 * n);
        o.src = (uint64_t)value & mask_of(o.size);
        at += n;
    }
    if (at > i.n)
        return internal_error(v);
    o.next = v->c->rip + (uint64_t)at;
run:
    if (o.op == OP_STORE)
    {
        go_to(v, o.next);
        return device(v, gpa, o.size, true, o.src);
    }
    v->op = o;
    return device(v, gpa, o.size, false, 0);
}

static int port_io(struct vcpu *v)
{
    struct vmcb *c = v->c;
    uint64_t how = c->exit_info1;
    bool in = how & 1, string = how & 4, rep = how & 8;
    uint32_t size = how & 0x10 ? 1 : how & 0x20 ? 2 : 4, count = 1;
    uint8_t *data = PHYS_TO_VIRT(v->pages[1]);
    v->run->io.direction = !in, v->run->io.size = (uint8_t)size, v->run->io.port = (uint16_t)(how >> 16);
    v->run->io.data_offset = PAGE_SIZE;
    if (!string)
    {
        memcpy(data, &v->gpr[RAX], 4);
        v->op.size = (int)size;
        go_to(v, c->exit_info2);
        v->waiting = in ? IO_IN : IDLE;
    }
    else
    {
        struct insn i;
        fetch(v, &i);
        bool lm = long_mode(v), big = c->cs.attrib & 1 << 10; // exit_info1 has the address's size too, but not in QEMU's imitation
        uint64_t mask = lm ? (i.adsize ? 0xFFFFFFFF : ~0ULL) : big != i.adsize ? 0xFFFFFFFF : 0xFFFF;
        v->op = (struct mmio_op){ .size = (int)size, .mask = mask, .rep = rep, .next = c->exit_info2 };
        if (rep && (v->gpr[RCX] & mask) == 0)
            return go_to(v, c->exit_info2), 0;
        if (rep) // as many as fit
            count = (v->gpr[RCX] & mask) < PAGE_SIZE / size ? (uint32_t)(v->gpr[RCX] & mask) : (uint32_t)(PAGE_SIZE / size);
        if (!in)
        {
            uint64_t base = long_mode(v) && i.seg != &c->fs && i.seg != &c->gs ? 0 : (i.seg ? i.seg : &c->ds)->base;
            for (uint32_t n = 0; n < count; n++)
            {
                uint64_t from = base + (v->gpr[RSI] & mask);
                if (!virt_copy(v, from, data + n * size, size, false))
                {
                    if (n == 0)
                        return c->cr2 = from, inject(v, 14, true, 0), 0;
                    count = n; // the rest when the instruction runs again
                    break;
                }
                step(v, RSI, (int)size, mask);
                string_done(v, &v->op);
            }
        }
        else
            v->waiting = IO_STRING_IN;
    }
    v->run->io.count = count;
    return exit_with(v, EXIT_IO);
}

static void io_answer(struct vcpu *v)
{
    const uint8_t *data = PHYS_TO_VIRT(v->pages[1]);
    if (v->waiting == IO_IN)
    {
        uint64_t value = 0; // the size is ours: user space may change what is in v->run at any time
        memcpy(&value, data, (size_t)v->op.size);
        reg_set(v, RAX, v->op.size, true, value);
    }
    else
        for (uint32_t n = 0; n < v->run->io.count && n < PAGE_SIZE / (uint32_t)v->op.size; n++)
        {
            uint64_t to = (long_mode(v) ? 0 : v->c->es.base) + (v->gpr[RDI] & v->op.mask);
            virt_copy(v, to, (void *)(data + n * (uint32_t)v->op.size), (size_t)v->op.size, true); // shortcut: a page that isn't there loses it
            step(v, RDI, v->op.size, v->op.mask);
            string_done(v, &v->op);
        }
    v->waiting = IDLE;
}

// ---- CPUID and the MSRs ----

static void host_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) // what a guest may see of ours
{
    cpuid(leaf, sub, r);
    if (leaf == 1)
    {
        r[2] &= ~(1u << 3 | 1u << 5 | 1u << 6 | 1u << 12 | 1u << 15 | 1u << 21 | 1u << 24 | 1u << 26 | 1u << 27 | 1u << 28 | 1u << 29); // MONITOR, VMX,
        r[1] &= 0xFFFF;                          // SMX, FMA, PDCM, x2APIC, the TSC deadline, XSAVE and what needs it: this kernel doesn't keep AVX's registers
        r[3] &= ~(1u << 7 | 1u << 14 | 1u << 21 | 1u << 22 | 1u << 28 | 1u << 29); // machine checks: they are ours
    }
    else if (leaf == 7)
        r[1] = sub == 0 ? r[1] & (1u << 0 | 1u << 3 | 1u << 7 | 1u << 8 | 1u << 9 | 1u << 18 | 1u << 19 | 1u << 20) : 0, r[0] = r[2] = r[3] = 0;
    else if (leaf == 0xD || leaf == 0xA || leaf == 5 || leaf == 6)
        r[0] = r[1] = r[2] = r[3] = 0;
    else if (leaf == 0x80000001)
        r[2] &= 0x1F9, r[2] &= ~(1u << 2), r[3] &= ~(1u << 7 | 1u << 14 | 1u << 27); // no SVM inside, no machine checks, no RDTSCP
    else if (leaf == 0x8000000A)
        r[0] = r[1] = r[2] = r[3] = 0;
}

static void guest_cpuid(struct vcpu *v)
{
    uint32_t leaf = (uint32_t)v->gpr[RAX], sub = (uint32_t)v->gpr[RCX];
    const struct kvm_cpuid *e = NULL;
    for (uint32_t i = 0; i < v->ncpuid && e == NULL; i++)
        if (v->cpuid[i].function == leaf && (!(v->cpuid[i].flags & 1) || v->cpuid[i].index == sub))
            e = &v->cpuid[i];
    v->gpr[RAX] = e ? e->eax : 0, v->gpr[RBX] = e ? e->ebx : 0, v->gpr[RCX] = e ? e->ecx : 0, v->gpr[RDX] = e ? e->edx : 0;
}

static const uint32_t msrs[] = { 0x10, 0x1B, 0x174, 0x175, 0x176, 0x1A0, 0x277, 0xC0000080, 0xC0000081, 0xC0000082, 0xC0000083, 0xC0000084, 0xC0000100, 0xC0000101, 0xC0000102 };
#define NMSRS (sizeof(msrs) / sizeof(msrs[0]))

static uint64_t *msr_place(struct vcpu *v, uint32_t index)
{
    struct vmcb *c = v->c;
    switch (index)
    {
    case 0x1B: return &v->apic_base;
    case 0x174: return &c->sysenter_cs;
    case 0x175: return &c->sysenter_esp;
    case 0x176: return &c->sysenter_eip;
    case 0x1A0: return &v->misc_enable;
    case 0x277: return &c->pat;
    case 0xC0000081: return &c->star;
    case 0xC0000082: return &c->lstar;
    case 0xC0000083: return &c->cstar;
    case 0xC0000084: return &c->sfmask;
    case 0xC0000100: return &c->fs.base;
    case 0xC0000101: return &c->gs.base;
    case 0xC0000102: return &c->kernel_gs;
    case 0x2FF: return &v->mtrr[0];
    case 0x250: return &v->mtrr[1];
    case 0x258: case 0x259: return &v->mtrr[2 + index - 0x258];
    }
    return index >= 0x268 && index <= 0x26F ? &v->mtrr[4 + index - 0x268] : index >= 0x200 && index <= 0x20F ? &v->mtrr[12 + index - 0x200] : NULL;
}

static bool msr_read(struct vcpu *v, uint32_t index, uint64_t *value)
{
    uint64_t *p = msr_place(v, index);
    if (p != NULL)
        *value = *p;
    else if (index == 0x10)
        *value = rdtsc() + v->c->tsc_offset;
    else if (index == 0xC0000080)
        *value = v->c->efer & ~EFER_SVME;
    else if (index == 0xFE)
        *value = 0x508; // MTRRcap: eight variable ranges, fixed ones, write combining
    else if (index == 0x8B || index == 0x17 || index == 0x179 || index == 0x17A || index == 0xC0010015 || index == 0xC001001F)
        *value = 0; // microcode, machine checks and AMD's settings: nothing there
    else
        return false;
    return true;
}

static bool canonical(uint64_t a) { return a >> 47 == 0 || a >> 47 == 0x1FFFF; }

static bool msr_write(struct vcpu *v, uint32_t index, uint64_t value)
{
    uint64_t *p = msr_place(v, index);
    if (index == 0x277)
        for (int i = 0; i < 8; i++)
        {
            uint8_t type = (uint8_t)(value >> 8 * i);
            if (type > 7 || type == 2 || type == 3)
                return false;
        }
    if ((index == 0xC0000100 || index == 0xC0000101 || index == 0xC0000102 || index == 0xC0000082 || index == 0xC0000083 || index == 0x175 || index == 0x176) && !canonical(value))
        return false;
    if (p != NULL)
        *p = value;
    else if (index == 0x10)
        v->c->tsc_offset = value - rdtsc();
    else if (index == 0xC0000080 && !(value & ~EFER_ALLOWED))
        v->c->efer = value | EFER_SVME;
    else
        return index == 0x8B || index == 0x79 || index == 0x17A || index == 0xC0010015 || index == 0xC001001F;
    return true;
}

static void guest_msr(struct vcpu *v)
{
    uint32_t index = (uint32_t)v->gpr[RCX];
    uint64_t value;
    if (v->c->exit_info1 == 1)
    {
        value = v->gpr[RDX] << 32 | (uint32_t)v->gpr[RAX];
        if (index == 0xC0000080) // LMA is the cpu's to change
            value = (value & ~EFER_LMA) | (v->c->efer & EFER_LMA);
        if (!msr_write(v, index, value))
        {
            inject(v, 13, true, 0);
            return;
        }
    }
    else
    {
        if (!msr_read(v, index, &value))
        {
            inject(v, 13, true, 0);
            return;
        }
        v->gpr[RAX] = (uint32_t)value, v->gpr[RDX] = value >> 32;
    }
    skip(v, 2);
}

static void guest_dr(struct vcpu *v)
{
    struct insn i;
    fetch(v, &i); // 0F 21 or 23, ModRM
    if (i.at + 3 > i.n)
    {
        inject(v, 6, false, 0);
        return;
    }
    int dr = i.b[i.at + 2] >> 3 & 7, reg = (i.b[i.at + 2] & 7) | (i.rex & 1 ? 8 : 0);
    uint64_t *p = dr < 4 ? &v->dr[dr] : dr == 6 || dr == 4 ? &v->c->dr6 : &v->c->dr7;
    if (i.b[i.at + 1] == 0x21)
        reg_set(v, reg, long_mode(v) ? 8 : 4, true, *p);
    else if (p == &v->c->dr6)
        *p = (v->gpr[reg] & 0xE00F) | 0xFFFF0FF0;
    else if (p == &v->c->dr7)
        *p = 0x400; // kept off: DR0-3 are the host's while it runs
    else
        *p = v->gpr[reg];
    go_to(v, v->c->rip + (uint64_t)i.at + 3);
}

// ---- running ----

static bool interruptible(const struct vcpu *v) { return (v->c->rflags & RFLAGS_IF) && !(v->c->int_shadow & 1) && !(v->c->event & EVENT_VALID); }

static int exited(struct vcpu *v) // 0: go on, 1: to user space, or -errno
{
    struct vmcb *c = v->c;
    uint64_t code = c->exit_code;
    c->event = c->exit_int_info & EVENT_VALID ? c->exit_int_info : 0; // it was being delivered: again
    if ((c->event >> 8 & 7) == 4) // INT n runs again by itself
        c->event = 0;
    switch (code)
    {
    case 0x60: case 0x61: return 0; // an interrupt or NMI of ours, taken by now
    case 0x64: // it can take an interrupt now
        c->intercept1 &= ~INTERCEPT1_VINTR;
        c->int_ctl &= ~(uint64_t)V_WINDOW;
        return 0;
    case 0x40 + 1: return inject(v, 1, false, 0), 0; // #DB and #AC end the run so that a guest can't get stuck delivering them
    case 0x40 + 17: return inject(v, 17, true, 0), 0;
    case 0x40 + 18: return 0; // a machine check: ours
    case 0x72: guest_cpuid(v); skip(v, 2); return 0;
    case 0x76: case 0x89: skip(v, 2); return 0; // INVD, WBINVD: nothing of ours is uncached
    case 0x78:
        skip(v, 1);
        return v->irq >= 0 && interruptible(v) ? 0 : exit_with(v, EXIT_HLT);
    case 0x7B: return port_io(v);
    case 0x7C: guest_msr(v); return 0;
    case 0x7F: return exit_with(v, EXIT_SHUTDOWN); // a triple fault
    case 0x7D: return internal_error(v);
    case 0x400:
    {
        uint64_t gpa = c->exit_info2;
        enum map m = npt_map(v->vm, gpa, c->exit_info1 & 2);
        return m == MAPPED ? 0 : m == DEVICE ? mmio(v, gpa) : -EFAULT;
    }
    case ~0ULL:
        v->run->fail_entry.reason = code, v->run->fail_entry.cpu = v->cpu;
        return exit_with(v, EXIT_FAIL_ENTRY);
    }
    if (code >= 0x20 && code < 0x40)
        return guest_dr(v), 0;
    return inject(v, 6, false, 0), 0; // an instruction that isn't there
}

static int64_t enter(struct vcpu *v) // once, until something ends it
{
    struct vmcb *c = v->c;
    struct vm *vm = v->vm;
    if (!(c->event & EVENT_VALID))
    {
        if (v->nmi && !v->nmi_masked)
            c->event = 2 | 2 << 8 | EVENT_VALID, v->nmi = false; // shortcut: NMIs aren't held back until its IRET; when a guest gets many
        else if (v->irq >= 0 && interruptible(v))
            c->event = (uint64_t)v->irq | EVENT_VALID, v->irq = -1;
    }
    if ((v->irq >= 0 || v->run->request_interrupt_window) && !interruptible(v)) // end the run when it can take one
        c->intercept1 |= INTERCEPT1_VINTR, c->int_ctl |= V_WINDOW;

    uint64_t irq = irq_save();
    if (v->run->immediate_exit || signal_pending()) // again: the interrupt that came with it may have been taken since run() looked
    {
        irq_restore(irq);
        return 0;
    }
    uint32_t cpu = this_cpu()->id;
    svm_on(cpu);
    c->tlb_control = 0;
    if (v->asid_cpu != cpu || v->asid_gen != cpus[cpu].gen) // a number of its own, so the TLB keeps guests apart
    {
        if (cpus[cpu].next >= asids)
            cpus[cpu].next = 1, cpus[cpu].gen++, c->tlb_control = 1; // all used: from the start, with an empty TLB
        c->asid = cpus[cpu].next++;
        v->asid_cpu = cpu, v->asid_gen = cpus[cpu].gen;
    }
    v->cpu = cpu;
    __atomic_store_n(&v->in_guest, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&vm->changing, __ATOMIC_SEQ_CST))
    {
        __atomic_store_n(&v->in_guest, 0, __ATOMIC_SEQ_CST);
        irq_restore(irq);
        mutex_lock(&vm->lock); // until it is done
        mutex_unlock(&vm->lock);
        v->asid_gen = 0;
        return 0;
    }
    c->nested_cr3 = vm->npt;
    c->rax = v->gpr[RAX], c->rsp = v->gpr[RSP];
    svm_run(v->vmcb, v->gpr, cpus[cpu].host);
    v->gpr[RAX] = c->rax, v->gpr[RSP] = c->rsp;
    __atomic_store_n(&v->in_guest, 0, __ATOMIC_SEQ_CST);
    irq_restore(irq); // the interrupt that ended it comes in here
    return exited(v);
}

static int64_t run(struct vcpu *v)
{
    struct kvm_run *r = v->run;
    if (v->vm->us != &thread_current_process()->mem)
        return -EIO;
    int64_t result = 0;
    if (v->waiting == MMIO_READ)
        result = mmio_answer(v);
    else if (v->waiting != IDLE)
        io_answer(v);
    v->c->int_ctl = (v->c->int_ctl & ~0xFULL) | (r->cr8 & 0xF);
    fpu_save(v->fpu + 1);
    fpu_restore(v->fpu);
    while (result == 0)
    {
        if (r->immediate_exit || signal_pending())
        {
            r->exit_reason = EXIT_INTR;
            result = -EINTR;
        }
        else if (r->request_interrupt_window && v->irq < 0 && interruptible(v))
            result = exit_with(v, EXIT_IRQ_WINDOW);
        else
            result = enter(v);
    }
    fpu_save(v->fpu);
    fpu_restore(v->fpu + 1);
    r->if_flag = (v->c->rflags & RFLAGS_IF) != 0;
    r->ready_for_interrupt = v->irq < 0 && interruptible(v);
    r->cr8 = v->c->int_ctl & 0xF;
    r->apic_base = v->apic_base;
    return result == 1 ? 0 : result; // shortcut: pages a fork made copy-on-write part from the guest's; when a VM's program forks
}

// ---- the descriptors ----

static void vm_put(struct vm *vm)
{
    if (__atomic_sub_fetch(&vm->refs, 1, __ATOMIC_ACQ_REL) > 0)
        return;
    npt_free(vm->npt, 4);
    kfree(vm);
}

static void vcpu_close(struct file *f)
{
    struct vcpu *v = f->priv;
    mutex_lock(&v->vm->lock);
    for (int i = 0; i < VCPUS_MAX; i++)
        if (v->vm->vcpus[i] == v)
            v->vm->vcpus[i] = NULL;
    mutex_unlock(&v->vm->lock);
    vm_put(v->vm);
    pmm_free(v->vmcb);
    pmm_free(v->pages[0]), pmm_free(v->pages[1]);
    pmm_free(DIRECT_TO_PHYS(v->fpu));
    kfree(v);
}

static void seg_out(struct kvm_segment *k, const struct seg *s)
{
    uint16_t a = s->attrib;
    *k = (struct kvm_segment){ .base = s->base, .limit = s->limit, .selector = s->selector, .type = a & 15, .s = a >> 4 & 1, .dpl = a >> 5 & 3,
                               .present = a >> 7 & 1, .avl = a >> 8 & 1, .l = a >> 9 & 1, .db = a >> 10 & 1, .g = a >> 11 & 1, .unusable = !(a >> 7 & 1) };
}

static void seg_in(struct seg *s, const struct kvm_segment *k)
{
    *s = (struct seg){ .base = k->base, .limit = k->limit, .selector = k->selector,
                       .attrib = (uint16_t)((k->type & 15) | (k->s & 1) << 4 | (k->dpl & 3) << 5 | (k->present && !k->unusable ? 1 << 7 : 0) | (k->avl & 1) << 8 | (k->l & 1) << 9
                                            | (k->db & 1) << 10 | (k->g & 1) << 11) };
}

static int64_t give(uint64_t to, const void *from, size_t len) { return user_writable(to, len) ? user_copy((void *)to, from, len) : -EFAULT; }
static int64_t take(void *to, uint64_t from, size_t len) { return copy_from_user(to, from, len); }

static int64_t vcpu_msrs(struct vcpu *v, uint64_t arg, bool set) // -> how many worked
{
    uint32_t n;
    if (take(&n, arg, 4) < 0)
        return -EFAULT;
    if (n > 256)
        return -E2BIG;
    for (uint32_t i = 0; i < n; i++)
    {
        struct kvm_msr m;
        uint64_t at = arg + 8 + i * sizeof(m);
        if (take(&m, at, sizeof(m)) < 0)
            return -EFAULT;
        if (set ? !msr_write(v, m.index, m.data) : !msr_read(v, m.index, &m.data))
            return i;
        if (!set && give(at, &m, sizeof(m)) < 0)
            return -EFAULT;
    }
    return n;
}

static const uint8_t order[8] = { RAX, RBX, RCX, RDX, RSI, RDI, RSP, RBP }; // struct kvm_regs'

static int64_t vcpu_request(struct vcpu *v, uint32_t request, uint64_t arg)
{
    struct vmcb *c = v->c;
    union { struct kvm_regs regs; struct kvm_sregs s; struct kvm_fpu fpu; struct kvm_events e; struct kvm_debugregs d; uint32_t n[2]; } u;
    memset(&u, 0, sizeof(u));
    switch (request)
    {
    case 0xAE80: return run(v);
    case 0xAE81: // KVM_GET_REGS
        for (int i = 0; i < 8; i++)
            (&u.regs.rax)[i] = v->gpr[order[i]], u.regs.r[i] = v->gpr[8 + i];
        u.regs.rip = c->rip, u.regs.rflags = c->rflags;
        return give(arg, &u.regs, sizeof(u.regs));
    case 0xAE82:
        if (take(&u.regs, arg, sizeof(u.regs)) < 0)
            return -EFAULT;
        for (int i = 0; i < 8; i++)
            v->gpr[order[i]] = (&u.regs.rax)[i], v->gpr[8 + i] = u.regs.r[i];
        c->rip = u.regs.rip, c->rflags = (u.regs.rflags & 0x3F7FD5) | 2;
        return 0;
    case 0xAE83: // KVM_GET_SREGS
        seg_out(&u.s.cs, &c->cs), seg_out(&u.s.ds, &c->ds), seg_out(&u.s.es, &c->es), seg_out(&u.s.fs, &c->fs), seg_out(&u.s.gs, &c->gs);
        seg_out(&u.s.ss, &c->ss), seg_out(&u.s.tr, &c->tr), seg_out(&u.s.ldt, &c->ldt);
        u.s.gdt = (struct kvm_dtable){ .base = c->gdt.base, .limit = (uint16_t)c->gdt.limit };
        u.s.idt = (struct kvm_dtable){ .base = c->idt.base, .limit = (uint16_t)c->idt.limit };
        u.s.cr0 = c->cr0, u.s.cr2 = c->cr2, u.s.cr3 = c->cr3, u.s.cr4 = c->cr4, u.s.cr8 = c->int_ctl & 0xF, u.s.efer = c->efer & ~EFER_SVME, u.s.apic_base = v->apic_base;
        if (v->irq >= 0)
            u.s.interrupts[v->irq / 64] = 1ULL << v->irq % 64;
        return give(arg, &u.s, sizeof(u.s));
    case 0xAE84:
        if (take(&u.s, arg, sizeof(u.s)) < 0)
            return -EFAULT;
        if (u.s.efer & ~EFER_ALLOWED)
            return -EINVAL;
        seg_in(&c->cs, &u.s.cs), seg_in(&c->ds, &u.s.ds), seg_in(&c->es, &u.s.es), seg_in(&c->fs, &u.s.fs), seg_in(&c->gs, &u.s.gs);
        seg_in(&c->ss, &u.s.ss), seg_in(&c->tr, &u.s.tr), seg_in(&c->ldt, &u.s.ldt);
        c->cpl = u.s.cr0 & CR0_PE ? u.s.ss.dpl & 3 : 0;
        c->gdt = (struct seg){ .base = u.s.gdt.base, .limit = u.s.gdt.limit }, c->idt = (struct seg){ .base = u.s.idt.base, .limit = u.s.idt.limit };
        c->cr0 = u.s.cr0, c->cr2 = u.s.cr2, c->cr3 = u.s.cr3, c->cr4 = u.s.cr4, c->efer = u.s.efer | EFER_SVME;
        c->int_ctl = (c->int_ctl & ~0xFULL) | (u.s.cr8 & 0xF);
        v->run->cr8 = u.s.cr8 & 0xF, v->apic_base = u.s.apic_base;
        v->irq = -1;
        for (int i = 0; i < 256; i++)
            if (u.s.interrupts[i / 64] >> i % 64 & 1)
                v->irq = i;
        v->asid_gen = 0; // its TLB entries belong to the old CR3
        return 0;
    case 0xAE86: // KVM_INTERRUPT
        if (take(&u.n, arg, 4) < 0)
            return -EFAULT;
        if (u.n[0] > 255)
            return -EINVAL;
        if (v->irq >= 0)
            return -EEXIST;
        v->irq = (int)u.n[0];
        return 0;
    case 0xAE88: return vcpu_msrs(v, arg, false);
    case 0xAE89: return vcpu_msrs(v, arg, true);
    case 0xAE8B: return 0;        // KVM_SET_SIGNAL_MASK: immediate_exit does what it is for
    case 0xAE8C: // KVM_GET_FPU
    {
        const uint8_t *x = v->fpu->bytes;
        for (int i = 0; i < 8; i++)
            memcpy(u.fpu.fpr[i], x + 32 + 16 * i, 16);
        memcpy(u.fpu.xmm, x + 160, 256);
        memcpy(&u.fpu.fcw, x, 2), memcpy(&u.fpu.fsw, x + 2, 2), u.fpu.ftwx = x[4], memcpy(&u.fpu.last_opcode, x + 6, 2);
        memcpy(&u.fpu.last_ip, x + 8, 8), memcpy(&u.fpu.last_dp, x + 16, 8), memcpy(&u.fpu.mxcsr, x + 24, 4);
        return give(arg, &u.fpu, sizeof(u.fpu));
    }
    case 0xAE8D:
    {
        if (take(&u.fpu, arg, sizeof(u.fpu)) < 0)
            return -EFAULT;
        uint8_t *x = v->fpu->bytes;
        for (int i = 0; i < 8; i++)
            memcpy(x + 32 + 16 * i, u.fpu.fpr[i], 16);
        memcpy(x + 160, u.fpu.xmm, 256);
        memcpy(x, &u.fpu.fcw, 2), memcpy(x + 2, &u.fpu.fsw, 2), x[4] = u.fpu.ftwx, memcpy(x + 6, &u.fpu.last_opcode, 2);
        memcpy(x + 8, &u.fpu.last_ip, 8), memcpy(x + 16, &u.fpu.last_dp, 8), memcpy(x + 24, &u.fpu.mxcsr, 4);
        fpu_sanitize(v->fpu);
        return 0;
    }
    case 0xAEA4: // KVM_GET_XSAVE: FXSAVE's 512 bytes, a header that says x87 and SSE are there, and nothing after it
    {
        static const uint8_t nothing[PAGE_SIZE - 520];
        const uint64_t parts = 3;
        return give(arg, v->fpu, 512) < 0 || give(arg + 512, &parts, 8) < 0 || give(arg + 520, nothing, sizeof(nothing)) < 0 ? -EFAULT : 0;
    }
    case 0xAEA5:
    {
        struct fpu_state new = fpu_default;
        uint8_t in[520], *x = new.bytes;
        if (take(in, arg, sizeof(in)) < 0)
            return -EFAULT;
        if (in[512] & 1) // a part that isn't there is as after a reset
            memcpy(x, in, 24), memcpy(x + 32, in + 32, 128);
        if (in[512] & 2)
            memcpy(x + 24, in + 24, 4), memcpy(x + 160, in + 160, 256);
        fpu_sanitize(&new);
        *v->fpu = new;
        return 0;
    }
    case 0xAE90: // KVM_SET_CPUID2
        if (take(&u.n, arg, 8) < 0)
            return -EFAULT;
        if (u.n[0] > CPUIDS_MAX)
            return -E2BIG;
        v->ncpuid = 0;
        if (take(v->cpuid, arg + 8, u.n[0] * sizeof(v->cpuid[0])) < 0)
            return -EFAULT;
        v->ncpuid = u.n[0];
        return 0;
    case 0xAE98: return give(arg, &v->mp_state, 4);
    case 0xAE99: return take(&v->mp_state, arg, 4);
    case 0xAE9A: v->nmi = true; return 0;
    case 0xAE9F: // KVM_GET_VCPU_EVENTS
        if (c->event & EVENT_VALID)
        {
            if ((c->event >> 8 & 7) == 2)
                u.e.nmi.injected = 1;
            else if ((c->event >> 8 & 7) == 3)
                u.e.exception.injected = 1, u.e.exception.nr = (uint8_t)c->event, u.e.exception.has_error = (c->event & EVENT_ERROR) != 0, u.e.exception.error = (uint32_t)(c->event >> 32);
            else
                u.e.interrupt.injected = 1, u.e.interrupt.nr = (uint8_t)c->event;
        }
        if (v->irq >= 0 && !u.e.interrupt.injected) // QEMU keeps it by these alone, not by KVM_GET_SREGS' bitmap
            u.e.interrupt.injected = 1, u.e.interrupt.nr = (uint8_t)v->irq;
        u.e.interrupt.shadow = c->int_shadow & 1;
        u.e.nmi.pending = v->nmi, u.e.nmi.masked = v->nmi_masked;
        return give(arg, &u.e, sizeof(u.e));
    case 0xAEA0:
        if (take(&u.e, arg, sizeof(u.e)) < 0)
            return -EFAULT;
        c->event = 0;
        v->irq = u.e.interrupt.injected ? u.e.interrupt.nr : -1;
        if (u.e.nmi.injected)
            c->event = 2 | 2 << 8 | EVENT_VALID;
        else if (u.e.exception.injected && u.e.exception.nr < 32 && u.e.exception.nr != 2)
            inject(v, u.e.exception.nr, u.e.exception.has_error, u.e.exception.error);
        c->int_shadow = u.e.interrupt.shadow & 1;
        v->nmi = u.e.nmi.pending, v->nmi_masked = u.e.nmi.masked;
        return 0;
    case 0xAEA1:
        memcpy(u.d.db, v->dr, sizeof(v->dr));
        u.d.dr6 = c->dr6, u.d.dr7 = c->dr7;
        return give(arg, &u.d, sizeof(u.d));
    case 0xAEA2:
        if (take(&u.d, arg, sizeof(u.d)) < 0)
            return -EFAULT;
        memcpy(v->dr, u.d.db, sizeof(v->dr));
        return 0;
    }
    return -ENOTTY;
}

static int64_t vcpu_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    struct vcpu *v = f->priv;
    user_access_end(); // user_copy says when it needs it
    mutex_lock(&v->lock);
    int64_t r = vcpu_request(v, (uint32_t)request & 0xFFFF, arg);
    mutex_unlock(&v->lock);
    return r;
}

static const struct file_ops vcpu_ops = { .close = vcpu_close, .ioctl = vcpu_ioctl };

const uint64_t *kvm_run_pages(struct file *f, uint64_t *npages)
{
    *npages = 2;
    return f->ops == &vcpu_ops ? ((struct vcpu *)f->priv)->pages : NULL;
}

static int64_t vcpu_new(struct vm *vm, uint64_t id)
{
    if (id >= VCPUS_MAX)
        return -EINVAL;
    struct vcpu *v = kmalloc(sizeof(*v));
    memset(v, 0, sizeof(*v));
    v->lock = (struct mutex)MUTEX_INIT;
    v->vm = vm, v->irq = -1;
    uint64_t fpu = pmm_alloc_user();
    v->vmcb = pmm_alloc_user(), v->pages[0] = pmm_alloc_user(), v->pages[1] = pmm_alloc_user();
    bool ok = v->vmcb && v->pages[0] && v->pages[1] && fpu;
    mutex_lock(&vm->lock);
    int64_t err = !ok ? -ENOMEM : vm->vcpus[id] != NULL ? -EEXIST : 0;
    if (err == 0)
        vm->vcpus[id] = v;
    mutex_unlock(&vm->lock);
    if (err != 0)
    {
        uint64_t pages[] = { v->vmcb, v->pages[0], v->pages[1], fpu };
        for (int i = 0; i < 4; i++)
            if (pages[i])
                pmm_free(pages[i]);
        kfree(v);
        return err;
    }
    v->fpu = PHYS_TO_VIRT(fpu);
    memcpy(v->fpu, &fpu_default, sizeof(fpu_default));
    v->run = PHYS_TO_VIRT(v->pages[0]);
    v->apic_base = 0xFEE00800 | (id == 0 ? 0x100 : 0);
    v->misc_enable = 1;

    struct vmcb *c = v->c = PHYS_TO_VIRT(v->vmcb);
    c->dr_read = c->dr_write = 0xFFFF;
    c->exceptions = 1u << 1 | 1u << 17 | 1u << 18;
    c->intercept1 = INTERCEPT1, c->intercept2 = INTERCEPT2;
    c->iopm = vmm_symbol_phys(io_map), c->msrpm = vmm_symbol_phys(msr_map);
    c->int_ctl = V_INTR_MASKING;
    c->nested = 1;
    c->pat = 0x0007040600070406;
    // as a cpu starts: real mode, at the last 16 bytes below 4 GiB
    struct seg data = { .attrib = 0x93, .limit = 0xFFFF };
    c->es = c->ss = c->ds = c->fs = c->gs = data;
    c->cs = (struct seg){ .selector = 0xF000, .attrib = 0x9B, .limit = 0xFFFF, .base = 0xFFFF0000 };
    c->gdt = c->idt = (struct seg){ .limit = 0xFFFF };
    c->ldt = (struct seg){ .attrib = 0x82, .limit = 0xFFFF }, c->tr = (struct seg){ .attrib = 0x8B, .limit = 0xFFFF };
    c->efer = EFER_SVME, c->cr0 = 0x60000010, c->dr6 = 0xFFFF0FF0, c->dr7 = 0x400, c->rflags = 2, c->rip = 0xFFF0;
    v->gpr[RDX] = 0x600;
    __atomic_add_fetch(&vm->refs, 1, __ATOMIC_RELAXED);
    struct file *f = file_alloc(&vcpu_ops, SYS_STAT_CHR);
    f->priv = v;
    f->flags = O_RDWR;
    return fd_install(f, true);
}

// a slot of the guest's memory: made, moved or (size 0) taken away
static int64_t vm_region(struct vm *vm, const struct kvm_region *r)
{
    uint32_t slot = r->slot & 0xFFFF;
    if (slot >= SLOTS_MAX || r->slot >> 16 || (r->gpa | r->size | r->hva) % PAGE_SIZE != 0 || r->gpa + r->size < r->gpa || (r->gpa + r->size) >> 48
        || r->hva + r->size < r->hva || r->hva + r->size > USER_LIMIT)
        return -EINVAL;
    mutex_lock(&vm->lock);
    for (uint32_t i = 0; i < SLOTS_MAX && r->size > 0; i++)
        if (i != slot && vm->slots[i].size > 0 && r->gpa < vm->slots[i].gpa + vm->slots[i].size && vm->slots[i].gpa < r->gpa + r->size)
        {
            mutex_unlock(&vm->lock);
            return -EEXIST;
        }
    if (vm->slots[slot].size > 0)
    {
        // the guest must not see the old pages any more: everything is mapped anew. shortcut: also the other slots; only this one's
        // entries when a guest's devices move their memory often
        uint64_t fresh = pmm_alloc_user();
        if (fresh == 0)
        {
            mutex_unlock(&vm->lock);
            return -ENOMEM;
        }
        __atomic_store_n(&vm->changing, 1, __ATOMIC_SEQ_CST);
        for (int i = 0; i < VCPUS_MAX; i++)
            while (vm->vcpus[i] != NULL && __atomic_load_n(&vm->vcpus[i]->in_guest, __ATOMIC_SEQ_CST))
            {
                smp_reschedule(vm->vcpus[i]->cpu); // an interrupt there ends the run
                thread_yield();
            }
        uint64_t old = vm->npt;
        vm->npt = fresh;
        for (int i = 0; i < VCPUS_MAX; i++)
            if (vm->vcpus[i] != NULL)
                vm->vcpus[i]->asid_gen = 0;
        __atomic_store_n(&vm->changing, 0, __ATOMIC_SEQ_CST);
        npt_free(old, 4);
    }
    vm->slots[slot].gpa = r->gpa, vm->slots[slot].size = r->size, vm->slots[slot].hva = r->hva, vm->slots[slot].flags = r->flags;
    mutex_unlock(&vm->lock);
    return 0;
}

// QEMU's imitation of AMD-V now and then goes on as the guest after a run has ended: an interrupt comes in while they are off, or our
// own memory is looked up in the guest's tables. A Linux of one processor is reset by that now and then, of several always: none are offered
static bool imitated(void)
{
    uint32_t r[4];
    cpuid(1, 0, r);
    if (!(r[2] >> 31)) // no hypervisor below us
        return false;
    cpuid(0x40000000, 0, r);
    return r[1] == 0x54474354; // "TCGT"
}

static int64_t extension(uint64_t which)
{
    switch (which)
    {
    case 3: case 4: case 7: case 14: case 21: case 22: case 30: case 37: case 40: case 41: case 50: case 55: case 81: case 105: case 136:
        return 1; // user memory, TSS address, CPUID2, MP state, slots that go, NMI, slots side by side, identity map, internal errors' data, events,
                  // debug registers, XSAVE, read-only memory, asking a VM, immediate_exit
    case 9: case 66: case 128: return imitated() ? 1 : VCPUS_MAX;
    case 10: return SLOTS_MAX;
    }
    return 0;
}

static int64_t vm_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    struct vm *vm = f->priv;
    struct kvm_region r;
    user_access_end();
    if (vm->us != &thread_current_process()->mem)
        return -EIO;
    switch ((uint32_t)request & 0xFFFF)
    {
    case 0xAE03: return extension(arg);
    case 0xAE41: return vcpu_new(vm, arg);
    case 0xAE46: return take(&r, arg, sizeof(r)) < 0 ? -EFAULT : vm_region(vm, &r);
    case 0xAE47: case 0xAE48: return 0; // where VT-x would keep things
    case 0xAE42: // KVM_GET_DIRTY_LOG. shortcut: every page counts as written; note them when a screen's updates are too slow
    {
        struct { uint32_t slot, pad; uint64_t bits; } log;
        if (take(&log, arg, sizeof(log)) < 0)
            return -EFAULT;
        if (log.slot >= SLOTS_MAX || vm->slots[log.slot].size == 0)
            return -ENOENT;
        uint64_t bytes = (vm->slots[log.slot].size / PAGE_SIZE + 63) / 64 * 8, ones = ~0ULL;
        for (uint64_t i = 0; i < bytes; i += 8)
            if (give(log.bits + i, &ones, 8) < 0)
                return -EFAULT;
        return 0;
    }
    }
    return -ENOTTY;
}

static void vm_close(struct file *f) { vm_put(f->priv); }
static const struct file_ops vm_ops = { .close = vm_close, .ioctl = vm_ioctl };

static int64_t vm_new(void)
{
    struct vm *vm = kmalloc(sizeof(*vm));
    memset(vm, 0, sizeof(*vm));
    vm->npt = pmm_alloc_user();
    if (vm->npt == 0)
        return kfree(vm), -ENOMEM;
    vm->refs = 1, vm->lock = (struct mutex)MUTEX_INIT, vm->us = &thread_current_process()->mem;
    struct file *f = file_alloc(&vm_ops, SYS_STAT_CHR);
    f->priv = vm;
    return fd_install(f, true);
}

static int64_t kvm_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    (void)f;
    uint32_t n;
    user_access_end();
    switch ((uint32_t)request & 0xFFFF)
    {
    case 0xAE00: return 12; // the version, for ever
    case 0xAE01: return arg == 0 ? vm_new() : -EINVAL;
    case 0xAE02:
        if (take(&n, arg, 4) < 0 || give(arg, &(uint32_t){ NMSRS }, 4) < 0)
            return -EFAULT;
        return n < NMSRS ? -E2BIG : give(arg + 4, msrs, sizeof(msrs));
    case 0xAE03: return extension(arg);
    case 0xAE04: return 2 * PAGE_SIZE;
    case 0xAE05: // KVM_GET_SUPPORTED_CPUID
    {
        uint32_t max[4], count = 0;
        if (take(&n, arg, 4) < 0)
            return -EFAULT;
        for (uint32_t base = 0; ; base = 0x80000000)
        {
            cpuid(base, 0, max);
            for (uint32_t leaf = base; leaf <= max[0] && leaf < base + 0x20; leaf++)
                for (uint32_t sub = 0; sub < (leaf == 4 ? 4u : 1u); sub++)
                {
                    uint32_t r[4];
                    host_cpuid(leaf, sub, r);
                    struct kvm_cpuid e = { .function = leaf, .index = sub, .flags = leaf == 4 || leaf == 7, .eax = r[0], .ebx = r[1], .ecx = r[2], .edx = r[3] };
                    if (count >= n)
                        return -E2BIG;
                    if (give(arg + 8 + count++ * sizeof(e), &e, sizeof(e)) < 0)
                        return -EFAULT;
                }
            if (base != 0)
                break;
        }
        return give(arg, &count, 4);
    }
    }
    return -ENOTTY;
}

static const struct file_ops kvm_ops = { .ioctl = kvm_ioctl };

struct file *kvm_open(int64_t *err)
{
    if (!svm_there())
    {
        *err = -ENODEV;
        return NULL;
    }
    return file_alloc(&kvm_ops, SYS_STAT_CHR);
}
