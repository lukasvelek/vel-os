#pragma once
#include <stdint.h>
#include <stddef.h>

// LZ4's block format (M65, compressed swap), for inputs of at most 64 KiB.
// The compressed length, or 0 if it would not fit in cap bytes. One caller at a time (its table is static).
size_t lz4_pack(const uint8_t *in, size_t len, uint8_t *out, size_t cap);
// Fills out with exactly out_len bytes; 0, or -1 if in (at most len bytes) is no such block. Reentrant.
int lz4_unpack(const uint8_t *in, size_t len, uint8_t *out, size_t out_len);
