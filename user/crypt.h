// sha512-crypt ("$6$" hashes in /etc/shadow, M26f): Ulrich Drepper's SHA-crypt, the one glibc's
// crypt() and `openssl passwd -6` make, over Monocypher's SHA-512. Programs using it link
// Monocypher (the Makefile's CRYPT_OBJS).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "monocypher-ed25519.h"

#define SHA512_CRYPT_MAX 128 // "$6$rounds=999999999$" + 16 salt + '$' + 86 + NUL fits

// n bytes of what, repeated, added to ctx: block is 64 bytes, used as often as needed for n
static void sha512_crypt_repeat(crypto_sha512_ctx *ctx, const uint8_t *block, size_t n)
{
    for (; n > 64; n -= 64)
        crypto_sha512_update(ctx, block, 64);
    crypto_sha512_update(ctx, block, n);
}

// out = the hash of key under setting ("$6$salt" or "$6$rounds=N$salt", anything after the salt's
// '$' ignored, so a whole stored hash works as the setting); NULL if setting isn't sha512-crypt
static char *sha512_crypt(const char *key, const char *setting, char out[SHA512_CRYPT_MAX])
{
    if (strncmp(setting, "$6$", 3) != 0)
        return NULL;
    const char *s = setting + 3;
    unsigned long rounds = 5000;
    int custom = strncmp(s, "rounds=", 7) == 0;
    if (custom)
    {
        char *end;
        rounds = strtoul(s + 7, &end, 10);
        if (*end != '$')
            return NULL;
        rounds = rounds < 1000 ? 1000 : rounds > 999999999 ? 999999999 : rounds;
        s = end + 1;
    }
    size_t sl = strcspn(s, "$"), kl = strlen(key);
    if (sl > 16)
        sl = 16;
    const uint8_t *k = (const uint8_t *)key, *salt = (const uint8_t *)s;

    uint8_t a[64], b[64], dp[64], ds[64];
    crypto_sha512_ctx ctx;
    crypto_sha512_init(&ctx); // B = H(key salt key)
    crypto_sha512_update(&ctx, k, kl);
    crypto_sha512_update(&ctx, salt, sl);
    crypto_sha512_update(&ctx, k, kl);
    crypto_sha512_final(&ctx, b);

    crypto_sha512_init(&ctx); // A = H(key salt B-repeated-to-kl, then B or key per bit of kl)
    crypto_sha512_update(&ctx, k, kl);
    crypto_sha512_update(&ctx, salt, sl);
    sha512_crypt_repeat(&ctx, b, kl);
    for (size_t n = kl; n > 0; n >>= 1)
        if (n & 1)
            crypto_sha512_update(&ctx, b, 64);
        else
            crypto_sha512_update(&ctx, k, kl);
    crypto_sha512_final(&ctx, a);

    crypto_sha512_init(&ctx); // P = H(key repeated kl times), cut to kl bytes
    for (size_t i = 0; i < kl; i++)
        crypto_sha512_update(&ctx, k, kl);
    crypto_sha512_final(&ctx, dp);
    uint8_t *p = malloc(kl + 1);
    if (p == NULL)
        return NULL;
    for (size_t i = 0; i < kl; i++)
        p[i] = dp[i % 64];

    crypto_sha512_init(&ctx); // S = H(salt repeated 16 + A[0] times), cut to sl bytes
    for (int i = 0; i < 16 + a[0]; i++)
        crypto_sha512_update(&ctx, salt, sl);
    crypto_sha512_final(&ctx, ds);

    for (unsigned long r = 0; r < rounds; r++)
    {
        crypto_sha512_init(&ctx);
        if (r & 1)
            crypto_sha512_update(&ctx, p, kl);
        else
            crypto_sha512_update(&ctx, a, 64);
        if (r % 3)
            crypto_sha512_update(&ctx, ds, sl);
        if (r % 7)
            crypto_sha512_update(&ctx, p, kl);
        if (r & 1)
            crypto_sha512_update(&ctx, a, 64);
        else
            crypto_sha512_update(&ctx, p, kl);
        crypto_sha512_final(&ctx, a);
    }
    crypto_wipe(p, kl);
    free(p);

    int n = custom ? snprintf(out, SHA512_CRYPT_MAX, "$6$rounds=%lu$%.*s$", rounds, (int)sl, s)
                   : snprintf(out, SHA512_CRYPT_MAX, "$6$%.*s$", (int)sl, s);
    // the digest in crypt's base 64, its bytes in the order SHA-crypt fixes
    static const char b64[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    static const uint8_t order[22][3] = {
        { 0, 21, 42 }, { 22, 43, 1 }, { 44, 2, 23 }, { 3, 24, 45 }, { 25, 46, 4 }, { 47, 5, 26 },
        { 6, 27, 48 }, { 28, 49, 7 }, { 50, 8, 29 }, { 9, 30, 51 }, { 31, 52, 10 }, { 53, 11, 32 },
        { 12, 33, 54 }, { 34, 55, 13 }, { 56, 14, 35 }, { 15, 36, 57 }, { 37, 58, 16 }, { 59, 17, 38 },
        { 18, 39, 60 }, { 40, 61, 19 }, { 62, 20, 41 }, { 0, 0, 63 },
    };
    for (int g = 0; g < 22; g++)
    {
        uint32_t w = g < 21 ? (uint32_t)a[order[g][0]] << 16 | a[order[g][1]] << 8 | a[order[g][2]] : a[63];
        for (int c = 0; c < (g < 21 ? 4 : 2); c++, w >>= 6)
            out[n++] = b64[w & 0x3F];
    }
    out[n] = '\0';
    crypto_wipe(a, 64);
    crypto_wipe(dp, 64);
    return out;
}
