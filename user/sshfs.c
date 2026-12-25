// sshfs (M58a): shows a folder of another machine here, over SSH's file transfer (SFTP version 3, which every SSH server has).
//
//   sshfs [-p PORT] [-i KEY] [-y] [-f] [-A] [USER@]HOST:[DIR] MOUNTPOINT
//     -y: trust a machine that is new; -f: stay in the foreground; -A: for every user (root only)
//   umount MOUNTPOINT
//
// Only who mounted it can look into it. shortcut: a lost connection is not made again; unmount and mount to do so
#include <stdbool.h>
#include <sys/socket.h>
#include <time.h>
#include "fuse.h"

enum { INIT = 1, OPEN = 3, CLOSE, READ, WRITE, LSTAT, SETSTAT = 9, OPENDIR = 11, READDIR, REMOVE, MKDIR, RMDIR, REALPATH, STAT, RENAME, READLINK,
       SYMLINK, STATUS = 101, HANDLE, DATA, NAME, ATTRS, EXTENDED = 200, EXTENDED_REPLY };
#define PIECE  32768            // what every server takes and gives at once
#define PACKET (PIECE + 4096 + 256 * 1024)
#define SLOTS  64

// a message being made, or one that came
struct msg { uint8_t *p; size_t len, at, room; bool bad; };

