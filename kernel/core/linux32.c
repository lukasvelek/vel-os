#include <stdint.h>
#include "core/syscall_impl.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/kprintf.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/uspace.h"

// 32-bit Linux programs (M50b): i386's system call numbers and structures, turned into the 64-bit ones and handed to
// linux_call. Structures that differ are rewritten in the caller's own memory, below its stack pointer (its struct
// scratch), where the 64-bit call finds them as any program's: it checks them again, so nothing depends on their staying
// as they were. Calls that differ in nothing but their number are in `same`.

struct scratch {
    struct interrupt_frame *f;
    uint64_t at; // the lowest address in use
};

static uint64_t room(struct scratch *s, uint64_t len)
{
    return s->at = ALIGN_DOWN(s->at - len, 16);
}

#define L64(...) L64_(__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define L64_(nr, a1, a2, a3, a4, a5, a6, ...) \
    linux_call(s->f, nr, (uint64_t)(a1), (uint64_t)(a2), (uint64_t)(a3), (uint64_t)(a4), (uint64_t)(a5), (uint64_t)(a6))

// n pairs of 32-bit numbers (struct timespec, timeval, itimerspec, itimerval) as 64-bit ones: their address, or 0 for none.
// What can't be read is an address that can't be read either
static uint64_t widen(struct scratch *s, uint64_t user, int n)
{
    int32_t in[4];
    int64_t out[4];
    if (user == 0)
        return 0;
    if (copy_from_user(in, user, (size_t)n * 8) < 0)
        return USER_LIMIT;
    for (int i = 0; i < 2 * n; i++)
        out[i] = in[i];
    uint64_t at = room(s, sizeof(out));
    return copy_to_user(at, out, (size_t)n * 16) < 0 ? USER_LIMIT : at;
}

// and back, once the call that wrote them returned r
static int64_t narrow(uint64_t user, uint64_t at, int n, int64_t r)
{
    int64_t in[4];
    int32_t out[4];
    if (r < 0 || user == 0)
        return r;
    if (copy_from_user(in, at, (size_t)n * 16) < 0)
        return -EFAULT;
    for (int i = 0; i < 2 * n; i++) // shortcut: times after 2038 wrap, as they do for such programs on Linux; new ones use the 64-bit calls
        out[i] = (int32_t)in[i];
    return copy_to_user(user, out, (size_t)n * 8) < 0 ? -EFAULT : r;
}

static int64_t put_stat64(uint64_t user, uint64_t at, int64_t r)
{
    struct linux_stat l;
    if (r < 0)
        return r;
    if (copy_from_user(&l, at, sizeof(l)) < 0)
        return -EFAULT;
    struct {
        uint64_t dev;
        uint32_t pad0, ino32, mode, nlink, uid, gid;
        uint64_t rdev;
        uint32_t pad1;
        int64_t size;
        uint32_t blksize;
        uint64_t blocks;
        uint32_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
        uint64_t ino;
    } __attribute__((packed)) o = { .dev = l.dev, .ino32 = (uint32_t)l.ino, .mode = l.mode, .nlink = (uint32_t)l.nlink, .uid = l.uid, .gid = l.gid,
        .rdev = l.rdev, .size = l.size, .blksize = (uint32_t)l.blksize, .blocks = (uint64_t)l.blocks, .atime = (uint32_t)l.atime.sec,
        .mtime = (uint32_t)l.mtime.sec, .ctime = (uint32_t)l.ctime.sec, .ino = l.ino };
    _Static_assert(sizeof(o) == 96, "i386's struct stat64");
    return copy_to_user(user, &o, sizeof(o));
}

static int64_t statfs64(struct scratch *s, uint64_t path, int64_t fd, uint64_t size, uint64_t user)
{
    int64_t l[15];
    uint64_t at = room(s, sizeof(l));
    int64_t r = path != 0 ? L64(137, path, at) : L64(138, fd, at);
    if (r < 0 || size != 84)
        return r < 0 ? r : -EINVAL;
    if (copy_from_user(l, at, sizeof(l)) < 0)
        return -EFAULT;
    struct { uint32_t type, bsize; int64_t counts[5]; uint32_t fsid[2], namelen, frsize, flags, spare[4]; } __attribute__((packed)) o
        = { (uint32_t)l[0], (uint32_t)l[1], { l[2], l[3], l[4], l[5], l[6] }, { 0 }, (uint32_t)l[8], (uint32_t)l[9], (uint32_t)l[10], { 0 } };
    _Static_assert(sizeof(o) == 84, "i386's struct statfs64");
    return copy_to_user(user, &o, sizeof(o));
}

