#include <stdint.h>
#include "core/process.h"
#include "core/sched.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define USER_CODE_BASE 0x400000ULL
// Far below USER_END on purpose: never map the top user page, because a syscall
// returning to a non-canonical address there would fault in kernel mode (sysret erratum).
#define USER_STACK_TOP 0x7fffffff0000ULL
#define USER_STACK_SIZE (16 * PAGE_SIZE)

void jump_to_user(uint64_t rip, uint64_t rsp); // usermode.S

// first code of every process thread: runs in the kernel, then drops to ring 3
static void enter_user(void *arg)
{
    (void)arg;
    jump_to_user(USER_CODE_BASE, USER_STACK_TOP);
}

void process_spawn(const char *name, const void *code, size_t size)
{
    uint64_t pml4 = vmm_new_address_space();

    // code, read + execute. copied through the hhdm because this address space isn't loaded
    for (size_t off = 0; off < size; off += PAGE_SIZE)
    {
        uint64_t page = pmm_alloc();
        size_t n = size - off < PAGE_SIZE ? size - off : PAGE_SIZE;

        memcpy(PHYS_TO_VIRT(page), (const uint8_t *)code + off, n);
        vmm_map_in(pml4, USER_CODE_BASE + off, page, PTE_USER);
    }

    // stack, read + write, not executable
    for (uint64_t off = 0; off < USER_STACK_SIZE; off += PAGE_SIZE)
        vmm_map_in(pml4, USER_STACK_TOP - USER_STACK_SIZE + off, pmm_alloc(),
                   PTE_USER | PTE_WRITE | PTE_NX);

    thread_create(name, enter_user, NULL, pml4);
}