static struct slot { bool used, done; struct msg reply; int type; } slots[SLOTS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, sending = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int line = -1;           // to ssh
static bool lost;
static char *base;              // the folder there, absolute
static uint32_t their_uid;      // of who we are there: shown as the uid here
static uid_t our_uid;
static gid_t our_gid;
static bool has_posix_rename, has_hardlink, has_statvfs;

static void put(struct msg *m, const void *p, size_t n)
{
    if (m->len + n > m->room)
        m->p = realloc(m->p, m->room = (m->len + n) * 2 + 64);
    memcpy(m->p + m->len, p, n);
    m->len += n;
}
static void put32(struct msg *m, uint32_t v) { put(m, (uint8_t[]){ v >> 24, v >> 16, v >> 8, v }, 4); }
static void put64(struct msg *m, uint64_t v) { put32(m, v >> 32), put32(m, (uint32_t)v); }
static void put_bytes(struct msg *m, const void *p, size_t n) { put32(m, (uint32_t)n), put(m, p, n); }
static void put_string(struct msg *m, const char *s) { put_bytes(m, s, strlen(s)); }
static void put_path(struct msg *m, const char *path)
{
    char full[FS_PATH + 1024];
    int n = snprintf(full, sizeof(full), "%s%s", strcmp(base, "/") == 0 ? "" : base, path);
    if (n > 1 && full[n - 1] == '/')
        n--;
    put_bytes(m, full, (size_t)n);
}

static uint32_t get32(struct msg *m)
{
    if (m->len - m->at < 4)
        return m->bad = true, 0;
    const uint8_t *p = m->p + m->at;
    m->at += 4;
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}
static uint64_t get64(struct msg *m) { uint64_t high = get32(m); return high << 32 | get32(m); }
static const uint8_t *get_bytes(struct msg *m, uint32_t *n)
{
    *n = get32(m);
    if (m->bad || *n > m->len - m->at)
        return m->bad = true, *n = 0, (const uint8_t *)"";
    m->at += *n;
    return m->p + m->at - *n;
}

static bool read_all(int fd, void *p, size_t n)
{
    for (size_t at = 0; at < n;)
    {
        ssize_t r = read(fd, (char *)p + at, n - at);
        if (r <= 0 && !(r < 0 && errno == EINTR))
            return false;
        at += r > 0 ? (size_t)r : 0;
    }
    return true;
}

static bool receive(int fd, struct msg *m, int *type)
{
    uint8_t head[4];
    *m = (struct msg){ 0 };
    if (!read_all(fd, head, 4))
        return false;
    uint32_t len = (uint32_t)head[0] << 24 | head[1] << 16 | head[2] << 8 | head[3];
    if (len < 5 || len > PACKET)
        return false;
    m->p = malloc(len);
    m->len = len;
    m->at = 1;
    if (!read_all(fd, m->p, len))
        return false;
    *type = m->p[0];
    return true;
}

static void *reader(void *fd)
{
    struct msg m;
    int type;
    while (receive((int)(intptr_t)fd, &m, &type))
    {
        uint32_t id = get32(&m);
        pthread_mutex_lock(&lock);
        struct slot *s = &slots[id % SLOTS];
        if (s->used && !s->done)
        {
            s->reply = m;
            s->type = type;
            s->done = true;
            pthread_cond_broadcast(&changed);
        }
        else
            free(m.p);
        pthread_mutex_unlock(&lock);
    }
    pthread_mutex_lock(&lock);
    lost = true;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    return NULL;
}

// a request of this type begins; it takes the slot that its answer will come to
static struct msg begin(int type, int *slot)
{
    pthread_mutex_lock(&lock);
    for (*slot = 0;; pthread_cond_wait(&changed, &lock))
    {
        for (*slot = 0; *slot < SLOTS && slots[*slot].used; (*slot)++)
            ;
        if (*slot < SLOTS)
            break;
    }
    slots[*slot] = (struct slot){ .used = true };
    pthread_mutex_unlock(&lock);
    struct msg m = { 0 };
    put32(&m, 0);
    put(&m, &(uint8_t){ (uint8_t)type }, 1);
    put32(&m, (uint32_t)*slot);
    return m;
}

static bool transmit(struct msg *m)
{
    size_t n = m->len - 4;
    memcpy(m->p, (uint8_t[]){ n >> 24, n >> 16, n >> 8, n }, 4);
    pthread_mutex_lock(&sending);
    size_t at = 0;
    while (at < m->len)
    {
        ssize_t r = write(line, m->p + at, m->len - at);
        if (r <= 0 && !(r < 0 && errno == EINTR))
            break;
        at += r > 0 ? (size_t)r : 0;
    }
    pthread_mutex_unlock(&sending);
    bool ok = at == m->len;
    free(m->p);
    return ok;
}

// the answer: its type, or -errno. The caller frees reply->p
static int await(int slot, struct msg *reply)
{
    pthread_mutex_lock(&lock);
    struct slot *s = &slots[slot];
    while (!s->done && !lost)
        pthread_cond_wait(&changed, &lock);
    int type = s->done ? s->type : -ENOTCONN;
    *reply = s->done ? s->reply : (struct msg){ 0 };
    s->used = false;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    if (type != STATUS)
        return type;
    static const int errors[] = { 0, 0, ENOENT, EACCES, EIO, EPROTO, ENOTCONN, ENOTCONN, EOPNOTSUPP };
    uint32_t code = get32(reply);
    return code == 0 ? STATUS : code == 1 ? -ENODATA : code < 9 ? -errors[code] : -EIO; // 1: the end of the file or list
}

static int talk(struct msg *m, int slot, struct msg *reply)
{
    transmit(m); // if that failed, the reader finds the end soon
    return await(slot, reply);
}

// for the calls whose answer is only a status
static int simple(struct msg *m, int slot)
{
    struct msg r;
    int type = talk(m, slot, &r);
    free(r.p);
    return type == STATUS ? 0 : type < 0 ? type : -EPROTO;
}

static void get_attrs(struct msg *m, struct stat *st)
{
    uint32_t flags = get32(m);
    *st = (struct stat){ .st_mode = S_IFREG | 0644, .st_nlink = 1 };
    if (flags & 1)
        st->st_size = (off_t)get64(m);
    if (flags & 2)
    {
        uint32_t uid = get32(m), gid = get32(m);
        st->st_uid = uid == their_uid ? our_uid : uid;
        st->st_gid = uid == their_uid ? our_gid : gid;
    }
    if (flags & 4)
        st->st_mode = get32(m);
    if (flags & 8)
    {
        st->st_atime = get32(m);
        st->st_mtime = st->st_ctime = get32(m);
    }
    for (uint32_t n = flags & 1u << 31 ? get32(m) : 0; n > 0 && !m->bad; n--)
    {
        uint32_t len;
        get_bytes(m, &len);
        get_bytes(m, &len);
    }
}

// ---- what files are like, for a second: "ls -l" asks about each after the list, which told it already ----
#define KEPT 1024
static struct kept { char *path; struct stat st; int64_t until; } kept[KEPT];
static pthread_mutex_t kept_lock = PTHREAD_MUTEX_INITIALIZER;

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static struct kept *kept_at(const char *path)
{
    uint32_t h = 5381;
    while (*path != '\0')
        h = h * 33 + (unsigned char)*path++;
    return &kept[h % KEPT];
}

static void keep(const char *path, const struct stat *st)
{
    pthread_mutex_lock(&kept_lock);
    struct kept *k = kept_at(path);
    free(k->path);
    *k = (struct kept){ strdup(path), *st, now_ms() + 1000 };
    pthread_mutex_unlock(&kept_lock);
}

struct open;
static void forget_reads(const char *path, const struct open *but);
static void forget_all(void) // something was changed from here
{
    pthread_mutex_lock(&kept_lock);
    for (int i = 0; i < KEPT; i++)
        kept[i].until = 0;
    pthread_mutex_unlock(&kept_lock);
    forget_reads(NULL, NULL);
}

// ---- the filesystem ----

static void settle(const char *path);

static int s_stat(const char *path, struct stat *st)
{
    settle(path);
    pthread_mutex_lock(&kept_lock);
    struct kept *k = kept_at(path);
    bool known = k->path != NULL && strcmp(k->path, path) == 0 && now_ms() < k->until;
    if (known)
        *st = k->st;
    pthread_mutex_unlock(&kept_lock);
    if (known)
        return 0;
    int slot;
    struct msg m = begin(LSTAT, &slot), r;
    put_path(&m, path);
    int type = talk(&m, slot, &r);
    if (type == ATTRS)
        get_attrs(&r, st);
    int err = type == ATTRS && !r.bad ? 0 : type < 0 ? type : -EPROTO;
    free(r.p);
    if (err == 0)
        keep(path, st);
    return err;
}

// Programs read and write a few KiB at a time, and each request takes a way there and back: what is written in one run is
// gathered until it is FS_DATA, or somebody could look; what is read comes FS_DATA at a time, and is good for a second
struct open {
    uint32_t len;
    uint8_t handle[256];
    pthread_mutex_t lock;       // the rest
    char *path;                 // it may have been renamed since: then its data goes out sooner, that is all
    uint8_t *data;              // FS_DATA bytes
    size_t have;
    off_t at;                   // where in the file they belong
    bool dirty;                 // written here, not there yet
    int64_t until;              // read before: how long they count
    int error;                  // of a write that was gathered
    struct open *next;
};
static struct open *opens;
static pthread_mutex_t opens_lock = PTHREAD_MUTEX_INITIALIZER;

static void forget_reads(const char *path, const struct open *but)
{
    pthread_mutex_lock(&opens_lock);
    for (struct open *o = opens; o != NULL; o = o->next)
        if (o != but && !o->dirty && (path == NULL || strcmp(o->path, path) == 0))
            o->until = 0; // whoever reads there takes it as "a second is over"
    pthread_mutex_unlock(&opens_lock);
}

static int open_with(struct msg *m, int slot, struct open **out)
{
    struct msg r;
    int type = talk(m, slot, &r);
    int err = type == HANDLE ? 0 : type < 0 ? type : -EPROTO;
    if (err == 0)
    {
        uint32_t n;
        const uint8_t *h = get_bytes(&r, &n);
        if (r.bad || n > 256)
            err = -EPROTO;
        else
        {
            *out = calloc(1, sizeof(**out));
            pthread_mutex_init(&(*out)->lock, NULL);
            (*out)->len = n;
            memcpy((*out)->handle, h, n);
        }
    }
    free(r.p);
    return err;
}

static int close_handle(struct open *o)
{
    int slot;
    struct msg m = begin(CLOSE, &slot);
    put_bytes(&m, o->handle, o->len);
    free(o);
    return simple(&m, slot);
}

static int s_list(const char *path, fs_add *add, void *ctx)
{
    settle(NULL);
    int slot;
    struct open *dir;
    struct msg m = begin(OPENDIR, &slot), r;
    put_path(&m, path);
    int err = open_with(&m, slot, &dir);
    while (err == 0)
    {
        m = begin(READDIR, &slot);
        put_bytes(&m, dir->handle, dir->len);
        int type = talk(&m, slot, &r);
        err = type == NAME ? 0 : type < 0 ? type : -EPROTO;
        for (uint32_t n = err == 0 ? get32(&r) : 0; n > 0 && !r.bad; n--)
        {
            uint32_t len, long_len;
            char name[256], full[FS_PATH];
            const uint8_t *p = get_bytes(&r, &len);
            get_bytes(&r, &long_len);
            struct stat st;
            get_attrs(&r, &st);
            if (r.bad || len > 255)
                continue;
            memcpy(name, p, len);
            name[len] = '\0';
            add(ctx, name, st.st_mode & S_IFMT);
            if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && snprintf(full, sizeof(full), "%s/%s", strcmp(path, "/") == 0 ? "" : path, name) < (int)sizeof(full))
                keep(full, &st);
        }
        free(r.p);
        if (err < 0)
            close_handle(dir);
    }
    return err == -ENODATA ? 0 : err;
}

