#pragma once
// A small JSON reader (M60a): the whole text becomes a tree. Numbers keep their text (num() and string values share it).
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct json { enum { J_NULL, J_FALSE, J_TRUE, J_NUMBER, J_STRING, J_ARRAY, J_OBJECT } type; char *key, *text; struct json *child, *next; };

static inline void json_space(const char **p) { while (isspace((unsigned char)**p)) (*p)++; }

static inline char *json_quoted(const char **p)
{
    char *out = malloc(strlen(*p) + 1), *o = out; // no escape is longer in UTF-8
    const char *s = *p + 1;
    for (; *s != '"'; s++)
    {
        if (*s == '\0')
            return free(out), NULL;
        if (*s != '\\')
        {
            *o++ = *s;
            continue;
        }
        s++;
        const char *from = "\"\\/bfnrt", *to = "\"\\/\b\f\n\r\t", *e = *s != '\0' ? strchr(from, *s) : NULL;
        if (e != NULL)
        {
            *o++ = to[e - from];
            continue;
        }
        uint32_t c = 0;
        for (int half = 0; half < 2; half++)
        {
            char hex[5] = "";
            if (*s != 'u' || strnlen(s + 1, 4) < 4)
                return free(out), NULL;
            memcpy(hex, s + 1, 4);
            uint32_t v = (uint32_t)strtoul(hex, NULL, 16);
            s += 4;
            c = half == 0 ? v : 0x10000 + ((c - 0xD800) << 10) + (v - 0xDC00);
            if (half == 1 || v < 0xD800 || v > 0xDBFF || s[1] != '\\')
                break;
            s += 2; // the second half of a pair
        }
        if (c == 0)
            return free(out), NULL; // would end the string early
        if (c < 0x80)
            *o++ = (char)c;
        else if (c < 0x800)
            *o++ = (char)(0xC0 | c >> 6), *o++ = (char)(0x80 | (c & 63));
        else if (c < 0x10000)
            *o++ = (char)(0xE0 | c >> 12), *o++ = (char)(0x80 | (c >> 6 & 63)), *o++ = (char)(0x80 | (c & 63));
        else
            *o++ = (char)(0xF0 | (c >> 18 & 7)), *o++ = (char)(0x80 | (c >> 12 & 63)), *o++ = (char)(0x80 | (c >> 6 & 63)), *o++ = (char)(0x80 | (c & 63));
    }
    *o = '\0';
    *p = s + 1;
    return out;
}

static inline void json_free(struct json *j)
{
    while (j != NULL)
    {
        struct json *next = j->next;
        json_free(j->child);
        free(j->key);
        free(j->text);
        free(j);
        j = next;
    }
}

static inline struct json *json_value(const char **p, int depth)
{
    struct json *j = calloc(1, sizeof(*j)), **last = &j->child;
    json_space(p);
    char open = **p;
    if (depth > 64)
        return json_free(j), NULL;
    if (open == '{' || open == '[')
    {
        j->type = open == '{' ? J_OBJECT : J_ARRAY;
        char close = open == '{' ? '}' : ']';
        (*p)++;
        json_space(p);
        if (**p == close)
            return (*p)++, j;
        for (;;)
        {
            char *key = NULL;
            json_space(p);
            if (open == '{')
            {
                if (**p != '"' || (key = json_quoted(p)) == NULL)
                    return json_free(j), NULL;
                json_space(p);
                if (*(*p)++ != ':')
                    return free(key), json_free(j), NULL;
            }
            *last = json_value(p, depth + 1);
            if (*last == NULL)
                return free(key), json_free(j), NULL;
            (*last)->key = key;
            last = &(*last)->next;
            json_space(p);
            if (**p == close)
                return (*p)++, j;
            if (*(*p)++ != ',')
                return json_free(j), NULL;
        }
    }
    if (open == '"')
    {
        j->type = J_STRING;
        return (j->text = json_quoted(p)) != NULL ? j : (json_free(j), NULL);
    }
    static const char *const words[] = { "null", "false", "true" };
    for (int i = 0; i < 3; i++)
        if (strncmp(*p, words[i], strlen(words[i])) == 0)
            return j->type = i, *p += strlen(words[i]), j;
    size_t n = strspn(*p, "+-0123456789.eE");
    if (n == 0)
        return json_free(j), NULL;
    j->type = J_NUMBER;
    j->text = strndup(*p, n);
    *p += n;
    return j;
}

// NULL: not JSON. Freed with json_free
static inline struct json *json_parse(const char *text)
{
    struct json *j = json_value(&text, 0);
    json_space(&text);
    return j != NULL && *text != '\0' ? (json_free(j), NULL) : j;
}

// the value at a path of names ("linux.resources.cpu"); NULL if any is missing
static inline struct json *json_get(struct json *j, const char *path)
{
    while (j != NULL && *path != '\0')
    {
        size_t n = strcspn(path, ".");
        j = j->type == J_OBJECT ? j->child : NULL;
        while (j != NULL && (strlen(j->key) != n || memcmp(j->key, path, n) != 0))
            j = j->next;
        path += n + (path[n] == '.');
    }
    return j;
}

static inline const char *json_text(struct json *j, const char *path, const char *otherwise)
{
    j = json_get(j, path);
    return j != NULL && j->text != NULL ? j->text : otherwise;
}

static inline long long json_number(struct json *j, const char *path, long long otherwise)
{
    j = json_get(j, path);
    return j != NULL && j->type == J_NUMBER ? strtoll(j->text, NULL, 10) : otherwise;
}

static inline bool json_true(struct json *j, const char *path)
{
    j = json_get(j, path);
    return j != NULL && j->type == J_TRUE;
}
