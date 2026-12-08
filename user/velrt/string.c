#include <errno.h>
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
    string->header.type = NULL;
    string->header.weakcount = 0;
    string->length = firstLength + secondLength;
    string->bytes = bytes;
    return string;
}

VelString* vel_string_copy(const char* bytes, int64_t length)
{
    return vel_string_new(bytes, length, "", 0);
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

// Byte access for the standard library, which builds the rest of String in vel

int64_t vel_string_byte_count(VelString* string)
{
    return string->length;
}

int64_t vel_string_byte_at(VelString* string, int64_t index)
{
    if (index < 0 || index >= string->length) vel_panic("Index out of range");
    return (unsigned char)string->bytes[index];
}

// The bytes start..<end as a new string; a cut inside a UTF-8 sequence is the caller's business
VelString* vel_string_byte_slice(VelString* string, int64_t start, int64_t end)
{
    if (start < 0 || start > end || end > string->length) vel_panic("Range out of bounds");
    return vel_string_new(string->bytes + start, end - start, "", 0);
}

// A string of the bytes in an [Int]; each must be 0...255
VelString* vel_string_from_bytes(VelArray* bytes)
{
    const int64_t* items = (const int64_t*)bytes->items;
    for (int64_t i = 0; i < bytes->count; i++)
        if (items[i] < 0 || items[i] > 255) vel_panic("Byte out of range");

    char* text = vel_alloc((size_t)bytes->count + 1);
    for (int64_t i = 0; i < bytes->count; i++) text[i] = (char)items[i];
    VelString* string = vel_string_new(text, bytes->count, "", 0);
    free(text);
    return string;
}

// Float(String) and Int(String): [+-]digits[.digits][e[+-]digits] and [+-]digits, nothing else (no spaces, inf,
// nan or hex). The prelude asks vel_*_parses first, so vel_*_parse only sees text that parses.
static bool vel_digits(const char* bytes, int64_t length, int64_t* position)
{
    int64_t start = *position;
    while (*position < length && bytes[*position] >= '0' && bytes[*position] <= '9') (*position)++;
    return *position > start;
}

static void vel_sign(const char* bytes, int64_t length, int64_t* position)
{
    if (*position < length && (bytes[*position] == '+' || bytes[*position] == '-')) (*position)++;
}

bool vel_float_parses(VelString* text)
{
    const char* bytes = text->bytes;
    int64_t length = text->length, position = 0;
    vel_sign(bytes, length, &position);
    if (!vel_digits(bytes, length, &position)) return false;
    if (position < length && bytes[position] == '.')
    {
        position++;
        if (!vel_digits(bytes, length, &position)) return false;
    }
    if (position < length && (bytes[position] == 'e' || bytes[position] == 'E'))
    {
        position++;
        vel_sign(bytes, length, &position);
        if (!vel_digits(bytes, length, &position)) return false;
    }
    return position == length && isfinite(strtod(bytes, NULL)); // too large is null; too small rounds to 0
}

double vel_float_parse(VelString* text) { return strtod(text->bytes, NULL); }

bool vel_int_parses(VelString* text)
{
    const char* bytes = text->bytes;
    int64_t length = text->length, position = 0;
    vel_sign(bytes, length, &position);
    if (!vel_digits(bytes, length, &position) || position != length) return false;
    errno = 0;
    strtoll(bytes, NULL, 10);
    return errno != ERANGE;
}

int64_t vel_int_parse(VelString* text) { return strtoll(text->bytes, NULL, 10); }