static int s_open(const char *path, int flags, mode_t mode, uint64_t *fh)
{
    int slot;
    struct open *o = NULL;
    struct msg m = begin(OPEN, &slot);
    put_path(&m, path);
    put32(&m, 1 | ((flags & O_ACCMODE) != O_RDONLY ? 2 : 0) | (flags & O_CREAT ? 8 | 0x20 : 0)); // READ, WRITE, CREAT, EXCL
    put32(&m, flags & O_CREAT ? 4 : 0);
    if (flags & O_CREAT)
        put32(&m, mode);
    int err = open_with(&m, slot, &o);
    if (err == 0)
    {
        o->path = strdup(path);
        o->data = malloc(FS_DATA);
        pthread_mutex_lock(&opens_lock);
        o->next = opens;
        opens = o;
        pthread_mutex_unlock(&opens_lock);
    }
    *fh = (uintptr_t)o;
    if (flags & O_CREAT)
        forget_all();
    return err;
}

static int s_flush(const char *path, uint64_t fh);
static void s_close(const char *path, uint64_t fh)
{
    struct open *o = (void *)(uintptr_t)fh;
    s_flush(path, fh);
    pthread_mutex_lock(&opens_lock); // whoever settles holds it too
    struct open **at = &opens;
    while (*at != o)
        at = &(*at)->next;
    *at = o->next;
    pthread_mutex_unlock(&opens_lock);
    free(o->path);
    free(o->data);
    close_handle(o);
}

