// vcrypt (M36g), on the build machine: turns a plain partition image (an ext2 root) into an encrypted volume that the
// kernel's drivers/crypt.c unlocks (the header and cipher are described in kernel/lib/vcrypt.h).
//   vcrypt format PLAIN OUT PASSPHRASE [nb_blocks]   OUT = header + PLAIN's sectors encrypted; nb_blocks: Argon2id
//                                                    memory in KiB (default 65536; tests use a small one)
// Random bytes come from /dev/urandom. Building it: cc -Ikernel/lib tools/vcrypt.c kernel/lib/aes.c kernel/lib/vcrypt.c
// kernel/lib/monocypher/monocypher.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "aes.h"
#include "vcrypt.h"

int main(int argc, char **argv)
{
    if (argc < 5 || strcmp(argv[1], "format") != 0)
    {
        fprintf(stderr, "usage: vcrypt format PLAIN OUT PASSPHRASE [nb_blocks]\n");
        return 2;
    }
    uint32_t blocks = argc > 5 ? (uint32_t)atoi(argv[5]) : 65536;
    if (!aes_selftest())
    {
        fprintf(stderr, "vcrypt: AES fails its known-answer test\n");
        return 1;
    }
    FILE *in = fopen(argv[2], "rb"), *out = fopen(argv[3], "wb"), *rnd = fopen("/dev/urandom", "rb");
    if (!in || !out || !rnd)
    {
        perror("vcrypt");
        return 1;
    }
    uint8_t salt[16], nonce[24], key[64], header[VCRYPT_HEADER_BYTES];
    if (fread(salt, 1, 16, rnd) != 16 || fread(nonce, 1, 24, rnd) != 24 || fread(key, 1, 64, rnd) != 64)
        return 1;
    void *work = malloc((size_t)blocks * 1024);
    vcrypt_make(header, argv[4], blocks, 3, salt, nonce, key, work);
    fwrite(header, 1, sizeof(header), out);
    struct xts x;
    xts_set_key(&x, key, 32);
    uint8_t sector[512];
    for (uint64_t n = 0; fread(sector, 1, 512, in) == 512; n++)
    {
        xts_crypt(&x, n, sector, 512, 0);
        fwrite(sector, 1, 512, out);
    }
    fclose(out);
    return 0;
}
