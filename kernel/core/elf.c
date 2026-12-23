#include <stdint.h>
#include <stddef.h>
#include "core/elf.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/uspace.h"
#include "core/syscall.h"
#include "fs/vfs.h"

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
#define ET_DYN     3
#define EM_X86_64  62
#define PT_LOAD    1
#define PT_INTERP  3
#define PT_NOTE    4
#define PF_X       1
#define PF_W       2
#define PF_R       4

// The file comes from disk, so every field is checked before it is used.
int elf_check(const void *head, size_t head_len, uint64_t size, uint64_t *span, const char **interp)
{
    const uint8_t *file = head;
    const struct elf64_ehdr *eh = head;

    if (head_len < sizeof(*eh) || memcmp(eh->ident, "\177ELF", 4) != 0
        || eh->ident[4] != 2 || eh->ident[5] != 1 // 64-bit, little endian
        || (eh->type != ET_EXEC && eh->type != ET_DYN) || eh->machine != EM_X86_64
        || eh->phentsize != sizeof(struct elf64_phdr)
        || eh->phoff > head_len || (uint64_t)eh->phnum * sizeof(struct elf64_phdr) > head_len - eh->phoff)
        return -ENOEXEC;

    *span = 0;
    *interp = NULL;
    for (uint16_t i = 0; i < eh->phnum; i++)
    {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)(file + eh->phoff) + i;
        if (ph->offset > size || ph->filesz > size - ph->offset)
            return -ENOEXEC;

        if (ph->type == PT_INTERP)
        {
            if (ph->filesz < 2 || ph->offset + ph->filesz > head_len || file[ph->offset + ph->filesz - 1] != '\0')
                return -ENOEXEC;
            *interp = (const char *)file + ph->offset;
        }
        else if (ph->type == PT_LOAD)
        {
            if (ph->filesz > ph->memsz || ph->vaddr > USER_LIMIT || ph->memsz > USER_LIMIT - ph->vaddr)
                return -ENOEXEC;
            if (eh->type == ET_DYN && ALIGN_UP(ph->vaddr + ph->memsz, PAGE_SIZE) > *span)
                *span = ALIGN_UP(ph->vaddr + ph->memsz, PAGE_SIZE);
        }
    }
    return 0;
}

// A segment's pages come from the page cache on first touch, copy-on-write if it is writable (M45b);
// only a page that ends the file's part of a segment followed by .bss is read in here, since its
// tail must be zeros. shortcut: a program's file written in place (not renamed, as vpkg does) while
// it runs changes the pages it has not touched yet; ETXTBSY on opening it for writing if that bites
int elf_load(uint64_t pml4, struct vnode *file, const void *head, size_t head_len, uint64_t base, uint64_t limit,
             struct uspace *us, struct elf_info *info)
{
    const struct elf64_ehdr *eh = head;
    uint64_t span;
    const char *interp;

    if (elf_check(head, head_len, file->size, &span, &interp) < 0)
        return -ENOEXEC;
    uint64_t bias = eh->type == ET_DYN ? base : 0;
    if (bias % PAGE_SIZE != 0 || bias >= limit || eh->entry >= limit - bias)
        return -ENOEXEC;

    uint64_t prev_end = PAGE_SIZE; // never map page 0, so null pointers keep faulting
    *info = (struct elf_info){ .entry = eh->entry + bias, .phnum = eh->phnum };

    for (uint16_t i = 0; i < eh->phnum; i++)
    {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)((const uint8_t *)head + eh->phoff) + i;

        if (ph->type != PT_LOAD || ph->memsz == 0)
            continue;

        uint64_t vaddr = ph->vaddr + bias; // elf_check: no overflow
        if (vaddr > limit || ph->memsz > limit - vaddr)
            return -ENOEXEC;

        // the dynamic linker finds the program's headers (and from them its dynamic section) here
        if (eh->phoff >= ph->offset && eh->phoff - ph->offset < ph->filesz
            && eh->phnum * sizeof(struct elf64_phdr) <= ph->filesz - (eh->phoff - ph->offset))
            info->phdr = vaddr + (eh->phoff - ph->offset);