static ssize_t fetch(const struct open *o, void *buf, size_t len, off_t at)
{
    int slot[FS_DATA / PIECE], n = 0;
    for (size_t p = 0; p < len; p += PIECE) // all at once: the way there and back is what takes time
    {
        struct msg m = begin(READ, &slot[n++]);
        put_bytes(&m, o->handle, o->len);
        put64(&m, (uint64_t)at + p);
        put32(&m, (uint32_t)(len - p < PIECE ? len - p : PIECE));
        transmit(&m);
    }
    ssize_t done = 0;
    bool more = true;
    for (int i = 0; i < n; i++)
    {
        struct msg r;
        int type = await(slot[i], &r);
        uint32_t got = 0;
        const uint8_t *p = type == DATA ? get_bytes(&r, &got) : NULL;
        size_t want = len - (size_t)i * PIECE < PIECE ? len - (size_t)i * PIECE : PIECE;
        if (more && type == DATA && got <= want)
        {
            memcpy((char *)buf + done, p, got);
            done += got;
        }
        else if (more && type != -ENODATA && done == 0)
            done = type < 0 ? type : -EPROTO;
        more = more && type == DATA && got == want; // a short piece: what is behind it is asked for again
        free(r.p);
    }
    return done;
}

static ssize_t store(const struct open *o, const void *buf, size_t len, off_t at)
{
    int slot[FS_DATA / PIECE], n = 0, err = 0;
    for (size_t p = 0; p < len; p += PIECE)
    {
        struct msg m = begin(WRITE, &slot[n++]);
        put_bytes(&m, o->handle, o->len);
        put64(&m, (uint64_t)at + p);
        put_bytes(&m, (const char *)buf + p, len - p < PIECE ? len - p : PIECE);
        transmit(&m);
    }
    for (int i = 0; i < n; i++)
    {
        struct msg r;
        int type = await(slot[i], &r);
        err = err != 0 || type == STATUS ? err : type < 0 ? type : -EPROTO;
        free(r.p);
    }
    return err < 0 ? err : (ssize_t)len;
}

