// The repository's keys (M46b, DESIGN.md §11): an offline root key, whose public half is /etc/vpkg.root, signs the
// list /etc/vpkg.keys (its signature, 64 raw bytes, in /etc/vpkg.keys.sig) of lines "serial N", "package HEX" (signs
// the index), "update HEX" (signs update manifests) and "revoked HEX". A newer list comes in a signed update
// (vupdate). An image without a list (made before M46b) uses /etc/vpkg.pub for both. Shared by vpkg and vupdate.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "monocypher-ed25519.h"

#define KEYS_ROOT "/etc/vpkg.root"
#define KEYS_LIST "/etc/vpkg.keys"

static char *keys_read(const char *path, long *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    char *buf = NULL;
    long n = 0, cap = 0;
    for (;;)
    {
        if (n + 4097 > cap && (buf = realloc(buf, cap = cap * 2 + 8192)) == NULL)
            break;
        size_t got = fread(buf + n, 1, 4096, f);
        n += (long)got;
        if (got == 0)
            break;
    }
    fclose(f);
    if (buf != NULL)
        buf[n] = '\0';
    if (len != NULL)
        *len = n;
    return buf;
}

static int keys_unhex(const char *hex, uint8_t out[32])
{
    for (int i = 0; i < 64; i++)
    {
        char c = hex[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0)
            return -1;
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
    }
    return 0;
}

// the list at path, if the root key signed it (path.sig); else NULL
static char *keys_checked(const char *path)
{
    char sig_path[512];
    snprintf(sig_path, sizeof(sig_path), "%s.sig", path);
    long len = 0, sig_len = 0;
    char *list = keys_read(path, &len), *sig = keys_read(sig_path, &sig_len), *root_hex = keys_read(KEYS_ROOT, NULL);
    uint8_t root[32];
    int ok = list && sig && sig_len == 64 && root_hex && strlen(root_hex) >= 64 && keys_unhex(root_hex, root) == 0
             && crypto_ed25519_check((const uint8_t *)sig, root, (const uint8_t *)list, len) == 0;
    free(sig);
    free(root_hex);
    if (!ok)
    {
        free(list);
        return NULL;
    }
    return list;
}

// the key on the list's n-th line "word HEX" (0 first) into pub; 0 if there is none
static int keys_line(const char *list, const char *word, int n, uint8_t pub[32])
{
    size_t w = strlen(word);
    for (const char *p = list; p != NULL && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (strncmp(p, word, w) == 0 && p[w] == ' ' && strlen(p + w + 1) >= 64 && keys_unhex(p + w + 1, pub) == 0 && n-- == 0)
            return 1;
    return 0;
}

__attribute__((unused)) static long keys_serial(const char *list) // (vupdate only)
{
    const char *p = list ? strstr(list, "serial ") : NULL;
    return p != NULL && (p == list || p[-1] == '\n') ? atol(p + 7) : 0;
}

// whether the list revokes pub
static int keys_is_revoked(const char *list, const uint8_t pub[32])
{
    uint8_t r[32];
    for (int i = 0; keys_line(list, "revoked", i, r); i++)
        if (memcmp(r, pub, 32) == 0)
            return 1;
    return 0;
}

// 1 and the key for role ("package" or "update"); 0 after saying why on stderr
static int keys_get(const char *who, const char *role, uint8_t pub[32])
{
    if (access(KEYS_LIST, F_OK) != 0)
    {
        char *hex = keys_read("/etc/vpkg.pub", NULL);
        int ok = hex && strlen(hex) >= 64 && keys_unhex(hex, pub) == 0;
        free(hex);
        if (!ok)
            fprintf(stderr, "%s: /etc/vpkg.pub is not a 64-digit hex ed25519 key\n", who);
        return ok;
    }
    char *list = keys_checked(KEYS_LIST);
    int ok = list && keys_line(list, role, 0, pub) && !keys_is_revoked(list, pub);
    if (!ok)
        fprintf(stderr, "%s: %s\n", who, !list ? KEYS_LIST " is not signed by the root key in " KEYS_ROOT
                                                 : "the key list has no " "usable key for this (missing or revoked)");
    free(list);
    return ok;
}

// whether sig over data was made by a key the installed list revokes
static int keys_signed_by_revoked(const uint8_t sig[64], const void *data, long len)
{
    char *list = keys_checked(KEYS_LIST);
    uint8_t r[32];
    int found = 0;
    for (int i = 0; list && !found && keys_line(list, "revoked", i, r); i++)
        found = crypto_ed25519_check(sig, r, data, (size_t)len) == 0;
    free(list);
    return found;
}
