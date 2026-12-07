#include <stdlib.h>
#include "velrt.h"

void* vel_alloc(size_t size)
{
    void* memory = malloc(size);
    if (memory == NULL) vel_panic("Out of memory");
    return memory;
}