// under o->lock: what was gathered goes out
static void send_dirty(struct open *o)
{
    if (o->dirty)
    {
        ssize_t n = store(o, o->data, o->have, o->at);
        if (n < 0 && o->error == 0)
            o->error = (int)n;
    }
    o->dirty = false;
    o->have = 0;
}

static ssize_t s_read(const char *path, uint64_t fh, void *buf, size_t len, off_t at)
{
    settle(path); // written through another handle
    struct open *o = (void *)(uintptr_t)fh;
    pthread_mutex_lock(&o->lock);
    ssize_t n;
    if (o->have == 0 || at < o->at || at >= o->at + (off_t)o->have || now_ms() > o->until)
    {
        o->have = 0;
        n = fetch(o, o->data, FS_DATA, at);
        o->have = n > 0 ? (size_t)n : 0;
        o->at = at;
        o->until = now_ms() + 1000;
        if (n <= 0)
            goto out;
    }
    n = (ssize_t)(o->at + (off_t)o->have - at);
    n = n < (ssize_t)len ? n : (ssize_t)len;
    memcpy(buf, o->data + (at - o->at), (size_t)n);
    if (n < (ssize_t)len && o->have == FS_DATA) // the piece ends there, not the file
    {
        ssize_t more = fetch(o, (char *)buf + n, len - (size_t)n, at + n);
        n += more > 0 ? more : 0;
    }
out:
    pthread_mutex_unlock(&o->lock);
    return n;
}

static ssize_t s_write(const char *path, uint64_t fh, const void *buf, size_t len, off_t at)
{
    struct open *o = (void *)(uintptr_t)fh;
    pthread_mutex_lock(&kept_lock);
    kept_at(path)->until = 0;
    pthread_mutex_unlock(&kept_lock);
    pthread_mutex_lock(&o->lock);
    if (o->dirty && (at != o->at + (off_t)o->have || o->have + len > FS_DATA))
        send_dirty(o);
    if (!o->dirty)
        o->have = 0, o->at = at;
    if (o->have + len <= FS_DATA)
    {
        memcpy(o->data + o->have, buf, len);
        o->have += len;
        o->dirty = true;
    }
    if (o->have == FS_DATA)
        send_dirty(o);
    int err = o->error; // of this write or one before it
    o->error = 0;
    pthread_mutex_unlock(&o->lock);
    if (err == 0)
        forget_reads(path, o);
    return err < 0 ? err : (ssize_t)len;
}

static int s_flush(const char *path, uint64_t fh)
{
    struct open *o = (void *)(uintptr_t)fh;
    pthread_mutex_lock(&o->lock);
    send_dirty(o);
    int err = o->error;
    o->error = 0;
    pthread_mutex_unlock(&o->lock);
    pthread_mutex_lock(&kept_lock);
    kept_at(path)->until = 0;
    pthread_mutex_unlock(&kept_lock);
    return err;
}

// path's gathered writes (NULL: every file's) go out before somebody looks at it
static void settle(const char *path)
{
    pthread_mutex_lock(&opens_lock);
    for (struct open *o = opens; o != NULL; o = o->next)
        if (__atomic_load_n(&o->dirty, __ATOMIC_ACQUIRE) && (path == NULL || strcmp(o->path, path) == 0))
        {
            pthread_mutex_lock(&o->lock);
            send_dirty(o);
            pthread_mutex_unlock(&o->lock);
        }
    pthread_mutex_unlock(&opens_lock);
}

static int on_path(int type, const char *path)
{
    settle(NULL);
    int slot;
    struct msg m = begin(type, &slot);
    put_path(&m, path);
    int err = simple(&m, slot);
    forget_all();
    return err;
}
static int s_unlink(const char *path) { return on_path(REMOVE, path); }
static int s_rmdir(const char *path)
{
    int err = on_path(RMDIR, path);
    return err == -EIO ? -ENOTEMPTY : err; // "failure" is all that version 3 says
}