// n struct iovecs: their address
static uint64_t widen_iov(struct scratch *s, uint64_t user, uint64_t n)
{
    if (n == 0 || n > 1024) // the call refuses it
        return USER_LIMIT;
    uint64_t at = room(s, n * sizeof(struct sys_iovec));
    for (uint64_t i = 0; i < n; i++)
    {
        uint32_t v[2];
        if (copy_from_user(v, user + i * 8, 8) < 0 || copy_to_user(at + i * 16, &(struct sys_iovec){ v[0], v[1] }, 16) < 0)
            return USER_LIMIT;
    }
    return at;
}

struct msghdr32 { uint32_t name, namelen, iov, iovlen, control, controllen; int32_t flags; };
struct cmsghdr32 { uint32_t len; int32_t level, type; };
#define CONTROL_MAX 4096

// Control messages have a 4 bytes longer header in 64 bits and are aligned to 8. Both ways through a kernel buffer; the
// length of the result, or -errno
static int64_t convert_control(uint64_t from, uint32_t len, uint64_t to, uint32_t max, bool widen, bool *cut)
{
    if (len > CONTROL_MAX)
        return -EINVAL;
    const uint32_t in_head = widen ? sizeof(struct cmsghdr32) : sizeof(struct sys_cmsghdr), in_align = widen ? 4 : 8;
    const uint32_t out_head = widen ? sizeof(struct sys_cmsghdr) : sizeof(struct cmsghdr32), out_align = widen ? 8 : 4;
    uint8_t *in = kmalloc(len + 1), *out = kmalloc(2 * len + 16);
    memset(out, 0, 2 * len + 16);
    int64_t n = copy_from_user(in, from, len);
    for (uint32_t at = 0; n >= 0 && len - at >= in_head;)
    {
        uint32_t size;
        int32_t what[2];
        memcpy(&size, in + at, 4);
        memcpy(what, in + at + in_head - 8, 8);
        if (size < in_head || size > len - at)
        {
            n = widen ? -EINVAL : n;
            break;
        }
        uint32_t data = size - in_head;
        if ((uint64_t)n + out_head + data > max)
        {
            *cut = true;
            break;
        }
        memcpy(out + n, &(uint32_t){ out_head + data }, 4);
        memcpy(out + n + out_head - 8, what, 8);
        memcpy(out + n + out_head, in + at + in_head, data);
        n += ALIGN_UP(out_head + data, out_align);
        at += ALIGN_UP(size, in_align) < len - at ? ALIGN_UP(size, in_align) : len - at;
    }
    if (n > max)
        n = max;
    if (n > 0 && copy_to_user(to, out, (size_t)n) < 0)
        n = -EFAULT;
    kfree(in);
    kfree(out);
    return n;
}

static int64_t message(struct scratch *s, int64_t fd, uint64_t user, uint64_t flags, bool send)
{
    struct msghdr32 m;
    if (copy_from_user(&m, user, sizeof(m)) < 0)
        return -EFAULT;
    if (m.iovlen > 1024)
        return -EMSGSIZE;
    struct sys_msghdr l = { .name = m.name, .namelen = m.namelen, .iovlen = m.iovlen, .flags = m.flags };
    if (m.iovlen > 0)
        l.iov = widen_iov(s, m.iov, m.iovlen);
    if (m.control != 0 && m.controllen >= sizeof(struct cmsghdr32))
    {
        uint32_t len = m.controllen < CONTROL_MAX ? m.controllen : CONTROL_MAX;
        l.control = room(s, 2 * CONTROL_MAX + 16);
        l.controllen = len + 4; // holds as much of one message as the caller's holds
        if (send)
        {
            int64_t n = convert_control(m.control, m.controllen, l.control, 2 * CONTROL_MAX + 16, true, &(bool){ false });
            if (n < 0)
                return n;
            l.controllen = (uint32_t)n;
        }
    }
    uint64_t at = room(s, sizeof(l));
    if (copy_to_user(at, &l, sizeof(l)) < 0)
        return -EFAULT;
    int64_t r = L64(send ? 46 : 47, fd, at, flags);
    if (r < 0 || send)
        return r;
    if (copy_from_user(&l, at, sizeof(l)) < 0)
        return -EFAULT;
    m.namelen = l.namelen;
    m.flags = l.flags;
    if (l.control != 0)
    {
        bool cut = false;
        int64_t n = convert_control(l.control, l.controllen, m.control, m.controllen, false, &cut);
        if (n < 0)
            return n;
        m.controllen = (uint32_t)n;
        m.flags |= cut ? SYS_MSG_CTRUNC : 0;
    }
    else
        m.controllen = 0;
    return copy_to_user(user, &m, sizeof(m)) < 0 ? -EFAULT : r;
}

