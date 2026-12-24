// AES and XTS, see aes.h. Little-endian words: byte 0 of a column is the low byte.
#include "aes.h"

static uint8_t sbox[256], inv_sbox[256];
static uint32_t te[4][256], td[4][256];
static int tables_ready;

static uint8_t xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0));
}

static uint8_t mul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b)
    {
        if (b & 1)
            r ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return r;
}

static uint32_t rotl32(uint32_t v, int n)
{
    return n == 0 ? v : v << n | v >> (32 - n);
}

static uint8_t rotl8(uint8_t v, int n)
{
    return (uint8_t)(v << n | v >> (8 - n));
}

static void make_tables(void)
{
    if (tables_ready)
        return;
    uint8_t p = 1, q = 1; // p walks the powers of 3, q the inverses (the usual construction of the S-box)
    do
    {
        p = (uint8_t)(p ^ (p << 1) ^ ((p & 0x80) ? 0x1b : 0));
        q ^= (uint8_t)(q << 1);
        q ^= (uint8_t)(q << 2);
        q ^= (uint8_t)(q << 4);
        if (q & 0x80)
            q ^= 0x09;
        sbox[p] = (uint8_t)(q ^ rotl8(q, 1) ^ rotl8(q, 2) ^ rotl8(q, 3) ^ rotl8(q, 4) ^ 0x63);
    } while (p != 1);
    sbox[0] = 0x63;
    for (int i = 0; i < 256; i++)
        inv_sbox[sbox[i]] = (uint8_t)i;
    for (int i = 0; i < 256; i++)
    {
        uint8_t s = sbox[i], is = inv_sbox[i];
        uint32_t e = (uint32_t)xtime(s) | (uint32_t)s << 8 | (uint32_t)s << 16 | (uint32_t)(xtime(s) ^ s) << 24;
        uint32_t d = (uint32_t)mul(is, 14) | (uint32_t)mul(is, 9) << 8 | (uint32_t)mul(is, 13) << 16 | (uint32_t)mul(is, 11) << 24;
        for (int k = 0; k < 4; k++)
        {
            te[k][i] = rotl32(e, 8 * k);
            td[k][i] = rotl32(d, 8 * k);
        }
    }
    tables_ready = 1;
}

static uint32_t sub_word(uint32_t w)
{
    return (uint32_t)sbox[w & 255] | (uint32_t)sbox[w >> 8 & 255] << 8 | (uint32_t)sbox[w >> 16 & 255] << 16 | (uint32_t)sbox[w >> 24] << 24;
}

static uint32_t load32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void store32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

void aes_set_key(struct aes_key *k, const uint8_t *key, int key_len)
{
    make_tables();
    int nk = key_len / 4, rounds = nk + 6, total = 4 * (rounds + 1);
    k->rounds = rounds;
    for (int i = 0; i < nk; i++)
        k->ek[i] = load32(key + 4 * i);
    uint32_t rcon = 1;
    for (int i = nk; i < total; i++)
    {
        uint32_t t = k->ek[i - 1];
        if (i % nk == 0)
        {
            t = sub_word(t >> 8 | t << 24) ^ rcon; // RotWord, SubWord, Rcon
            rcon = xtime((uint8_t)rcon);
        }
        else if (nk > 6 && i % nk == 4)
            t = sub_word(t);
        k->ek[i] = k->ek[i - nk] ^ t;
    }
    // the decryption schedule: the same keys in reverse order, InvMixColumns on all but the first and last
    for (int r = 0; r <= rounds; r++)
        for (int c = 0; c < 4; c++)
        {
            uint32_t w = k->ek[4 * (rounds - r) + c];
            if (r > 0 && r < rounds)
                w = td[0][sbox[w & 255]] ^ td[1][sbox[w >> 8 & 255]] ^ td[2][sbox[w >> 16 & 255]] ^ td[3][sbox[w >> 24]];
            k->dk[4 * r + c] = w;
        }
}

