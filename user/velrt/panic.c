#include <stdio.h>
#include <stdlib.h>
#include "velrt.h"

_Noreturn void vel_panic(const char* message)
{
    fflush(stdout);
    fprintf(stderr, "panic: %s\n", message);
    exit(1);
}