static int64_t sendmmsg(struct scratch *s, int64_t fd, uint64_t user, uint64_t n, uint64_t flags)
{
    int64_t sent = 0;
    const uint64_t top = s->at;
    for (; sent < (int64_t)n && sent < 1024; sent++)
    {
        uint64_t m = user + (uint64_t)sent * (sizeof(struct msghdr32) + 4);
        s->at = top;
        int64_t r = message(s, fd, m, flags, true);
        if (r >= 0 && copy_to_user(m + sizeof(struct msghdr32), &(uint32_t){ (uint32_t)r }, 4) < 0)
            r = -EFAULT;
        if (r < 0)
            return sent > 0 ? sent : r;
    }
    return sent;
}

static int64_t socketcall(struct scratch *s, uint64_t call, uint64_t user)
{
    // how many arguments, and the 64-bit call that takes them as they are (0: below)
    static const struct { uint8_t n; uint16_t nr; } calls[] = { [1] = { 3, 41 }, { 3, 49 }, { 3, 42 }, { 2, 50 }, { 3, 43 }, { 3, 51 }, { 3, 52 },
        { 4, 53 }, { 4, 44 }, { 4, 45 }, { 6, 44 }, { 6, 45 }, { 2, 48 }, { 5, 54 }, { 5, 55 }, { 3, 0 }, { 3, 0 }, { 4, 288 }, [20] = { 4, 0 } };
    uint32_t a[6] = { 0 };
    if (call >= sizeof(calls) / sizeof(calls[0]) || calls[call].n == 0)
        return -EINVAL;
    if (copy_from_user(a, user, calls[call].n * 4) < 0)
        return -EFAULT;
    int64_t fd = (int32_t)a[0];
    switch (call)
    {
        case 16: return message(s, fd, a[1], a[2], true);
        case 17: return message(s, fd, a[1], a[2], false);
        case 20: return sendmmsg(s, fd, a[1], a[2], a[3]);
        default: return L64(calls[call].nr, a[0], a[1], a[2], a[3], a[4], a[5]);
    }
}

// F_GETLK, F_SETLK and F_SETLKW with the old struct flock (5 to 7) or flock64 (12 to 14)
static int64_t file_lock(struct scratch *s, int64_t fd, uint64_t cmd, uint64_t user)
{
    const bool wide = cmd >= 12;
    struct { int16_t type, whence; int32_t start, len, pid; } o;
    struct { int16_t type, whence; int64_t start, len; int32_t pid; } __attribute__((packed)) w;
    if (wide ? copy_from_user(&w, user, sizeof(w)) < 0 : copy_from_user(&o, user, sizeof(o)) < 0)
        return -EFAULT;
    struct sys_flock l = wide ? (struct sys_flock){ .type = w.type, .whence = w.whence, .start = w.start, .len = w.len }
                              : (struct sys_flock){ .type = o.type, .whence = o.whence, .start = o.start, .len = o.len };
    uint64_t at = room(s, sizeof(l));
    if (copy_to_user(at, &l, sizeof(l)) < 0)
        return -EFAULT;
    int64_t r = L64(72, fd, wide ? cmd - 7 : cmd, at);
    if (r < 0 || (cmd != 5 && cmd != 12))
        return r;
    if (copy_from_user(&l, at, sizeof(l)) < 0)
        return -EFAULT;
    w.type = o.type = l.type, w.whence = o.whence = l.whence, w.start = l.start, w.len = l.len, w.pid = o.pid = l.pid;
    o.start = (int32_t)l.start, o.len = (int32_t)l.len;
    return wide ? copy_to_user(user, &w, sizeof(w)) : copy_to_user(user, &o, sizeof(o));
}

static int64_t sigaction(struct scratch *s, uint64_t sig, uint64_t user_new, uint64_t user_old, uint64_t size)
{
    struct { uint32_t handler, flags, restorer; uint64_t mask; } __attribute__((packed)) o;
    uint64_t w[4], new = user_new != 0 ? room(s, sizeof(w)) : 0, old = user_old != 0 ? room(s, sizeof(w)) : 0;
    if (user_new != 0)
    {
        if (copy_from_user(&o, user_new, sizeof(o)) < 0)
            return -EFAULT;
        w[0] = o.handler, w[1] = o.flags, w[2] = o.restorer, w[3] = o.mask;
        if (copy_to_user(new, w, sizeof(w)) < 0)
            return -EFAULT;
    }
    int64_t r = L64(13, sig, new, old, size);
    if (r < 0 || user_old == 0)
        return r;
    if (copy_from_user(w, old, sizeof(w)) < 0)
        return -EFAULT;
    o.handler = (uint32_t)w[0], o.flags = (uint32_t)w[1], o.restorer = (uint32_t)w[2], o.mask = w[3];
    return copy_to_user(user_old, &o, sizeof(o));
}

