#include <stdint.h>
#include <stdbool.h>
#include "core/kprintf.h"

// A panic's backtrace with function names (M30a). Limine loads the kernel's whole ELF file, section
// headers included, and keeps it in memory; the symbol table is read from there when the panic happens,
// so no second link pass or build tool is needed. Frames come from the saved frame pointers (-fno-omit-frame-pointer).

struct ehdr { uint8_t ident[16]; uint16_t type, machine; uint32_t version; uint64_t entry, phoff, shoff;
              uint32_t flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; };
struct shdr { uint32_t name, type; uint64_t flags, addr, offset, size; uint32_t link, info; uint64_t addralign, entsize; };
struct sym  { uint32_t name; uint8_t info, other; uint16_t shndx; uint64_t value, size; };

#define SHT_SYMTAB 2

static const uint8_t *elf;
static uint64_t elf_size, slide; // slide: where Limine put the kernel minus where it was linked (M46a: KASLR)

void symbols_init(const void *file, uint64_t size, uint64_t moved_by)
{
    elf = file;
    elf_size = size;
    slide = moved_by;
}

// the name of the function that contains addr, and addr's offset in it; NULL if there is none
const char *symbols_name(uint64_t addr, uint64_t *offset)
{
    if (elf == NULL || elf_size < sizeof(struct ehdr))
        return NULL;
    addr -= slide;
    const struct ehdr *eh = (const struct ehdr *)elf;
    if (eh->shoff == 0 || eh->shoff + (uint64_t)eh->shnum * sizeof(struct shdr) > elf_size || eh->shentsize != sizeof(struct shdr))
        return NULL;
    const struct shdr *sh = (const struct shdr *)(elf + eh->shoff);
    for (int i = 0; i < eh->shnum; i++)
    {
        if (sh[i].type != SHT_SYMTAB || sh[i].link >= eh->shnum)
            continue;
        const struct shdr *str = &sh[sh[i].link];
        if (sh[i].offset + sh[i].size > elf_size || str->offset + str->size > elf_size)
            return NULL;
        const struct sym *syms = (const struct sym *)(elf + sh[i].offset);
        const char *names = (const char *)(elf + str->offset);
        const char *best = NULL;
        uint64_t best_value = 0;
        for (uint64_t k = 0; k < sh[i].size / sizeof(struct sym); k++)
            if ((syms[k].info & 15) == 2 && syms[k].value <= addr && addr < syms[k].value + syms[k].size
                && syms[k].name < str->size && syms[k].value >= best_value)
            {
                best = names + syms[k].name;
                best_value = syms[k].value;
            }
        *offset = addr - best_value;
        return best;
    }
    return NULL;
}

void symbols_print(uint64_t addr)
{
    uint64_t off = 0;
    const char *name = symbols_name(addr, &off);
    // the linked address: addr2line takes it, and it doesn't tell where the kernel is (M46a)
    if (name != NULL)
        kprintf("  %lx %s+0x%lx\n", addr - slide, name, off);
    else
        kprintf("  %lx\n", addr - slide);
}

// the call chain from frame pointer rbp up (a frame is the caller's rbp, then the return address)
void symbols_backtrace(uint64_t rbp)
{
    kprintf("call trace:\n");
    for (int depth = 0; depth < 16; depth++)
    {
        if (rbp < 0xFFFF800000000000ULL || (rbp & 7) != 0)
            break;
        const uint64_t *frame = (const uint64_t *)rbp;
        if (frame[1] < 0xFFFFFFFF80000000ULL) // not kernel text
            break;
        symbols_print(frame[1] - 1); // the call instruction, not the one after it
        if (frame[0] <= rbp)
            break;
        rbp = frame[0];
    }
}
