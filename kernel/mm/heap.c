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
// Bigger: a first-fit list of blocks in address order, O(n), merged when freed. The 8 bytes before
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
    struct block *next;         // next block in address order
    uint64_t free;
    uint64_t tag;               // TAG_BIG: last, right before the payload, as in struct small
};

static spinlock_t heap_lock = SPINLOCK_INIT_LEVEL(LOCK_HEAP);
static struct block *head;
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

// joins neighboring free blocks that touch: slab pages may lie between two blocks
static void merge_free(void)
{
    for (struct block *b = head; b != NULL && b->next != NULL;)
    {
        if (b->free && b->next->free && (uint8_t *)(b + 1) + b->size == (uint8_t *)b->next)
        {
            b->size += sizeof(struct block) + b->next->size;
            b->next = b->next->next;
        }
        else
        {
            b = b->next;
        }
    }
}

// appends new pages as one free block
static void grow(size_t payload)
{
    uint64_t bytes = ALIGN_UP(payload + sizeof(struct block), PAGE_SIZE);
    struct block *b = map_pages(bytes);
    *b = (struct block){ .size = bytes - sizeof(struct block), .free = true, .tag = TAG_BIG };
    if (head == NULL)
    {
        head = b;
    }
    else
    {
        struct block *last = head;
        while (last->next != NULL)
            last = last->next;
        last->next = b;
    }
    merge_free();
}

static void *big_alloc(size_t size)
{
    for (;;)
    {
        for (struct block *b = head; b != NULL; b = b->next)
        {
            if (!b->free || b->size < size)
                continue;
            // splits off the rest if it can hold another block
            if (b->size >= size + sizeof(struct block) + 16)
            {
                struct block *rest = (struct block *)((uint8_t *)(b + 1) + size);
                *rest = (struct block){ .size = b->size - size - sizeof(struct block), .next = b->next,
                                        .free = true, .tag = TAG_BIG };
                b->size = size;
                b->next = rest;
            }
            b->free = false;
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
        b->free = true;
        merge_free();
    }
    spin_unlock_irqrestore(&heap_lock, flags);
}

uint64_t heap_pages(void)
{
    return (heap_end - HEAP_START) / PAGE_SIZE;
}
