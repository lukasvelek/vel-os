#include <stdio.h>
#include <stdlib.h>
#include "velrt.h"

_Noreturn void vel_panic(const char* message)
{
    fflush(stdout);
    fprintf(stderr, "panic: %s\n", message);
    exit(1);
}

// An error that main threw: like a panic, with the error's message
_Noreturn void vel_uncaught_error(VelString* message)
{
    fflush(stdout);
    fprintf(stderr, "error: %.*s\n", (int)message->length, message->bytes);
    exit(1);
}