static int setstat(int type, const char *path, uint32_t flags, uint64_t a, uint32_t b)
{
    settle(NULL);
    int slot;
    struct msg m = begin(type, &slot);
    put_path(&m, path);
    put32(&m, flags);
    if (flags == 1)
        put64(&m, a);
    else
        put32(&m, (uint32_t)a);
    if (flags == 2 || flags == 8)
        put32(&m, b);
    int err = simple(&m, slot);
    forget_all();
    return err;
}
static int s_mkdir(const char *path, mode_t mode) { return setstat(MKDIR, path, 4, mode, 0); }
static int s_truncate(const char *path, off_t size) { return setstat(SETSTAT, path, 1, (uint64_t)size, 0); }
static int s_chmod(const char *path, mode_t mode) { return setstat(SETSTAT, path, 4, mode, 0); }
static int s_utimes(const char *path, time_t atime, time_t mtime) { return setstat(SETSTAT, path, 8, (uint32_t)atime, (uint32_t)mtime); }

static int two(int type, const char *extension, const char *from, const char *to, bool from_is_path)
{
    settle(NULL);
    int slot;
    struct msg m = begin(type, &slot);
    if (extension != NULL)
        put_string(&m, extension);
    from_is_path ? put_path(&m, from) : put_string(&m, from);
    put_path(&m, to);
    int err = simple(&m, slot);
    forget_all();
    return err;
}
static int s_rename(const char *from, const char *to)
{
    return has_posix_rename ? two(EXTENDED, "posix-rename@openssh.com", from, to, true) : two(RENAME, NULL, from, to, true);
}
static int s_link(const char *from, const char *to) { return has_hardlink ? two(EXTENDED, "hardlink@openssh.com", from, to, true) : -EPERM; }
static int s_symlink(const char *target, const char *path) { return two(SYMLINK, NULL, target, path, false); } // OpenSSH's order

// REALPATH and READLINK: one name
static int one_name(int type, const char *path, bool raw, char *buf, size_t size)
{
    int slot;
    struct msg m = begin(type, &slot), r;
    raw ? put_string(&m, path) : put_path(&m, path);
    int got = talk(&m, slot, &r), err = got == NAME ? 0 : got < 0 ? got : -EPROTO;
    if (err == 0)
    {
        uint32_t n = get32(&r), len = 0;
        const uint8_t *p = get_bytes(&r, &len);
        err = n != 1 || r.bad ? -EPROTO : len >= size ? -ENAMETOOLONG : (int)len;
        if (err >= 0)
            memcpy(buf, p, len), buf[len] = '\0';
    }
    free(r.p);
    return err;
}
static int s_readlink(const char *path, char *buf, size_t size) { return one_name(READLINK, path, false, buf, size); }

static int s_space(struct fs_space *out)
{
    if (!has_statvfs)
        return 0;
    int slot;
    struct msg m = begin(EXTENDED, &slot), r;
    put_string(&m, "statvfs@openssh.com");
    put_path(&m, "/");
    int type = talk(&m, slot, &r);
    if (type == EXTENDED_REPLY)
    {
        get64(&r);
        out->block = get64(&r);
        out->blocks = get64(&r);
        get64(&r);
        out->free = get64(&r);
        out->files = get64(&r);
        out->files_free = get64(&r);
    }
    int err = type == EXTENDED_REPLY && !r.bad ? 0 : type < 0 ? type : -EPROTO;
    free(r.p);
    return err;
}

static const struct fs ops = { .stat = s_stat, .list = s_list, .open = s_open, .read = s_read, .write = s_write, .flush = s_flush, .close = s_close, .unlink = s_unlink,
                               .mkdir = s_mkdir, .rmdir = s_rmdir, .rename = s_rename, .link = s_link, .symlink = s_symlink, .readlink = s_readlink,
                               .truncate = s_truncate, .chmod = s_chmod, .utimes = s_utimes, .space = s_space };

static int fail(const char *what, int err)
{
    fprintf(stderr, "sshfs: %s%s%s\n", what, err != 0 ? ": " : "", err != 0 ? strerror(err) : "");
    return 1;
}

