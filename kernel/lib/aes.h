#pragma once
#include <stddef.h>
#include <stdint.h>

// AES (128 and 256-bit keys) and the XTS mode (IEEE 1619) for disk sectors (M36g). Shared by the kernel (drivers/crypt.c)
// and the host's tools/vcrypt.c, so both see one implementation. Freestanding.
// shortcut: table lookups indexed by secret data (cache-timing leaks), and no AES-NI: replace with the instructions when
// the disk speed shows it, and before anything that is not a local disk uses it.

struct aes_key
{
    uint32_t ek[60], dk[60];
    int rounds;
};

void aes_set_key(struct aes_key *k, const uint8_t *key, int key_len); // 16 or 32 bytes
void aes_encrypt_block(const struct aes_key *k, const uint8_t in[16], uint8_t out[16]);
void aes_decrypt_block(const struct aes_key *k, const uint8_t in[16], uint8_t out[16]);

struct xts
{
    struct aes_key data, tweak;
};

void xts_set_key(struct xts *x, const uint8_t *key, int half_len); // key = data key, then tweak key (half_len bytes each)
// in place; len a multiple of 16; unit: the sector's number, the tweak
void xts_crypt(const struct xts *x, uint64_t unit, uint8_t *data, size_t len, int decrypt);
// false if the implementation fails a known-answer test (FIPS-197 AES-256, IEEE 1619 AES-128 XTS vector 1)
int aes_selftest(void);
