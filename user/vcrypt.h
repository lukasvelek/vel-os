// Encrypted partitions (M36g), for vcrypt and the installer: the header at their start is made and opened here (the format
// is kernel/lib/vcrypt.h's), the kernel gets the volume key and does the rest. Every function: false with errno.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../kernel/lib/vcrypt.h"
#include "monocypher.h"

#define VCRYPT_OPEN      0x40405600 // the kernel's SYS_CRYPT_OPEN and _CLOSE
#define VCRYPT_CLOSE     0x5601
#define VCRYPT_MEMORY    65536      // Argon2id: 64 MiB, 3 passes
#define VCRYPT_PASS_MAX  127        // what the kernel's prompt takes

static bool vcrypt_read(int fd, uint8_t header[VCRYPT_HEADER_BYTES])
{
    if (pread(fd, header, VCRYPT_HEADER_BYTES, 0) == VCRYPT_HEADER_BYTES && vcrypt_work_bytes(header) != 0)
        return true;
    errno = EINVAL; // not an encrypted partition
    return false;
}

static bool vcrypt_is(const char *dev)
{
    uint8_t header[VCRYPT_HEADER_BYTES];
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    bool yes = fd >= 0 && vcrypt_read(fd, header);
    if (fd >= 0)
        close(fd);
    return yes;
}

// the volume key; EACCES: a wrong passphrase
static bool vcrypt_key(int fd, const char *pass, uint8_t key[64])
{
    uint8_t header[VCRYPT_HEADER_BYTES];
    if (!vcrypt_read(fd, header))
        return false;
    void *work = malloc(vcrypt_work_bytes(header));
    if (work == NULL)
        return false;
    bool ok = vcrypt_open(header, pass, work, key) == 0;
    free(work);
    if (!ok)
        errno = EACCES;
    return ok;
}

static bool vcrypt_write(int fd, const char *pass, const uint8_t key[64])
{
    uint8_t header[VCRYPT_HEADER_BYTES], salt[16], nonce[24];
    size_t len = strlen(pass);
    void *work = len == 0 || len > VCRYPT_PASS_MAX ? NULL : malloc((size_t)VCRYPT_MEMORY * 1024);
    if (work == NULL || getentropy(salt, sizeof(salt)) != 0 || getentropy(nonce, sizeof(nonce)) != 0)
    {
        free(work);
        errno = EINVAL;
        return false;
    }
    vcrypt_make(header, pass, VCRYPT_MEMORY, 3, salt, nonce, key, work);
    free(work);
    // all that says anything is in the first sector, and a disk writes a sector whole or not at all: a power cut leaves
    // the old header or the new one
    return pwrite(fd, header, sizeof(header), 0) == (ssize_t)sizeof(header) && fsync(fd) == 0;
}

static bool vcrypt_format(const char *dev, const char *pass) // what was on it is lost
{
    uint8_t key[64];
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    bool ok = fd >= 0 && getentropy(key, sizeof(key)) == 0 && vcrypt_write(fd, pass, key);
    crypto_wipe(key, sizeof(key));
    if (fd >= 0)
        close(fd);
    return ok;
}

static bool vcrypt_unlock(const char *dev, const char *pass) // its plain text is dev with a "c" after it
{
    uint8_t key[64];
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    bool ok = fd >= 0 && vcrypt_key(fd, pass, key) && ioctl(fd, VCRYPT_OPEN, key) == 0;
    crypto_wipe(key, sizeof(key));
    if (fd >= 0)
        close(fd);
    return ok;
}

static bool vcrypt_lock(const char *dev)
{
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    bool ok = fd >= 0 && ioctl(fd, VCRYPT_CLOSE, NULL) == 0;
    if (fd >= 0)
        close(fd);
    return ok;
}

static bool vcrypt_passwd(const char *dev, const char *old, const char *new) // also while it is in use; the data stays
{
    uint8_t key[64];
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    bool ok = fd >= 0 && vcrypt_key(fd, old, key) && vcrypt_write(fd, new, key);
    crypto_wipe(key, sizeof(key));
    if (fd >= 0)
        close(fd);
    return ok;
}
