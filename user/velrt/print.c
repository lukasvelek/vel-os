#include <stdio.h>
#include "velrt.h"

void vel_print_int(int64_t value)
{
    printf("%" PRId64 "\n", value);
}

void vel_print_float(double value)
{
    char buffer[32];
    vel_format_float(buffer, value);
    puts(buffer);
}

void vel_print_bool(bool value)
{
    puts(value ? "true" : "false");
}

void vel_print_string(VelString* value)
{
    fwrite(value->bytes, 1, (size_t)value->length, stdout);
    putchar('\n');
}