        uint64_t start = ALIGN_DOWN(vaddr, PAGE_SIZE);
        uint64_t end = ALIGN_UP(vaddr + ph->memsz, PAGE_SIZE);

        // segments are sorted and must not share a page, or one would replace the other's page
        if (start < prev_end)
            return -ENOEXEC;
        prev_end = end;

        uint32_t prot = (ph->flags & PF_R ? PROT_READ : 0) | (ph->flags & PF_W ? PROT_WRITE : 0)
                        | (ph->flags & PF_X ? PROT_EXEC : 0);

        uint64_t flags = PTE_USER;
        if (ph->flags & PF_W)
            flags |= PTE_WRITE;
        if (!(ph->flags & PF_X))
            flags |= PTE_NX;

        uint64_t file_end = vaddr + ph->filesz;

        // pages entirely of the file, mapped on first touch: those before the page that file_end is
        // in, or that page too when nothing follows it (no .bss: its tail is the file's next bytes)
        uint64_t lazy_end = ph->memsz == ph->filesz ? ALIGN_UP(file_end, PAGE_SIZE) : ALIGN_DOWN(file_end, PAGE_SIZE);
        if (lazy_end < start || (vaddr - ph->offset) % PAGE_SIZE != 0)
            lazy_end = start; // file and memory not aligned alike: read every page in
        if (lazy_end > start)
        {
            if (uspace_add_file(us, start, lazy_end, prot, file, ph->offset - (vaddr - start)) < 0)
                return -ENOMEM;
            if (lazy_end < end && uspace_add(us, lazy_end, end, prot) < 0)
                return -ENOMEM;
        }
        else if (uspace_add(us, start, end, prot) < 0)
            return -ENOMEM;

        for (uint64_t page = lazy_end; page < end && page < ALIGN_UP(file_end, PAGE_SIZE); page += PAGE_SIZE)
        {
            uint64_t phys = pmm_alloc_user(); // zeroed, which also gives us .bss
            if (phys == 0)
                return -ENOMEM;

            // copy the part of [vaddr, vaddr + filesz) that falls in this page
            uint64_t lo = page > vaddr ? page : vaddr;
            uint64_t hi = page + PAGE_SIZE < file_end ? page + PAGE_SIZE : file_end;
            vmm_map_in(pml4, page, phys, flags); // mapped first, so the caller frees it on failure
            if (lo < hi && vfs_read(file, ph->offset + (lo - vaddr), (uint8_t *)PHYS_TO_VIRT(phys) + (lo - page),
                                    hi - lo) != (int64_t)(hi - lo))
                return -EIO;
        }
    }

    info->end = prev_end;
    return 0;
}

bool elf_is_linux(const void *head, size_t head_len, const char *interp)
{
    if (interp != NULL)
        return strncmp(interp, "/lib64/ld-linux", 15) == 0 || strncmp(interp, "/lib/ld-musl", 12) == 0;
    const uint8_t *file = head;
    const struct elf64_ehdr *eh = head;
    if (eh->ident[7] == 3) // ELFOSABI_GNU
        return true;
    const struct elf64_phdr *ph = (const struct elf64_phdr *)(file + eh->phoff);
    for (int i = 0; i < eh->phnum; i++)
    {
        // a note: namesz 4, descsz, type 1 (NT_GNU_ABI_TAG), "GNU", OS 0 (Linux)
        struct { uint32_t namesz, descsz, type; char name[4]; uint32_t os; } note;
        if (ph[i].type != PT_NOTE || ph[i].filesz < sizeof(note) || ph[i].offset > head_len || head_len - ph[i].offset < sizeof(note))
            continue;
        for (uint64_t at = 0; at + sizeof(note) <= ph[i].filesz && ph[i].offset + at + sizeof(note) <= head_len;)
        {
            memcpy(&note, file + ph[i].offset + at, sizeof(note));
            if (note.namesz == 4 && note.type == 1 && memcmp(note.name, "GNU", 4) == 0 && note.os == 0)
                return true;
            at += 12 + (((uint64_t)note.namesz + 3) & ~3ULL) + (((uint64_t)note.descsz + 3) & ~3ULL);
        }
    }
    return false;
}
