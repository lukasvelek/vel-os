#include <stdint.h>
#include <stdbool.h>
#include "core/spinlock.h"
#include "core/kprintf.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

// unused part of the address space, between the hhdm and the kernel image
#define HEAP_START 0xffffc00000000000ULL

// shortcut: first-fit linked list, O(n) per call; replace with a slab allocator when it shows up in profiles
struct block {
    size_t size;                // payload bytes after this header
    struct block *next;         // next block in address order
    bool free;
} __attribute__((aligned(16))); // keeps every payload 16-byte aligned

static spinlock_t heap_lock = SPINLOCK_INIT_LEVEL(LOCK_HEAP);
static struct block *head;
static uint64_t heap_end = HEAP_START;

// joins neighboring free blocks; blocks are contiguous, so list neighbors are memory neighbors
static void merge_free(void)
{
    struct block *b = head;

    while (b != NULL && b->next != NULL)
    {
        if (b->free && b->next->free)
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

// maps new pages at the end of the heap and appends them as one free block
static void grow(size_t payload)
{
    uint64_t bytes = ALIGN_UP(payload + sizeof(struct block), PAGE_SIZE);

    for (uint64_t off = 0; off < bytes; off += PAGE_SIZE)
        vmm_map(heap_end + off, pmm_alloc(), PTE_WRITE | PTE_NX);

    struct block *b = (struct block *)heap_end;
    b->size = bytes - sizeof(struct block);
    b->next = NULL;
    b->free = true;
    heap_end += bytes;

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

void *kmalloc(size_t size)
{
    if (size == 0)
        return NULL;

    size = ALIGN_UP(size, 16);

    uint64_t flags = spin_lock_irqsave(&heap_lock);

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
                rest->size = b->size - size - sizeof(struct block);
                rest->next = b->next;
                rest->free = true;
                b->size = size;
                b->next = rest;
            }

            b->free = false;
            spin_unlock_irqrestore(&heap_lock, flags);

            return b + 1;
        }

        grow(size);
    }
}

void kfree(void *ptr)
{
    if (ptr == NULL)
        return;

    uint64_t flags = spin_lock_irqsave(&heap_lock);
    struct block *b = (struct block *)ptr - 1;
    kassert(!b->free); // catches double frees

    b->free = true;
    
    merge_free();
    spin_unlock_irqrestore(&heap_lock, flags);
}

uint64_t heap_pages(void)
{
    return (heap_end - HEAP_START) / PAGE_SIZE;
}
