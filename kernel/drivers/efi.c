#include "drivers/efi.h"
#include "drivers/rtc.h"
#include "arch/cpu.h"
#include "arch/fpu.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

// The firmware goes on using physical addresses (SetVirtualAddressMap is never called: some firmware breaks on it), so
// its code runs in an address space of its own where its memory is mapped at them, with the kernel half as always. It
// may use 128 KiB of stack and the SSE registers. Interrupts stay off meanwhile.

struct efi_desc { uint32_t type, pad; uint64_t phys, virt, pages, attrs; };
#define EFI_MEMORY_RUNTIME (1ULL << 63)
#define EFI_MMIO           11
#define STACK_BYTES        (128 * 1024)
#define NAME_CHARS         128

static uint64_t services, pml4; // the runtime services table (physical, as mapped in pml4); 0: none
static uint8_t *stack;
static struct mutex lock = MUTEX_INIT;

uint64_t efi_enter(uint64_t function, const uint64_t args[5], uint64_t pml4, void *stack_top); // efi_call.S

static uint32_t rd32(uint64_t phys) { return *(uint32_t *)PHYS_TO_VIRT(phys); }
static uint64_t rd64(uint64_t phys) { return *(uint64_t *)PHYS_TO_VIRT(phys); }

void efi_init(uint64_t system_table, const void *memmap, uint64_t size, uint64_t desc_size)
{
    if (system_table == 0 || memmap == NULL || desc_size < sizeof(struct efi_desc))
        return;
    uint64_t space = vmm_new_address_space(), table = 0;
    bool mapped_table = false;
    if (space == 0)
        return;
    for (int pass = 0; pass < 2; pass++) // the table is read only once it is known to be the firmware's own memory
    {
        for (uint64_t at = 0; at + desc_size <= size; at += desc_size)
        {
            const struct efi_desc *d = (const void *)((const uint8_t *)memmap + at);
            if (!(d->attrs & EFI_MEMORY_RUNTIME) || d->phys >= USER_END || d->pages > (1ULL << 20))
                continue;
            uint64_t end = d->phys + d->pages * PAGE_SIZE;
            if (pass == 0)
            {
                for (uint64_t p = d->phys; p < end; p += PAGE_SIZE)
                    vmm_map_in(space, p, p, PTE_WRITE | (d->type == EFI_MMIO ? PTE_PCD | PTE_PWT | PTE_NX : 0));
                if (d->type != EFI_MMIO && system_table >= d->phys && system_table + 120 <= end)
                    vmm_map_phys(system_table, 120, PTE_NX), table = rd64(system_table + 88); // RuntimeServices
            }
            else if (d->type != EFI_MMIO && table >= d->phys && table + 136 <= end)
                mapped_table = true;
        }
    }
    if (!mapped_table) // the address space stays: freeing it would hand the firmware's pages to the allocator
        return;
    vmm_map_phys(table, 136, PTE_NX);
    if (rd32(table) != 0x544E5552) // "RUNTSERV"
        return;
    stack = kmalloc(STACK_BYTES);
    pml4 = space;
    services = table;
    kprintf("UEFI runtime services: the firmware's variables can be read and written\n");
}

static int64_t error(uint64_t status)
{
    switch (status & 0xFF)
    {
        case 0:  return 0;
        case 2:  return -EINVAL; // EFI_INVALID_PARAMETER
        case 5:  return -E2BIG;  // EFI_BUFFER_TOO_SMALL
        case 8: case 15: return -EPERM; // EFI_WRITE_PROTECTED, EFI_ACCESS_DENIED
        case 9:  return -ENOSPC; // EFI_OUT_OF_RESOURCES
        case 14: return -ENOENT; // EFI_NOT_FOUND
        case 26: return -EPERM;  // EFI_SECURITY_VIOLATION
        default: return -EIO;
    }
}

// the service at offset of the table. The arguments point into the kernel half, which the firmware's address space has too
static int64_t call(uint32_t offset, const uint64_t args[5])
{
    struct fpu_state fpu;
    uint64_t flags = irq_save();
    fpu_save(&fpu);
    uint64_t status = efi_enter(rd64(services + offset), args, pml4, stack + STACK_BYTES);
    fpu_restore(&fpu);
    irq_restore(flags);
    return error(status);
}

uint64_t efi_seconds(void)
{
    struct { uint16_t year; uint8_t month, day, hour, minute, second, pad; uint32_t ns; int16_t zone; uint8_t daylight, pad2; } *t;
    if (services == 0)
        return 0;
    t = kmalloc(sizeof(*t)); // the kernel's stack is not mapped for the firmware on every cpu type
    memset(t, 0, sizeof(*t));
    uint64_t secs = 0;
    if (call(24, (uint64_t[5]){ (uint64_t)t }) == 0 && t->month >= 1 && t->month <= 12)
        secs = (uint64_t)(rtc_days_from_civil(t->year, t->month, t->day) * 86400 + t->hour * 3600 + t->minute * 60 + t->second);
    kfree(t);
    return secs;
}

struct request { uint16_t name[NAME_CHARS]; uint8_t guid[16]; uint64_t size; uint32_t attrs; };

static struct request *begin(const char *name, const uint8_t guid[16])
{
    struct request *r = kmalloc(sizeof(*r));
    memset(r, 0, sizeof(*r));
    for (int i = 0; i < NAME_CHARS - 1 && name[i] != '\0'; i++)
        r->name[i] = (uint8_t)name[i];
    memcpy(r->guid, guid, 16);
    mutex_lock(&lock);
    return r;
}

static void end(struct request *r)
{
    mutex_unlock(&lock);
    kfree(r);
}

int64_t efi_get_variable(const char *name, const uint8_t guid[16], uint32_t *attrs, void *data, uint64_t size)
{
    if (services == 0)
        return -ENODEV;
    struct request *r = begin(name, guid);
    r->size = size;
    int64_t err = call(72, (uint64_t[5]){ (uint64_t)r->name, (uint64_t)r->guid, (uint64_t)&r->attrs, (uint64_t)&r->size, (uint64_t)data });
    *attrs = r->attrs;
    if (err == 0)
        err = (int64_t)r->size;
    end(r);
    return err;
}

int64_t efi_set_variable(const char *name, const uint8_t guid[16], uint32_t attrs, const void *data, uint64_t size)
{
    if (services == 0)
        return -ENODEV;
    struct request *r = begin(name, guid);
    int64_t err = call(88, (uint64_t[5]){ (uint64_t)r->name, (uint64_t)r->guid, attrs, size, (uint64_t)data });
    end(r);
    return err;
}

int64_t efi_next_variable(char *name, uint64_t name_size, uint8_t guid[16])
{
    if (services == 0)
        return -ENODEV;
    struct request *r = begin(name, guid);
    r->size = sizeof(r->name);
    int64_t err = call(80, (uint64_t[5]){ (uint64_t)&r->size, (uint64_t)r->name, (uint64_t)r->guid });
    uint64_t n = 0;
    for (; err == 0 && n + 1 < name_size && n < NAME_CHARS && r->name[n] != 0; n++)
        name[n] = r->name[n] < 128 ? (char)r->name[n] : '?';
    if (err == 0)
    {
        name[n] = '\0';
        memcpy(guid, r->guid, 16);
    }
    end(r);
    return err;
}