static int64_t sigaltstack(struct scratch *s, uint64_t user_new, uint64_t user_old)
{
    uint32_t o[3];
    uint64_t w[3], new = user_new != 0 ? room(s, sizeof(w)) : 0, old = user_old != 0 ? room(s, sizeof(w)) : 0;
    if (user_new != 0)
    {
        if (copy_from_user(o, user_new, sizeof(o)) < 0)
            return -EFAULT;
        w[0] = o[0], w[1] = o[1], w[2] = o[2];
        if (copy_to_user(new, w, sizeof(w)) < 0)
            return -EFAULT;
    }
    int64_t r = L64(131, new, old);
    if (r < 0 || user_old == 0)
        return r;
    if (copy_from_user(w, old, sizeof(w)) < 0)
        return -EFAULT;
    o[0] = (uint32_t)w[0], o[1] = (uint32_t)w[1], o[2] = (uint32_t)w[2];
    return copy_to_user(user_old, o, sizeof(o));
}

// getrlimit, setrlimit: ~0 is no limit in both sizes
static int64_t rlimit(struct scratch *s, uint64_t resource, uint64_t user, bool set)
{
    uint32_t o[2];
    uint64_t w[2], at = room(s, sizeof(w));
    if (set)
    {
        if (copy_from_user(o, user, sizeof(o)) < 0)
            return -EFAULT;
        w[0] = o[0] == UINT32_MAX ? UINT64_MAX : o[0], w[1] = o[1] == UINT32_MAX ? UINT64_MAX : o[1];
        return copy_to_user(at, w, sizeof(w)) < 0 ? -EFAULT : L64(160, resource, at);
    }
    int64_t r = L64(97, resource, at);
    if (r < 0)
        return r;
    if (copy_from_user(w, at, sizeof(w)) < 0)
        return -EFAULT;
    o[0] = w[0] > UINT32_MAX ? UINT32_MAX : (uint32_t)w[0], o[1] = w[1] > UINT32_MAX ? UINT32_MAX : (uint32_t)w[1];
    return copy_to_user(user, o, sizeof(o));
}

static int64_t shmctl(struct scratch *s, uint64_t id, uint64_t cmd, uint64_t user)
{
    uint32_t w[28];
    uint64_t at = room(s, sizeof(w));
    int64_t r = L64(31, id, cmd, at);
    if (r < 0 || cmd != 2) // IPC_STAT
        return r;
    if (copy_from_user(w, at, sizeof(w)) < 0)
        return -EFAULT;
    // the owner and mode are the same, then the size, times (each with its upper half after it), who, how many
    uint32_t o[21] = { w[0], w[1], w[2], w[3], w[4], w[5], w[6], [9] = w[12], w[14], w[15], w[16], w[17], w[18], w[19], w[20], w[21], w[22] };
    return copy_to_user(user, o, sizeof(o));
}

static int64_t sysinfo(struct scratch *s, uint64_t user)
{
    struct { int64_t uptime; uint64_t loads[3], ram[6]; uint16_t procs, pad; uint64_t high[2]; uint32_t unit; } w;
    uint64_t at = room(s, sizeof(w));
    int64_t r = L64(99, at);
    if (r < 0)
        return r;
    if (copy_from_user(&w, at, sizeof(w)) < 0)
        return -EFAULT;
    uint32_t o[16] = { (uint32_t)w.uptime };
    for (int i = 0; i < 6; i++) // in pages: bytes may not fit
        o[4 + i] = (uint32_t)(w.ram[i] * w.unit / PAGE_SIZE);
    o[10] = w.procs;
    o[13] = PAGE_SIZE;
    return copy_to_user(user, o, sizeof(o));
}

// ---- thread-local storage: descriptors of the thread's own in the GDT ----

struct user_desc { int32_t entry; uint32_t base, limit, bits; };
#define DESC_EMPTY 0x28 // bits of an entry to clear: read_exec_only and seg_not_present