void aes_encrypt_block(const struct aes_key *k, const uint8_t in[16], uint8_t out[16])
{
    const uint32_t *rk = k->ek;
    uint32_t s0 = load32(in) ^ rk[0], s1 = load32(in + 4) ^ rk[1], s2 = load32(in + 8) ^ rk[2], s3 = load32(in + 12) ^ rk[3];
    for (int r = 1; r < k->rounds; r++)
    {
        rk += 4;
        uint32_t t0 = te[0][s0 & 255] ^ te[1][s1 >> 8 & 255] ^ te[2][s2 >> 16 & 255] ^ te[3][s3 >> 24] ^ rk[0];
        uint32_t t1 = te[0][s1 & 255] ^ te[1][s2 >> 8 & 255] ^ te[2][s3 >> 16 & 255] ^ te[3][s0 >> 24] ^ rk[1];
        uint32_t t2 = te[0][s2 & 255] ^ te[1][s3 >> 8 & 255] ^ te[2][s0 >> 16 & 255] ^ te[3][s1 >> 24] ^ rk[2];
        uint32_t t3 = te[0][s3 & 255] ^ te[1][s0 >> 8 & 255] ^ te[2][s1 >> 16 & 255] ^ te[3][s2 >> 24] ^ rk[3];
        s0 = t0, s1 = t1, s2 = t2, s3 = t3;
    }
    rk += 4;
    store32(out, ((uint32_t)sbox[s0 & 255] | (uint32_t)sbox[s1 >> 8 & 255] << 8 | (uint32_t)sbox[s2 >> 16 & 255] << 16 | (uint32_t)sbox[s3 >> 24] << 24) ^ rk[0]);
    store32(out + 4, ((uint32_t)sbox[s1 & 255] | (uint32_t)sbox[s2 >> 8 & 255] << 8 | (uint32_t)sbox[s3 >> 16 & 255] << 16 | (uint32_t)sbox[s0 >> 24] << 24) ^ rk[1]);
    store32(out + 8, ((uint32_t)sbox[s2 & 255] | (uint32_t)sbox[s3 >> 8 & 255] << 8 | (uint32_t)sbox[s0 >> 16 & 255] << 16 | (uint32_t)sbox[s1 >> 24] << 24) ^ rk[2]);
    store32(out + 12, ((uint32_t)sbox[s3 & 255] | (uint32_t)sbox[s0 >> 8 & 255] << 8 | (uint32_t)sbox[s1 >> 16 & 255] << 16 | (uint32_t)sbox[s2 >> 24] << 24) ^ rk[3]);
}

void aes_decrypt_block(const struct aes_key *k, const uint8_t in[16], uint8_t out[16])
{
    const uint32_t *rk = k->dk;
    uint32_t s0 = load32(in) ^ rk[0], s1 = load32(in + 4) ^ rk[1], s2 = load32(in + 8) ^ rk[2], s3 = load32(in + 12) ^ rk[3];
    for (int r = 1; r < k->rounds; r++)
    {
        rk += 4;
        uint32_t t0 = td[0][s0 & 255] ^ td[1][s3 >> 8 & 255] ^ td[2][s2 >> 16 & 255] ^ td[3][s1 >> 24] ^ rk[0];
        uint32_t t1 = td[0][s1 & 255] ^ td[1][s0 >> 8 & 255] ^ td[2][s3 >> 16 & 255] ^ td[3][s2 >> 24] ^ rk[1];
        uint32_t t2 = td[0][s2 & 255] ^ td[1][s1 >> 8 & 255] ^ td[2][s0 >> 16 & 255] ^ td[3][s3 >> 24] ^ rk[2];
        uint32_t t3 = td[0][s3 & 255] ^ td[1][s2 >> 8 & 255] ^ td[2][s1 >> 16 & 255] ^ td[3][s0 >> 24] ^ rk[3];
        s0 = t0, s1 = t1, s2 = t2, s3 = t3;
    }
    rk += 4;
    store32(out, ((uint32_t)inv_sbox[s0 & 255] | (uint32_t)inv_sbox[s3 >> 8 & 255] << 8 | (uint32_t)inv_sbox[s2 >> 16 & 255] << 16 | (uint32_t)inv_sbox[s1 >> 24] << 24) ^ rk[0]);
    store32(out + 4, ((uint32_t)inv_sbox[s1 & 255] | (uint32_t)inv_sbox[s0 >> 8 & 255] << 8 | (uint32_t)inv_sbox[s3 >> 16 & 255] << 16 | (uint32_t)inv_sbox[s2 >> 24] << 24) ^ rk[1]);
    store32(out + 8, ((uint32_t)inv_sbox[s2 & 255] | (uint32_t)inv_sbox[s1 >> 8 & 255] << 8 | (uint32_t)inv_sbox[s0 >> 16 & 255] << 16 | (uint32_t)inv_sbox[s3 >> 24] << 24) ^ rk[2]);
    store32(out + 12, ((uint32_t)inv_sbox[s3 & 255] | (uint32_t)inv_sbox[s2 >> 8 & 255] << 8 | (uint32_t)inv_sbox[s1 >> 16 & 255] << 16 | (uint32_t)inv_sbox[s0 >> 24] << 24) ^ rk[3]);
}

void xts_set_key(struct xts *x, const uint8_t *key, int half_len)
{
    aes_set_key(&x->data, key, half_len);
    aes_set_key(&x->tweak, key + half_len, half_len);
}

#ifdef __x86_64__
// AES-NI: the round keys above are what the instructions take, both ways
static int have_ni(void)
{
    static int known; // 1: no, 2: yes
    if (known == 0)
    {
        uint32_t a = 1, b, c = 0, d;
        __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        known = c >> 25 & 1 ? 2 : 1;
    }
    return known == 2;
}

