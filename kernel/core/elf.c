#include <stdint.h>
#include <stddef.h>
#include "core/elf.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/uspace.h"
#include "core/syscall.h"

struct elf64_ehdr {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf64_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

#define ET_EXEC    2
#define EM_X86_64  62
#define PT_LOAD    1
#define PF_X       1
#define PF_W       2
#define PF_R       4

// The file comes from disk, so every field is checked before it is used.
int elf_load(uint64_t pml4, const void *image, size_t size, uint64_t limit, struct uspace *us,
             uint64_t *entry, uint64_t *end)
{
    const uint8_t *file = image;
    const struct elf64_ehdr *eh = image;

    if (size < sizeof(*eh) || memcmp(eh->ident, "\177ELF", 4) != 0
        || eh->ident[4] != 2 || eh->ident[5] != 1 // 64-bit, little endian
        || eh->type != ET_EXEC || eh->machine != EM_X86_64
        || eh->phentsize != sizeof(struct elf64_phdr)
        || eh->phoff > size || (uint64_t)eh->phnum * sizeof(struct elf64_phdr) > size - eh->phoff
        || eh->entry >= limit)
        return -ENOEXEC;

    uint64_t prev_end = PAGE_SIZE; // never map page 0, so null pointers keep faulting

    for (uint16_t i = 0; i < eh->phnum; i++)
    {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)(file + eh->phoff) + i;

        if (ph->type != PT_LOAD || ph->memsz == 0)
            continue;

        if (ph->filesz > ph->memsz || ph->offset > size || ph->filesz > size - ph->offset
            || ph->vaddr > limit || ph->memsz > limit - ph->vaddr)
            return -ENOEXEC;

        uint64_t start = ALIGN_DOWN(ph->vaddr, PAGE_SIZE);
        uint64_t end = ALIGN_UP(ph->vaddr + ph->memsz, PAGE_SIZE);

        // segments are sorted and must not share a page, or one would replace the other's page
        if (start < prev_end)
            return -ENOEXEC;
        prev_end = end;

        uint32_t prot = (ph->flags & PF_R ? PROT_READ : 0) | (ph->flags & PF_W ? PROT_WRITE : 0)
                        | (ph->flags & PF_X ? PROT_EXEC : 0);
        if (uspace_add(us, start, end, prot) < 0)
            return -ENOMEM;

        uint64_t flags = PTE_USER;
        if (ph->flags & PF_W)
            flags |= PTE_WRITE;
        if (!(ph->flags & PF_X))
            flags |= PTE_NX;

        uint64_t file_end = ph->vaddr + ph->filesz;

        for (uint64_t page = start; page < end; page += PAGE_SIZE)
        {
            uint64_t phys = pmm_alloc_user(); // zeroed, which also gives us .bss
            if (phys == 0)
                return -ENOMEM;

            // copy the part of [vaddr, vaddr + filesz) that falls in this page
            uint64_t lo = page > ph->vaddr ? page : ph->vaddr;
            uint64_t hi = page + PAGE_SIZE < file_end ? page + PAGE_SIZE : file_end;
            if (lo < hi)
                memcpy((uint8_t *)PHYS_TO_VIRT(phys) + (lo - page),
                       file + ph->offset + (lo - ph->vaddr), hi - lo);

            vmm_map_in(pml4, page, phys, flags);
        }
    }

    *entry = eh->entry;
    *end = prev_end;
    return 0;
}