// The user's struct user_desc at `user` goes into segs; with entry -1 into a free one, whose number it is told
static int64_t set_tls(struct thread_segs *segs, uint64_t user)
{
    struct user_desc d;
    if (copy_from_user(&d, user, sizeof(d)) < 0)
        return -EFAULT;
    if (d.entry == -1)
    {
        int i = 0;
        while (i < GDT_TLS_COUNT && segs->tls[i] != 0)
            i++;
        if (i == GDT_TLS_COUNT)
            return -ESRCH;
        d.entry = GDT_TLS + i;
        if (copy_to_user(user, &d.entry, 4) < 0)
            return -EFAULT;
    }
    if (d.entry < GDT_TLS || d.entry >= GDT_TLS + GDT_TLS_COUNT)
        return -EINVAL;
    uint64_t v = 0;
    if (!(d.base == 0 && d.limit == 0 && (d.bits & 0x28) == DESC_EMPTY))
    {
        // bits: 0 32-bit, 1-2 contents (data, stack, code), 3 read only, 4 limit in pages, 5 not present, 6 for the system
        if ((d.bits >> 1 & 3) > 1 || (d.bits & 0x20) || d.limit > 0xFFFFF)
            return -EINVAL; // shortcut: data segments only; code segments when an old DOS emulator or Wine's 16-bit part needs them
        uint64_t access = 0xF1 | (d.bits >> 1 & 3) << 2 | (d.bits & 8 ? 0 : 2); // present, ring 3, data, accessed
        uint64_t flags = (d.bits >> 4 & 1) << 3 | (d.bits & 1) << 2 | (d.bits >> 6 & 1);
        v = (d.limit & 0xFFFF) | (uint64_t)(d.base & 0xFFFFFF) << 16 | access << 40 | (uint64_t)(d.limit >> 16) << 48 | flags << 52
          | (uint64_t)(d.base >> 24) << 56;
    }
    segs->tls[d.entry - GDT_TLS] = v;
    return 0;
}

static int64_t get_tls(uint64_t user)
{
    struct thread_segs segs = thread_get_segs();
    struct user_desc d;
    if (copy_from_user(&d, user, sizeof(d)) < 0)
        return -EFAULT;
    if (d.entry < GDT_TLS || d.entry >= GDT_TLS + GDT_TLS_COUNT)
        return -EINVAL;
    uint64_t v = segs.tls[d.entry - GDT_TLS];
    d.base = (uint32_t)(v >> 16 & 0xFFFFFF) | (uint32_t)(v >> 56) << 24;
    d.limit = (uint32_t)(v & 0xFFFF) | (uint32_t)(v >> 48 & 0xF) << 16;
    d.bits = v == 0 ? DESC_EMPTY : (uint32_t)((v >> 54 & 1) | (v >> 42 & 3) << 1 | (~v >> 41 & 1) << 3 | (v >> 55 & 1) << 4 | (v >> 52 & 1) << 6);
    return copy_to_user(user, &d, sizeof(d));
}

static int64_t clone(struct scratch *s, uint64_t flags, uint64_t stack, uint64_t ptid, uint64_t tls, uint64_t ctid)
{
    const uint64_t settls = 0x00080000;
    if (!(flags & 0x00010000)) // CLONE_THREAD
        return flags & settls ? -EINVAL : L64(56, flags, stack, ptid, ctid);
    struct thread_segs segs = thread_get_segs();
    int64_t err = flags & settls ? set_tls(&segs, tls) : 0;
    if (err < 0 || !(flags & 0x100)) // CLONE_VM
        return err < 0 ? err : -EINVAL;
    return process_clone(s->f, stack, 0, flags & 0x00100000 ? ptid : 0, flags & 0x00200000 ? ctid : 0, &segs); // CLONE_PARENT_SETTID, _CHILD_CLEARTID
}

// ---- the calls ----

