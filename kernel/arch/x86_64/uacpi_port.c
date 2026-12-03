// The port layer between uACPI (lib/uacpi, vendored) and the kernel: uACPI's kernel API, plus
// the few calls the rest of the kernel makes into it (acpi.h). No other VEL OS file includes uACPI.
#include <stdint.h>
#include <stdbool.h>
#include <uacpi/kernel_api.h>
#include <uacpi/uacpi.h>
#include <uacpi/event.h>
#include <uacpi/sleep.h>
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "mm/heap.h"
#include "mm/vmm.h"
#include "fs/vfs.h"

// ---- memory, logging, tables ----

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out)
{
    *out = acpi_rsdp_phys();
    return UACPI_STATUS_OK;
}

// same flags as acpi.c's tables; MMIO opregions stay uncached through the firmware's MTRRs
void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len)
{
    return vmm_map_phys(addr, len, PTE_WRITE);
}

void uacpi_kernel_unmap(void *addr, uacpi_size len)
{
    (void)addr; // it stays mapped at its HHDM address, like everything else
    (void)len;
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *msg)
{
    static const char *const names[] = { "", "error", "warn", "info", "trace", "debug" };
    kprintf("acpi %s: %s", level <= UACPI_LOG_DEBUG ? names[level] : "?", msg); // msg ends in \n
}

void *uacpi_kernel_alloc(uacpi_size size) { return kmalloc(size); }
void uacpi_kernel_free(void *mem)         { if (mem != NULL) kfree(mem); }

// ---- PCI config space and I/O ports ----

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address a, uacpi_handle *out)
{
    volatile uint8_t *cfg = pci_config(a.segment, a.bus, a.device, a.function);
    if (cfg == NULL)
        return UACPI_STATUS_NOT_FOUND; // uACPI then reads all ones and drops writes
    *out = (uacpi_handle)cfg;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle h) { (void)h; }

