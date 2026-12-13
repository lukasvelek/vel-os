#include <stdbool.h>
#include "drivers/crypt.h"
#include "drivers/tty.h"
#include "core/kprintf.h"
#include "fs/procfs.h" // kernel_cmdline
#include "lib/aes.h"
#include "lib/string.h"
#include "lib/vcrypt.h"
#include "lib/monocypher/monocypher.h"
#include "mm/heap.h"

static struct block_dev plain; // the one unlocked volume's plain text. shortcut: one volume

// the value of the command line's word "key=VALUE" copied into out (a zero-terminated string), or false
static bool cmdline_word(const char *key, char *out, size_t size)
{
    const char *s = kernel_cmdline();
    size_t len = strlen(key);
    while (*s)
    {
        while (*s == ' ')
            s++;
        size_t n = 0;
        while (s[n] && s[n] != ' ')
            n++;
        if (n >= len && memcmp(s, key, len) == 0)
        {
            size_t v = n - len < size - 1 ? n - len : size - 1;
            memcpy(out, s + len, v);
            out[v] = '\0';
            return true;
        }
        s += n;
    }
    return false;
}

static bool cmdline_has_word(const char *word)
{
    char v[2];
    char key[24];
    size_t n = strlen(word);
    if (n + 2 > sizeof(key))
        return false;
    memcpy(key, word, n);
    key[n] = '\0';
    return cmdline_word(key, v, sizeof(v)); // matches the word as a prefix: "crypttest" and "crypttest=1" both do
}

struct block_dev *crypt_unlock(struct block_dev *part)
{
    uint8_t *header = kmalloc(VCRYPT_HEADER_BYTES);
    if (part->sector_size != 512 || part->sectors <= VCRYPT_HEADER_SECTORS || block_read(part, 0, VCRYPT_HEADER_SECTORS, header) != 0)
    {
        kfree(header);
        return NULL;
    }
    uint32_t work_bytes = vcrypt_work_bytes(header);
    if (work_bytes == 0)
    {
        kfree(header);
        return NULL;
    }
    if (!aes_selftest())
        panic("AES fails its known-answer test: refusing to touch an encrypted volume");
    void *work = kmalloc(work_bytes);
    uint8_t key[64];
    char pass[128];
    bool unlocked = false;
    bool given = cmdline_has_word("crypttest") && cmdline_word("crypt.pass=", pass, sizeof(pass));
    for (int tries = 0; tries < 3 && !unlocked; tries++)
    {
        if (!given)
        {
            kprintf("Passphrase for %s: ", part->name);
            int echo = tty_echo(0);
            int64_t n = tty_read(&console_tty, pass, sizeof(pass) - 1, false);
            tty_echo(echo);
            kprintf("\n");
            pass[n > 0 ? n : 0] = '\0';
            for (char *p = pass; *p; p++)
                if (*p == '\n')
                    *p = '\0';
        }
        unlocked = vcrypt_open(header, pass, work, key) == 0;
        if (!unlocked)
            kprintf("wrong passphrase\n");
        if (given && !unlocked)
            break; // no second try with the same one
    }
    crypto_wipe(pass, sizeof(pass));
    kfree(work);
    kfree(header);
    if (!unlocked)
        return NULL;

    plain = (struct block_dev){ .sector_size = 512, .sectors = part->sectors - VCRYPT_HEADER_SECTORS, .parent = part->parent,
                                .start = part->start + VCRYPT_HEADER_SECTORS };
    size_t n = strlen(part->name);
    memcpy(plain.name, part->name, n < sizeof(plain.name) - 2 ? n : sizeof(plain.name) - 2);
    plain.name[n < sizeof(plain.name) - 2 ? n : sizeof(plain.name) - 2] = 'c';
    block_crypt_range(part->parent, plain.start, plain.sectors, key);
    crypto_wipe(key, sizeof(key));
    kprintf("%s unlocked as %s\n", part->name, plain.name);
    return &plain;
}
