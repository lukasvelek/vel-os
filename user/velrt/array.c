#include <stdlib.h>
#include <string.h>
#include "velrt.h"

static void vel_array_destroy(void* object)
{
    VelArray* array = object;
    if (array->element->release != NULL)
        for (int64_t i = 0; i < array->count; i++) array->element->release(array->items + (size_t)i * array->element->size);
    free(array->items);
}

static const VelType vel_array_type = { "Array", vel_array_destroy };

static unsigned char* vel_array_items(const VelElement* element, int64_t capacity)
{
    if (capacity == 0) return NULL;
    if ((uint64_t)capacity > SIZE_MAX / element->size) vel_panic("Array too large");
    return vel_alloc((size_t)capacity * element->size);
}

VelArray* vel_array_new(const VelElement* element, int64_t capacity)
{
    VelArray* array = vel_alloc_object(sizeof(VelArray), &vel_array_type);
    array->element = element;
    array->capacity = capacity;
    array->items = vel_array_items(element, capacity);
    return array;
}

void* vel_array_at(VelArray* array, int64_t index)
{
    if (index < 0 || index >= array->count) vel_panic("Index out of range");
    return array->items + (size_t)index * array->element->size;
}

// Before a change: a shared array is copied, so the other holders keep seeing the old elements
static void vel_array_make_unique(VelArray** array)
{
    VelArray* shared = *array;
    if (shared->header.refcount == 1) return;

    VelArray* copy = vel_array_new(shared->element, shared->capacity);
    size_t size = shared->element->size;
    if (shared->count > 0) memcpy(copy->items, shared->items, (size_t)shared->count * size);
    copy->count = shared->count;
    if (shared->element->retain != NULL)
        for (int64_t i = 0; i < copy->count; i++) shared->element->retain(copy->items + (size_t)i * size);

    vel_release(shared);
    *array = copy;
}

void* vel_array_at_mut(VelArray** array, int64_t index)
{
    vel_array_at(*array, index); // check the index before copying
    vel_array_make_unique(array);
    return vel_array_at(*array, index);
}

void vel_array_append(VelArray** array, const void* item)
{
    vel_array_make_unique(array);
    VelArray* target = *array;
    size_t size = target->element->size;
    if (target->count == target->capacity)
    {
        if (target->capacity > INT64_MAX / 2) vel_panic("Array too large");
        int64_t capacity = target->capacity == 0 ? 4 : target->capacity * 2;
        unsigned char* items = vel_array_items(target->element, capacity);
        if (target->count > 0) memcpy(items, target->items, (size_t)target->count * size);
        free(target->items);
        target->items = items;
        target->capacity = capacity;
    }
    memcpy(target->items + (size_t)target->count * size, item, size);
    target->count++;
}
