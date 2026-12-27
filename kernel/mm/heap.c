#include <stdint.h>
#include <stdbool.h>
#include "core/spinlock.h"
#include "core/kprintf.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

// unused part of the address space, between the hhdm and the kernel image
#define HEAP_START 0xffffc00000000000ULL

// Two allocators share the heap's pages (M45b). Up to SMALL_MAX bytes: slabs, a free list per
// power-of-two size class, O(1) both ways; a class takes a page (or a few) at a time and keeps it.
// Bigger: the smallest free block that fits (the first one split the big blocks execve needs, and the heap grew for hours:
// make test-desktop); a freed one merges with its neighbours, O(1). The 8 bytes before
// every payload say which it came from (and catch double frees).
// shortcut: one lock for both and slab pages never go back to the big blocks; per-cpu caches and
// freeing empty slabs if a profile or a long uptime shows the need
#define SMALL_MIN   16
#define SMALL_MAX   2048
#define CLASSES     8           // 16, 32, ..., 2048
#define TAG_SMALL   0x51ab0000ULL // | class; the payload is free when the 0x100 bit is set
#define TAG_FREE    0x100
#define TAG_BIG     0xb16b10c0ULL

struct small {                  // before every small payload
    uint64_t pad;               // keeps the payload 16-byte aligned
    uint64_t tag;
};

struct block {                  // before every big payload
    size_t size;                // payload bytes after this header
    struct block *next, *prev;  // in address order
    struct block *free_next, *free_prev; // if free
    uint64_t free, pad;
    uint64_t tag;               // TAG_BIG: last, right before the payload, as in struct small
};

_Static_assert(sizeof(struct block) % 16 == 0, "payloads are 16-byte aligned");

static spinlock_t heap_lock = SPINLOCK_INIT_LEVEL(LOCK_HEAP);
static struct block *tail, *free_blocks;
static uint64_t heap_end = HEAP_START;
static struct small *free_list[CLASSES]; // a free object's payload holds the next free object's header

// maps pages at the end of the heap
static void *map_pages(uint64_t bytes)
{
    void *at = (void *)heap_end;
    for (uint64_t off = 0; off < bytes; off += PAGE_SIZE)
        vmm_map(heap_end + off, pmm_alloc(), PTE_WRITE | PTE_NX);
    heap_end += bytes;
    return at;
}

static void set_free(struct block *b, bool on)
{
    b->free = on;
    if (on)
    {
        b->free_prev = NULL;
        b->free_next = free_blocks;
        if (free_blocks != NULL)
            free_blocks->free_prev = b;
        free_blocks = b;
        return;
    }
    *(b->free_prev != NULL ? &b->free_prev->free_next : &free_blocks) = b->free_next;
    if (b->free_next != NULL)
        b->free_next->free_prev = b->free_prev;
}

// puts b after prev in address order (NULL: first)
static void link_after(struct block *b, struct block *prev)
{
    b->prev = prev;
    b->next = prev != NULL ? prev->next : NULL;
    if (prev != NULL)
        prev->next = b;
    if (b->next != NULL)
        b->next->prev = b;
    else
        tail = b;
}

// b and the block after it become one if both are free and touch: slab pages may lie between two blocks
static void merge_next(struct block *b)
{
    struct block *n = b != NULL ? b->next : NULL;
    if (n == NULL || !b->free || !n->free || (uint8_t *)(b + 1) + b->size != (uint8_t *)n)
        return;
    set_free(n, false);
    b->size += sizeof(struct block) + n->size;
    b->next = n->next;
    if (n->next != NULL)
        n->next->prev = b;
    else
        tail = b;
}

static void release(struct block *b)
{
    set_free(b, true);
    merge_next(b);
    merge_next(b->prev);
}

// appends new pages as one free block
static void grow(size_t payload)
{
    uint64_t bytes = ALIGN_UP(payload + sizeof(struct block), PAGE_SIZE);
    struct block *b = map_pages(bytes);
    *b = (struct block){ .size = bytes - sizeof(struct block), .tag = TAG_BIG };
    link_after(b, tail);
    release(b);
}

static void *big_alloc(size_t size)
{
    for (;;)
    {
        struct block *b = NULL;
        for (struct block *f = free_blocks; f != NULL; f = f->free_next)
            if (f->size >= size && (b == NULL || f->size < b->size))
                b = f;
        if (b != NULL)
        {
            set_free(b, false);
            // splits off the rest if it can hold another block
            if (b->size >= size + sizeof(struct block) + 16)
            {
                struct block *rest = (struct block *)((uint8_t *)(b + 1) + size);
                *rest = (struct block){ .size = b->size - size - sizeof(struct block), .tag = TAG_BIG };
                b->size = size;
                link_after(rest, b);
                set_free(rest, true);
            }
            return b + 1;
        }
        grow(size);
    }
}

static int class_of(size_t size)
{
    int c = 0;
    while ((size_t)SMALL_MIN << c < size)
        c++;
    return c;
}

static void *small_alloc(int c)
{
    if (free_list[c] == NULL)
    {
        // a new slab: at least a page, carved into objects of this class
        uint64_t obj = sizeof(struct small) + ((uint64_t)SMALL_MIN << c);
        uint64_t bytes = obj * 8 > PAGE_SIZE ? ALIGN_UP(obj * 8, PAGE_SIZE) : PAGE_SIZE;
        uint8_t *slab = map_pages(bytes);
        for (uint64_t off = 0; off + obj <= bytes; off += obj)
        {
            struct small *s = (struct small *)(slab + off);
            s->tag = TAG_SMALL | TAG_FREE | (uint64_t)c;
            *(struct small **)(s + 1) = free_list[c];
            free_list[c] = s;
        }
    }
    struct small *s = free_list[c];
    free_list[c] = *(struct small **)(s + 1);
    s->tag = TAG_SMALL | (uint64_t)c;
    return s + 1;
}

void *kmalloc(size_t size)
{
    if (size == 0)
        return NULL;
    size = ALIGN_UP(size, 16);
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    void *p = size <= SMALL_MAX ? small_alloc(class_of(size)) : big_alloc(size);
    spin_unlock_irqrestore(&heap_lock, flags);
    return p;
}

void kfree(void *ptr)
{
    if (ptr == NULL)
        return;
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    uint64_t tag = ((uint64_t *)ptr)[-1];
    if ((tag & ~(uint64_t)0x1FF) == TAG_SMALL)
    {
        kassert(!(tag & TAG_FREE)); // catches double frees
        struct small *s = (struct small *)ptr - 1;
        int c = (int)(tag & 0xFF);
        s->tag = tag | TAG_FREE;
        *(struct small **)ptr = free_list[c];
        free_list[c] = s;
    }
    else
    {
        struct block *b = (struct block *)ptr - 1;
        kassert(tag == TAG_BIG && !b->free); // catches double frees and pointers not from kmalloc
        release(b);
    }
    spin_unlock_irqrestore(&heap_lock, flags);
}

uint64_t heap_pages(void)
{
    return (heap_end - HEAP_START) / PAGE_SIZE;
}