static int serve(char *const *ssh, const char *dir, const char *mountpoint, unsigned flags, int ready)
{
    int p[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) < 0)
        return fail("socketpair", errno);
    signal(SIGHUP, SIG_IGN); // the terminal it was started in may go
    if (fork() == 0)
    {
        dup2(p[1], 0);
        dup2(p[1], 1);
        close(p[0]), close(p[1]), close(ready);
        execvp(ssh[0], ssh);
        fail(ssh[0], errno);
        _exit(127);
    }
    close(p[1]);
    line = p[0];
    struct msg m = { 0 };
    int type;
    put32(&m, 0), put(&m, &(uint8_t){ INIT }, 1), put32(&m, 3);
    if (!transmit(&m) || !receive(line, &m, &type) || type != 2)
        return fail("the other machine did not answer (is there an SSH server with file transfer, and may you log in?)", 0);
    get32(&m);
    while (m.at < m.len && !m.bad) // the server's extensions: names and versions
    {
        uint32_t n, v;
        const uint8_t *name = get_bytes(&m, &n);
        get_bytes(&m, &v);
        #define IS(s) (n == strlen(s) && memcmp(name, s, n) == 0)
        has_posix_rename |= IS("posix-rename@openssh.com");
        has_hardlink |= IS("hardlink@openssh.com");
        has_statvfs |= IS("statvfs@openssh.com");
    }
    free(m.p);
    pthread_t t;
    pthread_create(&t, NULL, reader, (void *)(intptr_t)line);
    char full[1024], home[1024];
    int err = one_name(REALPATH, dir[0] != '\0' ? dir : ".", true, full, sizeof(full));
    if (err >= 0)
        err = one_name(REALPATH, ".", true, home, sizeof(home));
    if (err < 0)
        return fail(dir, -err);
    struct stat st;
    their_uid = UINT32_MAX; // until it is known
    base = home;
    if (s_stat("/", &st) == 0) // the home folder's owner is who we are there
        their_uid = st.st_uid;
    base = full;
    forget_all();
    if ((err = s_stat("/", &st)) < 0 || !S_ISDIR(st.st_mode))
        return fail(full, err < 0 ? -err : ENOTDIR);
    err = fs_serve(&ops, mountpoint, "fuse.sshfs", flags, 8, ready);
    return err < 0 ? fail(mountpoint, -err) : 0;
}

int main(int argc, char **argv)
{
    char *ssh[16] = { "dbclient" };
    int n = 1, opt;
    bool foreground = false;
    unsigned flags = 0;
    while ((opt = getopt(argc, argv, "p:i:yfA")) != -1)
    {
        if (opt == 'f')
            foreground = true;
        else if (opt == 'A')
            flags = SYS_FUSE_OTHERS | SYS_FUSE_MODES;
        else if (opt == 'y')
            ssh[n++] = "-y";
        else if (opt == '?')
            return 2;
        else
            ssh[n++] = opt == 'p' ? "-p" : "-i", ssh[n++] = optarg;
    }
    char *colon = argc - optind == 2 ? strrchr(argv[optind], ':') : NULL;
    if (colon == NULL || argv[optind][0] == '-')
        return fprintf(stderr, "usage: sshfs [-p PORT] [-i KEY] [-y] [-f] [-A] [USER@]HOST:[DIR] MOUNTPOINT\n"), 2;
    *colon = '\0';
    ssh[n++] = "-s", ssh[n++] = argv[optind], ssh[n++] = "sftp";
    char mountpoint[1024];
    if (realpath(argv[optind + 1], mountpoint) == NULL)
        return fail(argv[optind + 1], errno);
    our_uid = getuid(), our_gid = getgid();
    if (foreground)
        return serve(ssh, colon + 1, mountpoint, flags, -1);
    // it goes to the background once it is mounted; until then ssh may ask for a password here
    int p[2];
    char c;
    if (pipe(p) < 0)
        return fail("pipe", errno);
    pid_t pid = fork();
    if (pid == 0)
    {
        close(p[0]);
        fcntl(p[1], F_SETFD, FD_CLOEXEC);
        _exit(serve(ssh, colon + 1, mountpoint, flags, p[1]));
    }
    close(p[1]);
    if (pid > 0 && read(p[0], &c, 1) == 1)
        return 0;
    int status = 1 << 8;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) != 0 ? WEXITSTATUS(status) : 1;
}