// i386's number -> x86_64's, plus one, where the arguments mean the same
static const uint16_t same[] = {
#define S(nr32, nr64) [nr32] = (nr64) + 1
    S(1, 60), S(3, 0), S(4, 1), S(5, 2), S(6, 3), S(8, 85), S(9, 86), S(10, 87), S(11, 59), S(12, 80), S(15, 90), S(20, 39), S(24, 102),
    S(27, 37), S(29, 34), S(33, 21), S(36, 162), S(37, 62), S(38, 82), S(39, 83), S(40, 84), S(41, 32), S(42, 22), S(45, 12), S(47, 104), S(49, 107),
    S(50, 108), S(54, 16), S(57, 109), S(60, 95), S(63, 33), S(64, 110), S(65, 111), S(66, 112), S(83, 88), S(85, 89), S(91, 11), S(93, 77),
    S(94, 91), S(97, 141), S(118, 74), S(122, 63), S(125, 10), S(132, 121), S(133, 81), S(143, 73), S(147, 124), S(148, 75), S(155, 143), S(156, 144),
    S(157, 145), S(158, 24), S(159, 146), S(160, 147), S(163, 25), S(172, 157), S(175, 14), S(179, 130), S(183, 79), S(184, 125), S(185, 126), S(190, 58),
    S(198, 94), S(199, 102), S(200, 104), S(201, 107), S(202, 108), S(203, 113), S(204, 114), S(205, 115), S(206, 116), S(207, 93), S(208, 117),
    S(209, 118), S(210, 119), S(211, 120), S(212, 92), S(213, 105), S(214, 106), S(215, 122), S(216, 123), S(144, 26), S(219, 28), S(220, 217), S(224, 186),
    S(226, 188), S(227, 189), S(228, 190), S(229, 191), S(230, 192), S(231, 193), S(232, 194), S(233, 195), S(234, 196), S(235, 197), S(236, 198), S(237, 199),
    S(238, 200), S(241, 203), S(242, 204), S(252, 231), S(254, 213), S(255, 233), S(256, 232), S(258, 218), S(262, 225), S(263, 226), S(270, 234),
    S(272, 221), S(291, 253), S(292, 254), S(293, 255), S(295, 257), S(296, 258), S(298, 260), S(301, 263), S(302, 264), S(303, 265), S(304, 266),
    S(305, 267), S(306, 268), S(307, 269), S(311, 273), S(319, 281), S(322, 283), S(323, 284), S(324, 285), S(328, 290), S(329, 291), S(330, 292),
    S(331, 293), S(332, 294), S(340, 302), S(353, 316), S(355, 318), S(356, 319), S(359, 41), S(360, 53), S(361, 49), S(362, 42), S(363, 50),
    S(364, 288), S(365, 55), S(366, 54), S(367, 51), S(368, 52), S(369, 44), S(371, 45), S(373, 48), S(377, 326), S(383, 332), S(386, 334), S(395, 29),
    S(397, 30), S(398, 67),
    // with 64-bit times
    S(403, 228), S(404, 227), S(406, 229), S(407, 230), S(408, 224), S(409, 223), S(410, 287), S(411, 286), S(412, 280), S(414, 271), S(421, 128), S(422, 202),
    S(434, 434), S(435, 435), S(436, 436), S(437, 437), S(439, 439),
    S(218, 27), S(239, 40), S(321, 282), S(327, 289), S(318, 309), S(452, 452), S(344, 306),
#undef S
};

bool linux32_restartable(uint64_t nr)
{
    switch (nr)
    {
        case 55: case 102: case 114: case 145: case 146: case 180: case 181: case 221: case 370: case 372: // those rewritten below
            return true;
        default:
            return nr < sizeof(same) / sizeof(same[0]) && same[nr] != 0 && linux_restartable(same[nr] - 1);
    }
}

static int64_t missing32(uint64_t nr)
{
    static uint64_t seen[8];
    if (nr < 512 && !(__atomic_fetch_or(&seen[nr / 64], 1ULL << nr % 64, __ATOMIC_RELAXED) >> nr % 64 & 1))
        kprintf("linux: %s wants 32-bit system call %lu, which is missing\n", thread_current_process()->name, nr);
    return -ENOSYS;
}

