// keyringd (M53c): the keyring's daemon, root's (keyring.h says what it does and speaks). A user's keyring is
// /var/lib/keyring/UID: struct file_head, then "name\0" and a length and value for each, encrypted (XChaCha20-Poly1305).
// The keys are locked in memory (mlock), so none reaches a swap partition
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "keyring.h"
#include "monocypher.h"

#define DIR_PATH "/var/lib/keyring"
#define MAX_OPEN 32
#define MAX_CLIENTS 32

struct file_head {
    char magic[8];
    uint8_t salt[16];
    uint32_t blocks, passes;
    uint8_t nonce[24], mac[16]; // the mac covers what is above it too
};
static const char magic[] = "VELKEYS1"; // 8 bytes in the file

static struct ring { bool used; uint32_t uid; uint8_t key[32]; } rings[MAX_OPEN]; // the unlocked ones
static struct { int fd; uint32_t uid; } clients[MAX_CLIENTS];
static int nclients;
static uint8_t plain[KEYRING_TOTAL], sealed[KEYRING_TOTAL];
static size_t plain_len;

static struct ring *ring_of(uint32_t uid)
{
    for (int i = 0; i < MAX_OPEN; i++)
        if (rings[i].used && rings[i].uid == uid)
            return &rings[i];
    return NULL;
}

static void forget(uint32_t uid)
{
    struct ring *r = ring_of(uid);
    if (r != NULL)
        crypto_wipe(r, sizeof(*r)); // used = false too
}

static int remember(uint32_t uid, const uint8_t key[32])
{
    struct ring *r = ring_of(uid);
    for (int i = 0; i < MAX_OPEN && r == NULL; i++)
        if (!rings[i].used)
            r = &rings[i];
    if (r == NULL)
        return -ENOSPC;
    r->used = true;
    r->uid = uid;
    memcpy(r->key, key, 32);
    return 0;
}

static void path_of(char *path, size_t size, uint32_t uid, const char *suffix)
{
    snprintf(path, size, DIR_PATH "/%u%s", (unsigned)uid, suffix);
}

// the user's file: its head, and with a key what is in it, to plain
static int load(uint32_t uid, struct file_head *h, const uint8_t *key)
{
    char path[64];
    path_of(path, sizeof(path), uid, "");
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    long n = read(fd, h, sizeof(*h)), m = 0, k = 1;
    while (n == sizeof(*h) && (size_t)m < sizeof(sealed) && (k = read(fd, sealed + m, sizeof(sealed) - m)) > 0)
        m += k;
    close(fd);
    if (n != sizeof(*h) || k < 0 || memcmp(h->magic, magic, sizeof(h->magic)) != 0)
        return -EIO;
    if (key == NULL)
        return 0;
    if (crypto_aead_unlock(plain, h->mac, key, h->nonce, (uint8_t *)h, offsetof(struct file_head, nonce), sealed, m) != 0)
        return -EACCES;
    plain_len = m;
    return 0;
}

static int save(uint32_t uid, struct file_head *h, const uint8_t key[32])
{
    char path[64], tmp[64];
    path_of(path, sizeof(path), uid, "");
    path_of(tmp, sizeof(tmp), uid, ".new");
    memcpy(h->magic, magic, sizeof(h->magic));
    if (getentropy(h->nonce, sizeof(h->nonce)) != 0)
        return -EIO;
    crypto_aead_lock(sealed, h->mac, key, h->nonce, (uint8_t *)h, offsetof(struct file_head, nonce), plain, plain_len);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    bool ok = write(fd, h, sizeof(*h)) == sizeof(*h) && write(fd, sealed, plain_len) == (long)plain_len && fsync(fd) == 0;
    int e = ok ? 0 : errno ? -errno : -ENOSPC;
    close(fd);
    if (ok && rename(tmp, path) < 0)
        e = -errno;
    if (e < 0)
        unlink(tmp);
    return e;
}

// where the entry starts in plain (its size to *size), or NULL
static uint8_t *find(const char *name, size_t *size)
{
    for (size_t at = 0; at < plain_len; at += *size)
    {
        uint16_t len;
        size_t n = strlen((char *)plain + at) + 1;
        memcpy(&len, plain + at + n, 2);
        *size = n + 2 + len;
        if (strcmp((char *)plain + at, name) == 0)
            return plain + at;
    }
    return NULL;
}

