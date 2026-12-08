#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "velrt.h"

// Input and files, with C standard library calls only. The prelude (in the compiler, written in vel) turns a
// failure into a thrown IOError with the message of vel_io_last_error.

static char vel_io_error[512] = "";

static void vel_io_fail(const char* action, VelString* path)
{
    snprintf(vel_io_error, sizeof vel_io_error, "cannot %s '%.*s': %s", action, (int)path->length, path->bytes, strerror(errno));
}

// The path as a C string; a vel string may hold a 0 byte, which no file name can
static char* vel_c_path(VelString* path)
{
    if (memchr(path->bytes, 0, (size_t)path->length) != NULL) return NULL;
    char* text = vel_alloc((size_t)path->length + 1);
    memcpy(text, path->bytes, (size_t)path->length);
    text[path->length] = 0;
    return text;
}

// Everything left in the stream; NULL on a read error
static VelString* vel_read_all(FILE* file)
{
    size_t capacity = 4096, length = 0;
    char* buffer = vel_alloc(capacity);
    size_t count;
    while ((count = fread(buffer + length, 1, capacity - length, file)) > 0)
    {
        length += count;
        if (length == capacity)
        {
            capacity *= 2;
            char* bigger = realloc(buffer, capacity);
            if (bigger == NULL) vel_panic("Out of memory");
            buffer = bigger;
        }
    }
    VelString* text = ferror(file) ? NULL : vel_string_copy(buffer, (int64_t)length);
    free(buffer);
    return text;
}

VelString* vel_read_line(void)
{
    fflush(stdout); // a prompt printed before shows up first
    size_t capacity = 128, length = 0;
    char* buffer = vel_alloc(capacity);
    int c;
    while ((c = getchar()) != EOF && c != '\n')
    {
        if (length + 1 == capacity)
        {
            capacity *= 2;
            char* bigger = realloc(buffer, capacity);
            if (bigger == NULL) vel_panic("Out of memory");
            buffer = bigger;
        }
        buffer[length++] = (char)c;
    }

    VelString* line = NULL;
    if (c != EOF || length > 0)
    {
        if (length > 0 && buffer[length - 1] == '\r') length--; // a Windows line end
        line = vel_string_copy(buffer, (int64_t)length);
    }
    free(buffer);
    return line;
}

VelString* vel_io_read_file(VelString* path)
{
    char* name = vel_c_path(path);
    errno = EINVAL;
    FILE* file = name == NULL ? NULL : fopen(name, "rb");
    free(name);
    if (file == NULL)
    {
        vel_io_fail("open", path);
        return NULL;
    }

    VelString* text = vel_read_all(file);
    if (text == NULL) vel_io_fail("read", path);
    fclose(file);
    return text;
}

static bool vel_io_write(VelString* path, VelString* text, const char* mode)
{
    char* name = vel_c_path(path);
    errno = EINVAL;
    FILE* file = name == NULL ? NULL : fopen(name, mode);
    free(name);
    if (file == NULL)
    {
        vel_io_fail("open", path);
        return false;
    }

    bool written = fwrite(text->bytes, 1, (size_t)text->length, file) == (size_t)text->length;
    if (!written) vel_io_fail("write", path);
    if (fclose(file) != 0 && written)
    {
        vel_io_fail("write", path);
        written = false;
    }
    return written;
}

bool vel_io_write_file(VelString* path, VelString* text)
{
    return vel_io_write(path, text, "wb");
}

bool vel_io_append_file(VelString* path, VelString* text)
{
    return vel_io_write(path, text, "ab");
}

VelString* vel_io_last_error(void)
{
    return vel_string_copy(vel_io_error, (int64_t)strlen(vel_io_error));
}

void vel_print_inline(VelString* value)
{
    fwrite(value->bytes, 1, (size_t)value->length, stdout);
}