int64_t syscall_linux32(struct interrupt_frame *f)
{
    const uint64_t nr = (uint32_t)f->rax, a1 = (uint32_t)f->rbx, a2 = (uint32_t)f->rcx, a3 = (uint32_t)f->rdx, a4 = (uint32_t)f->rsi,
                   a5 = (uint32_t)f->rdi, a6 = (uint32_t)f->rbp;
    const int64_t fd = (int32_t)a1;
    struct scratch scratch = { f, (uint32_t)f->rsp }, *s = &scratch;
    static const uint8_t zeros[72];
    uint64_t at, at2;
    int64_t r;

    if (nr < sizeof(same) / sizeof(same[0]) && same[nr] != 0)
        return L64(same[nr] - 1, a1, a2, a3, a4, a5, a6);
    #define TWO(lo, hi) ((lo) | (hi) << 32) // a 64-bit argument in two registers
    switch (nr)
    {
        case 2:   return L64(57);
        case 13:  // time
            r = L64(201, 0);
            return a1 != 0 && copy_to_user(a1, &(int32_t){ (int32_t)r }, 4) < 0 ? -EFAULT : r;
        case 19:  return L64(8, fd, (int32_t)a2, a3);
        case 43:  // times
            r = L64(100, 0);
            return a1 != 0 && copy_to_user(a1, zeros, 16) < 0 ? -EFAULT : (int32_t)(r & INT32_MAX);
        case 55: case 221: // fcntl, fcntl64
            return (a2 >= 5 && a2 <= 7) || (a2 >= 12 && a2 <= 14) ? file_lock(s, fd, a2, a3) : L64(72, fd, a2, a3);
        case 75:  return rlimit(s, a1, a2, true);
        case 76: case 191: return rlimit(s, a1, a2, false);
        case 77:  return copy_to_user(a2, zeros, 72); // getrusage: no accounting yet
        case 78:  at = room(s, 16); return a1 == 0 ? 0 : narrow(a1, at, 1, L64(96, at)); // gettimeofday
        case 90:  // the old mmap: its arguments in memory, the offset in bytes
        {
            uint32_t a[6];
            return copy_from_user(a, a1, sizeof(a)) < 0 ? -EFAULT : L64(9, a[0], a[1], a[2], a[3], a[4], a[5]);
        }
        case 102: return socketcall(s, a1, a2);
        case 104: at = widen(s, a2, 2), at2 = room(s, 32); return narrow(a3, at2, 2, L64(38, a1, at, a3 != 0 ? at2 : 0));
        case 105: at = room(s, 32); return narrow(a2, at, 2, L64(36, a1, at));
        case 114: // wait4
            r = L64(61, a1, a2, a3, 0);
            return r >= 0 && a4 != 0 && copy_to_user(a4, zeros, 72) < 0 ? -EFAULT : r;
        case 116: return sysinfo(s, a1);
        case 117: // ipc: System V shared memory. shortcut: no semaphores and messages, as in the 64-bit calls
            if ((a1 & 0xFFFF) == 21)
            {
                r = L64(30, a2, a5, a3);
                return r < 0 && r > -4096 ? r : copy_to_user(a4, &(uint32_t){ (uint32_t)r }, 4);
            }
            return a1 == 22 ? L64(67, a5) : a1 == 23 ? L64(29, a2, a3, a4) : a1 == 24 ? shmctl(s, a2, a3 & 0xFF, a5) : missing32(nr);
        case 119: process_sigreturn32(f, false); return (int32_t)f->rax;
        case 173: process_sigreturn32(f, true); return (int32_t)f->rax;
        case 120: return clone(s, a1, a2, a3, a4, a5);
        case 140: // _llseek
            r = L64(8, fd, TWO(a3, a2), a5);
            return r < 0 ? r : copy_to_user(a4, &r, 8);
        case 142: return L64(23, a1, a2, a3, a4, widen(s, a5, 1)); // select
        case 145: case 146: return L64(nr == 145 ? 19 : 20, fd, widen_iov(s, a2, a3), a3);
        case 333: case 334: return L64(nr == 333 ? 295 : 296, fd, widen_iov(s, a2, a3), a3, TWO(a4, a5));
        case 162: at = widen(s, a1, 1), at2 = room(s, 16); // nanosleep
            r = L64(35, at, a2 != 0 ? at2 : 0);
            return r == -EINTR && narrow(a2, at2, 1, 0) < 0 ? -EFAULT : r;
        case 267: at = widen(s, a3, 1), at2 = room(s, 16); // clock_nanosleep
            r = L64(230, a1, a2, at, a4 != 0 ? at2 : 0);
            return r == -EINTR && !(a2 & 1) && narrow(a4, at2, 1, 0) < 0 ? -EFAULT : r;
        case 168: return L64(7, a1, a2, (int32_t)a3);
        case 174: return sigaction(s, a1, a2, a3, a4);
        case 177: return L64(128, a1, a2, widen(s, a3, 1), a4); // rt_sigtimedwait
        case 180: return L64(17, fd, a2, a3, TWO(a4, a5));
        case 181: return L64(18, fd, a2, a3, TWO(a4, a5));
        case 186: return sigaltstack(s, a1, a2);
        case 187: // sendfile: a 32-bit offset
        {
            int32_t off = 0;
            at = room(s, 8);
            if (a3 != 0 && (copy_from_user(&off, a3, 4) < 0 || copy_to_user(at, &(int64_t){ off }, 8) < 0))
                return -EFAULT;
            r = L64(40, fd, (int32_t)a2, a3 != 0 ? at : 0, a4);
            if (r < 0 || a3 == 0)
                return r;
            return copy_from_user(&off, at, 4) < 0 || copy_to_user(a3, &off, 4) < 0 ? -EFAULT : r;
        }
        case 192: return L64(9, a1, a2, a3, a4, (int32_t)a5, a6 << 12); // mmap2
        case 194: return L64(77, fd, TWO(a2, a3)); // ftruncate64
        case 195: at = room(s, sizeof(struct linux_stat)); return put_stat64(a2, at, L64(4, a1, at));
        case 196: at = room(s, sizeof(struct linux_stat)); return put_stat64(a2, at, L64(6, a1, at));
        case 197: at = room(s, sizeof(struct linux_stat)); return put_stat64(a2, at, L64(5, fd, at));
        case 284: // waitid: what follows si_code starts 4 bytes earlier in a 32-bit siginfo_t
        {
            uint32_t info[32];
            at = room(s, sizeof(info));
            r = L64(247, a1, (int32_t)a2, a3 != 0 ? at : 0, a4);
            if (r < 0)
                return r;
            if (a3 != 0)
            {
                if (copy_from_user(info, at, sizeof(info)) < 0)
                    return -EFAULT;
                memmove(&info[3], &info[4], 28 * sizeof(info[0]));
                if (copy_to_user(a3, info, sizeof(info)) < 0)
                    return -EFAULT;
            }
            return a5 != 0 && copy_to_user(a5, zeros, 72) < 0 ? -EFAULT : r;
        }
        case 300: at = room(s, sizeof(struct linux_stat)); return put_stat64(a3, at, L64(262, a1, a2, at, a4));
        case 225: return 0; // readahead
        case 240: // futex: a time only when waiting
            return L64(202, a1, a2, a3, (a2 & 0x7F) == 0 || (a2 & 0x7F) == 6 || (a2 & 0x7F) == 9 ? widen(s, a4, 1) : a4, a5, a6);
        case 243:
        {
            struct thread_segs segs = thread_get_segs();
            if ((r = set_tls(&segs, a1)) == 0)
                thread_set_segs(&segs);
            return r;
        }
        case 244: return get_tls(a1);
        case 259: // timer_create
        {
            uint32_t e[3];
            uint64_t w[2];
            if (a2 != 0)
            {
                if (copy_from_user(e, a2, sizeof(e)) < 0)
                    return -EFAULT;
                w[0] = e[0], w[1] = TWO((uint64_t)e[1], (uint64_t)e[2]);
                if (copy_to_user(at = room(s, 16), w, 16) < 0)
                    return -EFAULT;
            }
            return L64(222, a1, a2 != 0 ? at : 0, a3);
        }
        case 260: at = widen(s, a3, 2), at2 = room(s, 32); return narrow(a4, at2, 2, L64(223, a1, a2, at, a4 != 0 ? at2 : 0));
        case 261: at = room(s, 32); return narrow(a2, at, 2, L64(224, a1, at));
        case 264: return L64(227, a1, widen(s, a2, 1));
        case 265: at = room(s, 16); return narrow(a2, at, 1, L64(228, a1, at));
        case 266: at = room(s, 16); return narrow(a2, at, 1, L64(229, a1, a2 != 0 ? at : 0));
        case 268: return a1 == 0 ? -EFAULT : statfs64(s, a1, 0, a2, a3);
        case 269: return statfs64(s, 0, fd, a2, a3);
        case 308: case 413: // pselect6, _time64: the mask and its size in memory
        {
            uint32_t sig[2] = { 0 };
            if (a6 != 0 && copy_from_user(sig, a6, 8) < 0)
                return -EFAULT;
            if (copy_to_user(at = room(s, 16), (uint64_t[]){ sig[0], sig[1] }, 16) < 0)
                return -EFAULT;
            return L64(270, a1, a2, a3, a4, nr == 308 ? widen(s, a5, 1) : a5, at);
        }
        case 309: return L64(271, a1, a2, widen(s, a3, 1), a4, a5);
        case 320: return L64(280, a1, a2, widen(s, a3, 2), a4);
        case 325: at = widen(s, a3, 2), at2 = room(s, 32); return narrow(a4, at2, 2, L64(286, fd, a2, at, a4 != 0 ? at2 : 0));
        case 326: at = room(s, 32); return narrow(a2, at, 2, L64(287, fd, at));
        case 345: return sendmmsg(s, fd, a2, a3, a4);
        case 370: return message(s, fd, a2, a3, true);
        case 372: return message(s, fd, a2, a3, false);
        case 396: return shmctl(s, a1, a2 & 0xFF, a3);
        case 384: return -EINVAL; // arch_prctl: nothing of it is for 32-bit programs, but the C library asks
        default:  return missing32(nr);
    }
}