#define CFG(h, off, type) (*(volatile type *)((volatile uint8_t *)(h) + (off)))
uacpi_status uacpi_kernel_pci_read8(uacpi_handle h, uacpi_size off, uacpi_u8 *v)   { *v = CFG(h, off, uint8_t);  return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_read16(uacpi_handle h, uacpi_size off, uacpi_u16 *v) { *v = CFG(h, off, uint16_t); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_read32(uacpi_handle h, uacpi_size off, uacpi_u32 *v) { *v = CFG(h, off, uint32_t); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_write8(uacpi_handle h, uacpi_size off, uacpi_u8 v)   { CFG(h, off, uint8_t) = v;  return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_write16(uacpi_handle h, uacpi_size off, uacpi_u16 v) { CFG(h, off, uint16_t) = v; return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_write32(uacpi_handle h, uacpi_size off, uacpi_u32 v) { CFG(h, off, uint32_t) = v; return UACPI_STATUS_OK; }

// the handle is the base port
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len, uacpi_handle *out)
{
    if (base + len > 0x10000)
        return UACPI_STATUS_INVALID_ARGUMENT;
    *out = (uacpi_handle)(uintptr_t)base;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle h) { (void)h; }

#define PORT(h, off) ((uint16_t)((uintptr_t)(h) + (off)))
uacpi_status uacpi_kernel_io_read8(uacpi_handle h, uacpi_size off, uacpi_u8 *v)   { *v = inb(PORT(h, off)); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_read16(uacpi_handle h, uacpi_size off, uacpi_u16 *v) { *v = inw(PORT(h, off)); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_read32(uacpi_handle h, uacpi_size off, uacpi_u32 *v) { *v = inl(PORT(h, off)); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write8(uacpi_handle h, uacpi_size off, uacpi_u8 v)   { outb(PORT(h, off), v); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write16(uacpi_handle h, uacpi_size off, uacpi_u16 v) { outw(PORT(h, off), v); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write32(uacpi_handle h, uacpi_size off, uacpi_u32 v) { outl(PORT(h, off), v); return UACPI_STATUS_OK; }

// ---- time ----

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) { return timer_ns(); }

void uacpi_kernel_stall(uacpi_u8 usec)
{
    uint64_t end = timer_ns() + usec * 1000ULL;
    while (timer_ns() < end)
        __asm__ volatile ("pause");
}

void uacpi_kernel_sleep(uacpi_u64 msec) { timer_sleep_ms(msec); }

// ---- locking ----

struct semaphore {
    spinlock_t lock;
    uint32_t units;
    struct waitq wq;
};

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial)
{
    struct semaphore *s = kmalloc(sizeof(*s));
    *s = (struct semaphore){ .lock = SPINLOCK_INIT, .units = initial, .wq = WAITQ_INIT };
    return s;
}

void uacpi_kernel_free_semaphore(uacpi_handle h) { kfree(h); }

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle h, uacpi_u16 timeout_ms)
{
    struct semaphore *s = h;
    uint64_t deadline = timer_ns() + timeout_ms * 1000000ULL;
    uint64_t flags = spin_lock_irqsave(&s->lock);

    while (s->units == 0)
    {
        if (timeout_ms == 0xFFFF)
        {
            wait_on(&s->wq, &s->lock);
            continue;
        }
        if (timer_ns() >= deadline)
        {
            spin_unlock_irqrestore(&s->lock, flags);
            return UACPI_STATUS_TIMEOUT;
        }
        // shortcut: wait queues have no timeout, so a timed wait yields in a loop; add timed wait_on when something else needs it
        spin_unlock_irqrestore(&s->lock, flags);
        thread_yield();
        flags = spin_lock_irqsave(&s->lock);
    }
    s->units--;
    spin_unlock_irqrestore(&s->lock, flags);
    return UACPI_STATUS_OK;
}

void uacpi_kernel_signal_semaphore(uacpi_handle h)
{
    struct semaphore *s = h;
    uint64_t flags = spin_lock_irqsave(&s->lock);
    s->units++;
    wake_all(&s->wq);
    spin_unlock_irqrestore(&s->lock, flags);
}

uacpi_handle uacpi_kernel_create_spinlock(void)
{
    spinlock_t *l = kmalloc(sizeof(*l));
    *l = (spinlock_t)SPINLOCK_INIT;
    return l;
}

void uacpi_kernel_free_spinlock(uacpi_handle h)                    { kfree(h); }
uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle h)         { return spin_lock_irqsave(h); }
void uacpi_kernel_unlock_spinlock(uacpi_handle h, uacpi_cpu_flags f) { spin_unlock_irqrestore(h, f); }

uacpi_thread_id uacpi_kernel_get_thread_id(void)                   { return thread_current(); }
uacpi_interrupt_state uacpi_kernel_disable_interrupts(void)        { return irq_save(); }
void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state)  { irq_restore(state); }

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *req)
{
    if (req->type == UACPI_FIRMWARE_REQUEST_TYPE_FATAL)
        kprintf("acpi: firmware reports a fatal error (type %u, code %u)\n",
                (unsigned)req->fatal.type, (unsigned)req->fatal.code);
    return UACPI_STATUS_OK; // breakpoints are ignored
}

// ---- the SCI ----

// shortcut: one ACPI interrupt (the SCI, an ISA IRQ) is all uACPI asks for on PCs; a table when there are more
static uacpi_interrupt_handler sci_handler;
static uacpi_handle sci_ctx;
static volatile uint32_t sci_running;

static void sci_irq(void)
{
    __atomic_add_fetch(&sci_running, 1, __ATOMIC_ACQUIRE);
    if (sci_handler != NULL)
        sci_handler(sci_ctx);
    __atomic_sub_fetch(&sci_running, 1, __ATOMIC_RELEASE);
}

uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq, uacpi_interrupt_handler handler,
                                                    uacpi_handle ctx, uacpi_handle *out)
{
    if (irq >= 16 || sci_handler != NULL)
        return UACPI_STATUS_UNIMPLEMENTED;
    sci_ctx = ctx;
    sci_handler = handler;
    // shortcut: the IOAPIC uses ISA defaults (edge, active high) unless the MADT overrides the IRQ; the SCI is level/active low, and firmware (QEMU too) gives it an override
    irq_register((int)irq, sci_irq);
    *out = (uacpi_handle)(uintptr_t)(irq + 1); // anything but NULL
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handler, uacpi_handle h)
{
    (void)handler;
    (void)h;
    sci_handler = NULL; // the IOAPIC line stays routed; sci_irq ignores it
    return UACPI_STATUS_OK;
}

// ---- deferred work: one worker thread runs the queue in order ----

struct work {
    uacpi_work_handler handler;
    uacpi_handle ctx;
    struct work *next;
};

static spinlock_t work_lock = SPINLOCK_INIT;
static struct waitq work_wq = WAITQ_INIT;     // the worker waits here for work, others for an empty queue
static struct work *work_head, **work_tail = &work_head;
static bool work_busy;                        // the worker is running a handler

static void worker(void *arg)
{
    (void)arg;
    uint64_t flags = spin_lock_irqsave(&work_lock);
    for (;;)
    {
        while (work_head == NULL)
            wait_on(&work_wq, &work_lock);

        struct work *w = work_head;
        work_head = w->next;
        if (work_head == NULL)
            work_tail = &work_head;
        uacpi_work_handler handler = w->handler; // w may be reused or freed once handler runs
        uacpi_handle ctx = w->ctx;
        work_busy = true;
        spin_unlock_irqrestore(&work_lock, flags);

        handler(ctx);

        flags = spin_lock_irqsave(&work_lock);
        work_busy = false;
        wake_all(&work_wq);
    }
}

uacpi_handle uacpi_kernel_create_work_item(void)   { return kmalloc(sizeof(struct work)); }
void uacpi_kernel_free_work_item(uacpi_handle h)   { kfree(h); }

// may run in the SCI handler, so it only links the item in
void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle item, uacpi_work_handler handler, uacpi_handle ctx)
{
    (void)type; // shortcut: GPE work should run on CPU 0 (firmware SMI bugs); the worker runs wherever it is scheduled
    struct work *w = item;
    w->handler = handler;
    w->ctx = ctx;
    w->next = NULL;

    uint64_t flags = spin_lock_irqsave(&work_lock);
    *work_tail = w;
    work_tail = &w->next;
    wake_all(&work_wq);
    spin_unlock_irqrestore(&work_lock, flags);
}

uacpi_status uacpi_kernel_wait_for_work_completion(void)
{
    while (__atomic_load_n(&sci_running, __ATOMIC_ACQUIRE) != 0) // handlers are short
        __asm__ volatile ("pause");

    uint64_t flags = spin_lock_irqsave(&work_lock);
    while (work_head != NULL || work_busy)
        wait_on(&work_wq, &work_lock);
    spin_unlock_irqrestore(&work_lock, flags);
    return UACPI_STATUS_OK;
}

// ---- what the kernel uses ----

static void poweroff_thread(void *arg)
{
    (void)arg;
    kprintf("acpi: power button pressed, powering off\n");
    acpi_poweroff();
}

// SCI context: the power-off itself runs AML, so it goes to a thread
static uacpi_interrupt_ret power_button(uacpi_handle ctx)
{
    (void)ctx;
    thread_create("poweroff", poweroff_thread, NULL, 0);
    return UACPI_INTERRUPT_HANDLED;
}

static bool check(uacpi_status st, const char *what)
{
    if (st == UACPI_STATUS_OK)
        return true;
    kprintf("acpi: %s failed: %s\n", what, uacpi_status_to_string(st));
    return false;
}

static bool aml_ready;

bool acpi_aml_init(void)
{
    thread_create("acpi-work", worker, NULL, 0);

    aml_ready = check(uacpi_initialize(0), "uacpi_initialize")
        && check(uacpi_namespace_load(), "loading the namespace")
        && check(uacpi_namespace_initialize(), "initializing the namespace")
        && check(uacpi_finalize_gpe_initialization(), "enabling GPEs");
    if (!aml_ready)
        return false;

    // without it the machine still works; only the button does nothing
    check(uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_POWER_BUTTON, power_button, NULL),
          "installing the power button handler");
    kprintf("acpi: AML namespace loaded (uACPI)\n");
    return true;
}

void acpi_poweroff(void)
{
    vfs_unmount_all();
    if (aml_ready && check(uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5), "preparing for S5"))
    {
        cli(); // entering S5 must not be interrupted
        check(uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5), "entering S5");
    }
    panic("power off failed; it is now safe to turn off the computer");
}

void acpi_reboot(void)
{
    vfs_unmount_all();
    if (aml_ready)
        check(uacpi_reboot(), "reset register");
    // the reset register is missing or ignored: the keyboard controller's reset line, then a triple fault
    outb(0x64, 0xFE);
    timer_sleep_ms(100);
    cli();
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) empty = { 0, 0 };
    __asm__ volatile ("lidt %0; int3" : : "m"(empty));
    halt();
}