static long answer(int op, uint32_t uid, uint8_t *text, size_t len, uint8_t *out)
{
    struct file_head h;
    struct keyring_key k[2];
    struct ring *r = ring_of(uid);
    int e;
    switch (op)
    {
    case KEYRING_INFO:
        if ((e = load(uid, &h, NULL)) < 0)
            return e;
        memset(&k[0], 0, sizeof(k[0]));
        memcpy(k[0].salt, h.salt, sizeof(h.salt));
        k[0].blocks = h.blocks;
        k[0].passes = h.passes;
        memcpy(out, &k[0], sizeof(k[0]));
        return sizeof(k[0]);
    case KEYRING_OPEN:
    case KEYRING_CHANGE:
        if (len != sizeof(k[0]) * (op == KEYRING_CHANGE ? 2 : 1))
            return -EINVAL;
        memcpy(k, text, len);
        e = load(uid, &h, k[0].key);
        if ((op == KEYRING_OPEN && e == -ENOENT) || (op == KEYRING_CHANGE && e == 0))
        {
            if (e == -ENOENT)
                plain_len = 0;
            struct keyring_key *new = &k[op == KEYRING_CHANGE];
            memcpy(h.salt, new->salt, sizeof(h.salt));
            h.blocks = new->blocks;
            h.passes = new->passes;
            e = save(uid, &h, new->key);
            if (e == 0 && (op == KEYRING_OPEN || r != NULL))
                e = remember(uid, new->key);
        }
        else if (e == 0)
            e = remember(uid, k[0].key);
        crypto_wipe(k, sizeof(k));
        return e;
    case KEYRING_LOCK:
        forget(uid);
        return 0;
    }
    if (r == NULL)
        return -EACCES;
    if ((e = load(uid, &h, r->key)) < 0)
        return e;
    if (op == KEYRING_LIST)
    {
        size_t n = 0, size;
        for (size_t at = 0; at < plain_len; at += size)
        {
            find((char *)plain + at, &size); // names are unique, so it finds this one
            size_t l = strlen((char *)plain + at) + 1;
            memcpy(out + n, plain + at, l);
            n += l;
        }
        return n;
    }
    size_t name = strnlen((char *)text, len), size;
    if (name == 0 || name >= KEYRING_NAME || name == len)
        return -EINVAL;
    uint8_t *at = find((char *)text, &size);
    if (op == KEYRING_GET)
    {
        if (at == NULL)
            return -ENOENT;
        memcpy(out, at + name + 3, size - name - 3);
        return size - name - 3;
    }
    if (op != KEYRING_SET && op != KEYRING_DELETE)
        return -EINVAL;
    if (op == KEYRING_DELETE && at == NULL)
        return -ENOENT;
    uint16_t value = op == KEYRING_SET ? len - name - 1 : 0;
    if (len - name - 1 > KEYRING_VALUE || plain_len - (at ? size : 0) + name + 3 + value > KEYRING_TOTAL)
        return -ENOSPC;
    if (at != NULL)
    {
        memmove(at, at + size, plain + plain_len - (at + size));
        plain_len -= size;
    }
    if (op == KEYRING_SET)
    {
        memcpy(plain + plain_len, text, name + 1);
        memcpy(plain + plain_len + name + 1, &value, 2);
        memcpy(plain + plain_len + name + 3, text + name + 1, value);
        plain_len += name + 3 + value;
    }
    return save(uid, &h, r->key);
}

static void serve(int fd, uint32_t peer)
{
    static uint8_t in[sizeof(struct keyring_msg) + KEYRING_NAME + KEYRING_VALUE + 1];
    static uint8_t out[sizeof(struct keyring_msg) + KEYRING_TOTAL];
    struct keyring_msg m;
    long n = recv(fd, in, sizeof(in), MSG_DONTWAIT), len = -EINVAL;
    if (n < (long)sizeof(m))
        return;
    memcpy(&m, in, sizeof(m));
    if (peer != 0 && m.uid != peer)
        len = -EPERM;
    else
        len = answer(m.op, m.uid, in + sizeof(m), n - sizeof(m), out + sizeof(m));
    m.op = len < 0 ? (int)len : 0;
    memcpy(out, &m, sizeof(m));
    send(fd, out, sizeof(m) + (len > 0 ? len : 0), MSG_DONTWAIT | MSG_NOSIGNAL);
    crypto_wipe(in, sizeof(in));
    crypto_wipe(out, sizeof(out));
    crypto_wipe(plain, sizeof(plain));
}

static void drop(int i)
{
    close(clients[i].fd);
    memmove(&clients[i], &clients[i + 1], (--nclients - i) * sizeof(clients[0]));
}

int main(void)
{
    mlock(rings, sizeof(rings)); // M65: never to a disk, not even encrypted
    signal(SIGPIPE, SIG_IGN);
    mkdir("/var/lib", 0755);
    mkdir(DIR_PATH, 0700);
    unlink(KEYRING_SOCKET);
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = KEYRING_SOCKET };
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || chmod(KEYRING_SOCKET, 0666) < 0 || listen(s, 16) < 0)
    {
        perror("keyringd: " KEYRING_SOCKET);
        return 1;
    }
    for (;;)
    {
        struct pollfd p[1 + MAX_CLIENTS] = { { .fd = s, .events = POLLIN } };
        for (int i = 0; i < nclients; i++)
            p[1 + i] = (struct pollfd){ .fd = clients[i].fd, .events = POLLIN };
        if (poll(p, 1 + nclients, -1) < 0)
            continue;
        for (int i = nclients - 1; i >= 0; i--)
            if (p[1 + i].revents)
            {
                serve(clients[i].fd, clients[i].uid);
                drop(i);
            }
        if (!(p[0].revents & POLLIN))
            continue;
        int fd = accept4(s, NULL, NULL, SOCK_CLOEXEC);
        struct { int pid; uint32_t uid, gid; } who;
        socklen_t len = sizeof(who);
        if (fd < 0)
            continue;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &len) < 0 || len != sizeof(who))
        {
            close(fd);
            continue;
        }
        if (nclients == MAX_CLIENTS) // somebody connects and says nothing: the oldest goes
            drop(0);
        clients[nclients].fd = fd;
        clients[nclients++].uid = who.uid;
    }
}
