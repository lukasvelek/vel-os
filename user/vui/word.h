#pragma once
// Words in a text, for a double click and Ctrl with the arrows: letters, digits, "_" and everything past ASCII
#include <stdbool.h>
#include <stddef.h>

static inline bool in_word(char c)
{
    return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c & 0x80);
}

static inline size_t word_left(const char *s, size_t i) // the start of the word before i
{
    while (i > 0 && !in_word(s[i - 1]))
        i--;
    while (i > 0 && in_word(s[i - 1]))
        i--;
    return i;
}

static inline size_t word_right(const char *s, size_t n, size_t i) // the end of the word after i
{
    while (i < n && !in_word(s[i]))
        i++;
    while (i < n && in_word(s[i]))
        i++;
    return i;
}

static inline void word_around(const char *s, size_t n, size_t i, size_t *from, size_t *to) // or the one character there
{
    *from = *to = i;
    while (*from > 0 && in_word(s[*from - 1]))
        --*from;
    while (*to < n && in_word(s[*to]))
        ++*to;
    if (*from == *to && i < n && s[i] != '\n')
        ++*to;
}
