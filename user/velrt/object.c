#include <stdlib.h>
#include "velrt.h"

void* vel_alloc(size_t size)
{
    void* memory = malloc(size);
    if (memory == NULL) vel_panic("Out of memory");
    return memory;
}

void* vel_alloc_object(size_t size, const VelType* type)
{
    VelObject* object = calloc(1, size);
    if (object == NULL) vel_panic("Out of memory");
    object->refcount = 1;
    object->type = type;
    return object;
}

// shortcut: destroy releases fields recursively, so freeing a very long linked list can overflow the C stack;
// queue objects to free in a loop if that shows up
void vel_release(void* object)
{
    VelObject* header = object;
    if (header == NULL || header->refcount < 0) return;
    if (--header->refcount > 0) return;

    // Holds a weak reference while destroying: a field may release the last weak reference to this object
    header->weakcount++;
    if (header->type != NULL && header->type->destroy != NULL) header->type->destroy(object);
    if (--header->weakcount == 0) free(object);
}

void vel_weak_release(void* object)
{
    VelObject* header = object;
    if (header == NULL) return;
    if (--header->weakcount == 0 && header->refcount == 0) free(object);
}
