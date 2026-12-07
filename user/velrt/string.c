#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "velrt.h"

static VelString vel_true_string = VEL_STRING_LITERAL("true");
static VelString vel_false_string = VEL_STRING_LITERAL("false");

// Header and bytes in one allocation; refcount starts at 1 for the caller
static VelString* vel_string_new(const char* first, int64_t firstLength, const char* second, int64_t secondLength)
{
    if (firstLength > INT64_MAX - secondLength) vel_panic("String too long");

    VelString* string = vel_alloc(sizeof(VelString) + (size_t)(firstLength + secondLength) + 1);
    char* bytes = (char*)(string + 1);
    memcpy(bytes, first, (size_t)firstLength);
    memcpy(bytes + firstLength, second, (size_t)secondLength);
    bytes[firstLength + secondLength] = 0;

    string->header.refcount = 1;
    string->length = firstLength + secondLength;
    string->bytes = bytes;
    return string;
}

VelString* vel_string_concat(VelString* left, VelString* right)
{
    return vel_string_new(left->bytes, left->length, right->bytes, right->length);
}

bool vel_string_equals(VelString* left, VelString* right)
{
    return left->length == right->length && memcmp(left->bytes, right->bytes, (size_t)left->length) == 0;
}

VelString* vel_string_from_int(int64_t value)
{
    char buffer[32];
    int length = snprintf(buffer, sizeof buffer, "%" PRId64, value);
    return vel_string_new(buffer, length, "", 0);
}

int vel_format_float(char* buffer, double value)
{
    if (isnan(value)) return snprintf(buffer, 32, "nan");
    if (isinf(value)) return snprintf(buffer, 32, value > 0 ? "inf" : "-inf");

    // The fewest digits that read back as the same value, so 0.1 prints as 0.1, not 0.10000000000000001
    int length = 0;
    for (int precision = 1; precision <= 17; precision++)
    {
        length = snprintf(buffer, 32, "%.*g", precision, value);
        if (strtod(buffer, NULL) == value) break;
    }

    if (strpbrk(buffer, ".e") == NULL) length += snprintf(buffer + length, 32 - (size_t)length, ".0");
    return length;
}

VelString* vel_string_from_float(double value)
{
    char buffer[32];
    int length = vel_format_float(buffer, value);
    return vel_string_new(buffer, length, "", 0);
}

VelString* vel_string_from_bool(bool value)
{
    return value ? &vel_true_string : &vel_false_string;
}
