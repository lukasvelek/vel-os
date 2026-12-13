#include "vcrypt.h"
#include "monocypher/monocypher.h"

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static size_t cstrlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

static int valid(const uint8_t *h)
{
    static const char magic[8] = { 'V', 'E', 'L', 'C', 'R', 'Y', 'P', 'T' };
    for (int i = 0; i < 8; i++)
        if (h[i] != (uint8_t)magic[i])
            return 0;
    uint32_t blocks = get32(h + 16);
    return get32(h + 8) == 1 && get32(h + 12) == 1 && blocks >= 8 && blocks <= (1u << 20) && get32(h + 20) >= 1 && get32(h + 20) <= 64;
}

uint32_t vcrypt_work_bytes(const uint8_t header[VCRYPT_HEADER_BYTES])
{
    return valid(header) ? get32(header + 16) * 1024 : 0;
}

static void derive(uint8_t kek[32], const uint8_t *header, const char *pass, void *work)
{
    crypto_argon2_config config = { CRYPTO_ARGON2_ID, get32(header + 16), get32(header + 20), 1 };
    crypto_argon2_inputs inputs = { (const uint8_t *)pass, header + 24, (uint32_t)cstrlen(pass), 16 };
    crypto_argon2(kek, 32, work, config, inputs, crypto_argon2_no_extras);
}

int vcrypt_open(const uint8_t header[VCRYPT_HEADER_BYTES], const char *pass, void *work, uint8_t key[64])
{
    if (!valid(header))
        return -1;
    uint8_t kek[32];
    derive(kek, header, pass, work);
    int r = crypto_aead_unlock(key, header + 64, kek, header + 40, header, 40, header + 80, 64);
    crypto_wipe(kek, sizeof(kek));
    return r == 0 ? 0 : -1;
}

void vcrypt_make(uint8_t header[VCRYPT_HEADER_BYTES], const char *pass, uint32_t nb_blocks, uint32_t passes,
                 const uint8_t salt[16], const uint8_t nonce[24], const uint8_t key[64], void *work)
{
    for (int i = 0; i < VCRYPT_HEADER_BYTES; i++)
        header[i] = 0;
    const char magic[8] = { 'V', 'E', 'L', 'C', 'R', 'Y', 'P', 'T' };
    for (int i = 0; i < 8; i++)
        header[i] = (uint8_t)magic[i];
    put32(header + 8, 1);
    put32(header + 12, 1);
    put32(header + 16, nb_blocks);
    put32(header + 20, passes);
    for (int i = 0; i < 16; i++)
        header[24 + i] = salt[i];
    for (int i = 0; i < 24; i++)
        header[40 + i] = nonce[i];
    uint8_t kek[32];
    derive(kek, header, pass, work);
    crypto_aead_lock(header + 80, header + 64, kek, header + 40, header, 40, key, 64);
    crypto_wipe(kek, sizeof(kek));
}