// xts_crypt's loop: t is the first tweak. The kernel is built without SSE, so a program's registers are in there: put back
// after use (a thread switch in between saves and restores ours, like any).
static void xts_ni(const uint32_t *rk, int rounds, const uint8_t t[16], uint8_t *data, size_t blocks, int decrypt)
{
    static const uint32_t poly[4] __attribute__((aligned(16))) = { 0x87, 0, 1, 0 };
    uint8_t saved[48];
#define ROUNDS(op) \
        "1: movdqu (%[data]), %%xmm1\n pxor %%xmm0, %%xmm1\n" \
        "movdqu (%[rk]), %%xmm2\n pxor %%xmm2, %%xmm1\n" \
        "mov $16, %%eax\n" \
        "2: movdqu (%[rk],%%rax), %%xmm2\n " op " %%xmm2, %%xmm1\n add $16, %%rax\n cmp %[last], %%rax\n jne 2b\n" \
        "movdqu (%[rk],%%rax), %%xmm2\n " op "last %%xmm2, %%xmm1\n" \
        "pxor %%xmm0, %%xmm1\n movdqu %%xmm1, (%[data])\n" \
        "pshufd $0x13, %%xmm0, %%xmm2\n psrad $31, %%xmm2\n pand %[poly], %%xmm2\n paddq %%xmm0, %%xmm0\n pxor %%xmm2, %%xmm0\n" \
        "add $16, %[data]\n dec %[n]\n jnz 1b\n"
#define RUN(op) \
    __asm__ volatile ("movdqu %%xmm0, (%[s])\n movdqu %%xmm1, 16(%[s])\n movdqu %%xmm2, 32(%[s])\n movdqu (%[t]), %%xmm0\n" ROUNDS(op) \
                      "movdqu (%[s]), %%xmm0\n movdqu 16(%[s]), %%xmm1\n movdqu 32(%[s]), %%xmm2\n" \
                      : [data] "+r"(data), [n] "+r"(blocks) \
                      : [rk] "r"(rk), [last] "r"((uint64_t)rounds * 16), [t] "r"(t), [s] "r"(saved), [poly] "m"(poly) \
                      : "rax", "memory", "cc")
    if (blocks == 0)
        return;
    if (decrypt)
        RUN("aesdec");
    else
        RUN("aesenc");
#undef RUN
#undef ROUNDS
}
#else // shortcut: aarch64's AES instructions are not used yet
static int have_ni(void) { return 0; }
static void xts_ni(const uint32_t *rk, int rounds, const uint8_t t[16], uint8_t *data, size_t blocks, int decrypt)
{
    (void)rk, (void)rounds, (void)t, (void)data, (void)blocks, (void)decrypt;
}
#endif

void xts_crypt(const struct xts *x, uint64_t unit, uint8_t *data, size_t len, int decrypt)
{
    uint8_t t[16] = { 0 }, block[16];
    for (int i = 0; i < 8; i++)
        t[i] = (uint8_t)(unit >> (8 * i));
    aes_encrypt_block(&x->tweak, t, t);
    if (have_ni())
    {
        xts_ni(decrypt ? x->data.dk : x->data.ek, x->data.rounds, t, data, len / 16, decrypt);
        return;
    }
    for (size_t off = 0; off + 16 <= len; off += 16)
    {
        for (int i = 0; i < 16; i++)
            block[i] = data[off + i] ^ t[i];
        if (decrypt)
            aes_decrypt_block(&x->data, block, block);
        else
            aes_encrypt_block(&x->data, block, block);
        for (int i = 0; i < 16; i++)
            data[off + i] = block[i] ^ t[i];
        int carry = 0; // t = t * x in GF(2^128), little-endian
        for (int i = 0; i < 16; i++)
        {
            int next = t[i] >> 7;
            t[i] = (uint8_t)(t[i] << 1 | carry);
            carry = next;
        }
        if (carry)
            t[0] ^= 0x87;
    }
}

static int same(const uint8_t *a, const uint8_t *b, int n)
{
    for (int i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

int aes_selftest(void)
{
    static const uint8_t pt[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
    static const uint8_t ct[16] = { 0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf, 0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89 };
    uint8_t key[32], out[16], back[16];
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)i;
    struct aes_key k;
    aes_set_key(&k, key, 32);
    aes_encrypt_block(&k, pt, out);
    aes_decrypt_block(&k, out, back);
    if (!same(out, ct, 16) || !same(back, pt, 16))
        return 0;
    // IEEE 1619-2007 vector 1: AES-128-XTS, both keys zero, sector 0, 32 zero bytes
    static const uint8_t xct[32] = { 0x91, 0x7c, 0xf6, 0x9e, 0xbd, 0x68, 0xb2, 0xec, 0x9b, 0x9f, 0xe9, 0xa3, 0xea, 0xdd, 0xa6, 0x92,
                                     0xcd, 0x43, 0xd2, 0xf5, 0x95, 0x98, 0xed, 0x85, 0x8c, 0x02, 0xc2, 0x65, 0x2f, 0xbf, 0x92, 0x2e };
    uint8_t zeros[32] = { 0 }, data[32] = { 0 };
    struct xts x;
    xts_set_key(&x, zeros, 16);
    xts_crypt(&x, 0, data, 32, 0);
    if (!same(data, xct, 32))
        return 0;
    xts_crypt(&x, 0, data, 32, 1);
    return same(data, zeros, 32);
}
