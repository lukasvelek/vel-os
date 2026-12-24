#pragma once
#include <stddef.h>
#include <stdint.h>

// The header of an encrypted volume (M36g), 4096 bytes at the start of the partition; the data follows, AES-256-XTS
// by sector, of the disk's sector size (the sector's number from the start of the data is the tweak). Shared by the kernel
// (drivers/crypt.c), user/vcrypt.h and the host's tools/vcrypt.c.
//   0   "VELCRYPT"
//   8   u32 version (1)     12  u32 cipher (1: AES-256-XTS)
//   16  u32 Argon2id memory in 1 KiB blocks     20  u32 Argon2id passes
//   24  16 bytes salt       40  24 bytes nonce  (bytes 0-39 are authenticated)
//   64  16 bytes tag        80  64 bytes: the volume key (two AES-256 keys) sealed with XChaCha20-Poly1305 under the
//                               key Argon2id makes of the passphrase
#define VCRYPT_HEADER_BYTES 4096


uint32_t vcrypt_work_bytes(const uint8_t header[VCRYPT_HEADER_BYTES]); // the scratch memory vcrypt_open needs; 0 if not a header
int vcrypt_open(const uint8_t header[VCRYPT_HEADER_BYTES], const char *pass, void *work, uint8_t key[64]); // 0, or -1 (wrong passphrase)
void vcrypt_make(uint8_t header[VCRYPT_HEADER_BYTES], const char *pass, uint32_t nb_blocks, uint32_t passes,
                 const uint8_t salt[16], const uint8_t nonce[24], const uint8_t key[64], void *work);
