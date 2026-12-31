#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "fs/devfs.h"
#include "fs/tmpfs.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "drivers/input.h"
#include "drivers/console.h"
#include "drivers/audio.h"
#include "core/kprintf.h"
#include "arch/cpu.h"
#include "arch/kvm.h"
#include "fs/fuse.h"
#include "drivers/virtio_gpu.h"
#include "drivers/pty.h"
#include "net/net.h"
#include "core/kcov.h"
#include "drivers/block.h"
#include "drivers/mirror.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "drivers/tty.h"
#include "core/process.h"
#include "mm/uspace.h"
#include "core/syscall_impl.h"
#include "lib/vcrypt.h"
#include "lib/monocypher/monocypher.h"

struct dev_node {
    struct vnode vn;    // first, so a vnode * is a dev_node *
    const char *name;
    const struct file_ops *ops; // NULL: the console
    uint32_t mode;              // at boot; login gives the screen and input devices to its user
    bool seat;                  // the screen's and the keyboard's: a new owner (chown) ends what was open before (M55a)
    uint32_t owners;            // how many it has had
};

// M55a: opened by an earlier owner: that user's programs must not see the screen or the keys of the one who has them now
static bool revoked(struct file *f)
{
    struct dev_node *n = (struct dev_node *)f->vnode;
    return n->seat && (uint32_t)(uintptr_t)f->priv != __atomic_load_n(&n->owners, __ATOMIC_ACQUIRE);
}

static uint8_t *fb_bytes;

static int64_t null_read(struct file *f, void *buf, uint64_t len)
{
    (void)f, (void)buf, (void)len;
    return 0;
}

static int64_t sink_write(struct file *f, const void *buf, uint64_t len)
{
    (void)f, (void)buf;
    return len;
}

static int64_t zero_read(struct file *f, void *buf, uint64_t len)
{
    (void)f;
    memset(buf, 0, len);
    return len;
}

// how many of len bytes at the file's offset fit in the framebuffer
static uint64_t fb_span(struct file *f, uint64_t len)
{
    uint64_t size = f->vnode->size;
    return f->offset >= size ? 0 : len < size - f->offset ? len : size - f->offset;
}

static int64_t fb_read(struct file *f, void *buf, uint64_t len)
{
    if (revoked(f))
        return -EIO;
    len = fb_span(f, len);
    memcpy(buf, fb_bytes + f->offset, len);
    f->offset += len;
    return len;
}

static struct { uint32_t width, height, pitch, bpp; } fb_info; // /dev/fbinfo, for programs that draw on fb0
static uint32_t full_w, full_h; // the boot mode: fb_info.width and height may be smaller (fbmode)

static int64_t fb_write(struct file *f, const void *buf, uint64_t len)
{
    if (revoked(f))
        return -EIO;
    uint64_t n = fb_span(f, len);
    if (n == 0 && len > 0)
        return -ENOSPC;
    memcpy(fb_bytes + f->offset, buf, n);
    console_drawn(); // the boot logo is over
    screen_changed(f->offset / fb_info.pitch, (f->offset + n - 1) / fb_info.pitch + 1);
    f->offset += n;
    return n;
}

// while fb0 is open, its owner has the screen: the kernel console stops drawing on it
static void fb_close(struct file *f)
{
    if (revoked(f)) // it is somebody else's screen by now
        return;
    console_pause(false);
    screen_cursor_move(0, 0, false); // the console has no pointer
    if (fb_info.width != full_w || fb_info.height != full_h) // the mode lasts as long as the screen is a program's
    {
        screen_set_mode(full_w, full_h, false);
        fb_info.width = full_w;
        fb_info.height = full_h;
    }
}

static const struct file_ops null_ops = { .read = null_read, .write = sink_write };
static const struct file_ops zero_ops = { .read = zero_read, .write = sink_write };

// /dev/kmsg (M37f): what the kernel printed, the last 64 KiB, read from the start; a reader that stays open gets what
// comes after (M53c: the offset is the position in everything ever printed). In chunks so a fault on the caller's
// buffer never happens under kprintf's lock
static int64_t kmsg_read(struct file *f, void *buf, uint64_t len)
{
    char chunk[512];
    uint64_t done = 0;
    while (done < len)
    {
        size_t n = klog_copy(chunk, &f->offset, len - done < sizeof(chunk) ? len - done : sizeof(chunk));
        if (n == 0)
            break;
        memcpy((char *)buf + done, chunk, n);
        done += n;
    }
    return done;
}

static const struct file_ops kmsg_ops = { .read = kmsg_read };
static const struct file_ops fb_ops = { .read = fb_read, .write = fb_write, .close = fb_close };

static int64_t fbinfo_read(struct file *f, void *buf, uint64_t len)
{
    if (f->offset != 0)
        return 0;
    if (len < sizeof(fb_info))
        return -EINVAL;

    memcpy(buf, &fb_info, sizeof(fb_info));
    f->offset = sizeof(fb_info);

    return sizeof(fb_info);
}

static int64_t input_dev_read(struct file *f, void *buf, uint64_t len)
{
    return revoked(f) ? -EIO : input_read(buf, len);
}

static void input_dev_close(struct file *f)
{
    (void)f;
    input_close();
}

static const struct file_ops fbinfo_ops = { .read = fbinfo_read, .write = sink_write };

// /dev/fbmode (M28e): reads "WIDTHxHEIGHT BOOTWIDTHxBOOTHEIGHT\n" (the part of the screen shown, and the boot mode); writing one smaller than
// the boot mode changes it (virtio-gpu only), and fbinfo follows. Back to the boot mode when fb0 closes.
static int64_t fbmode_read(struct file *f, void *buf, uint64_t len)
{
    char text[24];
    int n = ksnprintf(text, sizeof(text), "%ux%u %ux%u\n", fb_info.width, fb_info.height, full_w, full_h);
    if (f->offset >= (uint64_t)n)
        return 0;
    uint64_t k = len < (uint64_t)n - f->offset ? len : (uint64_t)n - f->offset;
    memcpy(buf, text + f->offset, k);
    f->offset += k;
    return k;
}

static int64_t fbmode_write(struct file *f, const void *buf, uint64_t len)
{
    if (revoked(f))
        return -EIO;
    char text[24];
    if (len == 0 || len >= sizeof(text))
        return -EINVAL;
    memcpy(text, buf, len);
    text[len] = '\0';
    uint32_t w = 0, h = 0;
    char *p = text;
    for (; *p >= '0' && *p <= '9' && w < 100000; p++)
        w = w * 10 + (*p - '0');
    if (*p++ != 'x')
        return -EINVAL;
    for (; *p >= '0' && *p <= '9' && h < 100000; p++)
        h = h * 10 + (*p - '0');
    int r = screen_set_mode(w, h, true);
    if (r < 0)
        return r;
    fb_info.width = w;
    fb_info.height = h;
    return len;
}

// /dev/fbcursor: 12 bytes {int32 x, y, visible} move or show the host's pointer; 8 + 64 * 64 * 4 bytes
// {int32 hot_x, hot_y; uint32 pixels[64 * 64]} give it an image (ARGB)
static int64_t fbcursor_write(struct file *f, const void *buf, uint64_t len)
{
    if (revoked(f))
        return -EIO;
    if (len != 12 && len != 8 + CURSOR_SIZE * CURSOR_SIZE * 4)
        return -EINVAL;
    int32_t *v = kmalloc(len); // the driver copies it under its lock, where the user's buffer may not fault
    if (v == NULL)
        return -ENOMEM;
    memcpy(v, buf, len);
    int r = len == 12 ? screen_cursor_move(v[0], v[1], v[2] != 0) : screen_cursor_image(v[0], v[1], (const uint32_t *)(v + 2));
    kfree(v);
    return r < 0 ? r : (int64_t)len;
}

// /dev/urandom and /dev/random (M31a): random_u64's bytes (RDRAND/RDSEED), never blocking; mbedTLS and
// other ports read their entropy here
static int64_t random_read(struct file *f, void *buf, uint64_t len)
{
    (void)f;
    uint8_t *p = buf;
    for (uint64_t i = 0; i < len; i += 8)
    {
        uint64_t v = random_u64();
        memcpy(p + i, &v, len - i < 8 ? len - i : 8);
    }
    return len;
}

static const struct file_ops random_ops = { .read = random_read, .write = sink_write };
static const struct file_ops fbmode_ops = { .read = fbmode_read, .write = fbmode_write };
static const struct file_ops fbcursor_ops = { .read = null_read, .write = fbcursor_write };
static int16_t input_dev_poll(struct file *f, int16_t events)
{
    if (revoked(f))
        return SYS_POLLERR;
    return (input_pending() ? events & SYS_POLLIN : 0) | (events & SYS_POLLOUT);
}

// the pointer's range: positions are already scaled to the screen (usb_hid.c)
static int64_t input_dev_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    (void)f;
    if (request != SYS_EVIOCGABS(0) && request != SYS_EVIOCGABS(1))
        return -ENOTTY;
    if (!user_writable(arg, sizeof(struct sys_input_absinfo)))
        return -EFAULT;
    uint32_t size = request == SYS_EVIOCGABS(0) ? fb_info.width : fb_info.height;
    struct sys_input_absinfo a = { .maximum = (int32_t)size - 1 };
    memcpy((void *)arg, &a, sizeof(a));
    return 0;
}

static int64_t input_dev_write(struct file *f, const void *buf, uint64_t len)
{
    return revoked(f) ? -EIO : input_inject(buf, len);
}

static const struct file_ops input_ops = { .read = input_dev_read, .write = input_dev_write, .close = input_dev_close,
                                           .poll = input_dev_poll, .ioctl = input_dev_ioctl };

// /dev/dsp: the first sound card (audio.h); writes wait for room unless O_NONBLOCK
static int64_t dsp_write(struct file *f, const void *buf, uint64_t len)
{
    return audio_write(audio_devices(), buf, len, f->flags & O_NONBLOCK);
}

static void dsp_close(struct file *f)
{
    (void)f;
    audio_flush(audio_devices()); // the end of the sound plays too
}

static const struct file_ops dsp_ops = { .read = null_read, .write = dsp_write, .close = dsp_close };

// ---- /dev/vda, /dev/vda1, ... (M59a): the disk's bytes, through the block cache. Root only ----

static struct block_dev *disk_of(struct file *f);

// buf is the user's: a page of it that isn't there yet may come from this very disk, so never copy to it while the
// block cache holds an entry
static int64_t disk_io(struct block_dev *d, uint64_t offset, void *buf, uint64_t len, bool write)
{
    uint64_t size = d->sectors * d->sector_size, done = 0;
    if (offset >= size)
        return write && len > 0 ? -ENOSPC : 0;
    if (len > size - offset)
        len = size - offset;
    if (write && !block_writable(d, offset, len))
        return -EBUSY;
    uint8_t *page = kmalloc(PAGE_SIZE);
    int err = 0;
    while (done < len && err == 0)
    {
        uint64_t n = PAGE_SIZE - (offset + done) % PAGE_SIZE;
        if (n > len - done)
            n = len - done;
        if (write)
            memcpy(page, (uint8_t *)buf + done, n);
        err = block_access(d, offset + done, page, n, write);
        if (err == 0 && !write)
            memcpy((uint8_t *)buf + done, page, n);
        if (err == 0)
            done += n;
    }
    kfree(page);
    return done > 0 ? (int64_t)done : err;
}

int64_t devfs_disk_io(struct file *f, uint64_t offset, void *buf, uint64_t len, bool write)
{
    return disk_io(disk_of(f), offset, buf, len, write);
}

static int64_t disk_read(struct file *f, void *buf, uint64_t len)
{
    int64_t n = disk_io(disk_of(f), f->offset, buf, len, false);
    f->offset += n > 0 ? (uint64_t)n : 0;
    return n;
}

static int64_t disk_write(struct file *f, const void *buf, uint64_t len)
{
    if ((f->flags & O_ACCMODE) == O_RDONLY)
        return -EBADF;
    int64_t n = disk_io(disk_of(f), f->offset, (void *)buf, len, true);
    f->offset += n > 0 ? (uint64_t)n : 0;
    return n;
}

static int64_t disk_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    struct block_dev *d = disk_of(f);
    if (request == SYS_BLKRRPART)
        return current_cred()->euid == 0 ? block_rescan(d) : -EPERM;
    if (request == SYS_CRYPT_OPEN || request == SYS_CRYPT_CLOSE)
    {
        uint8_t key[64];
        if (current_cred()->euid != 0)
            return -EPERM;
        if (request == SYS_CRYPT_CLOSE)
            return block_lock(d);
        if (copy_from_user(key, arg, sizeof(key)) < 0)
            return -EFAULT;
        int err = block_unlock(d, VCRYPT_HEADER_BYTES, key, NULL);
        crypto_wipe(key, sizeof(key));
        return err;
    }
    if (request == SYS_DISK_HEALTH)
    {
        struct sys_disk_health h;
        if (current_cred()->euid != 0)
            return -EPERM;
        if (d->health == NULL)
            return -ENOTTY;
        memset(&h, 0xFF, sizeof(h));
        h.model[0] = h.serial[0] = '\0';
        int err = d->health(d, &h);
        return err < 0 ? err : copy_to_user(arg, &h, sizeof(h));
    }
    if (request == SYS_MIRROR)
    {
        struct sys_mirror what;
        if (current_cred()->euid != 0)
            return -EPERM;
        return copy_from_user(&what, arg, sizeof(what)) < 0 ? -EFAULT : mirror_control(d, &what);
    }
    if (request == SYS_BLKDISCARD) // M59b
    {
        uint64_t r[2]; // bytes: from, how many
        uint32_t ss = d->sector_size;
        if (current_cred()->euid != 0)
            return -EPERM;
        if (copy_from_user(r, arg, sizeof(r)) < 0)
            return -EFAULT;
        if (r[0] % ss != 0 || r[1] % ss != 0 || r[1] > UINT64_MAX - r[0])
            return -EINVAL;
        if (!block_writable(d, r[0], r[1]))
            return -EBUSY;
        block_sync();
        return block_trim(d, r[0] / ss, r[1] / ss);
    }
    if (request == SYS_BLKFLSBUF)
    {
        block_sync();
        return 0;
    }
    uint64_t size = d->sectors * d->sector_size;
    uint32_t ss = d->sector_size;
    if (request != SYS_BLKGETSIZE64 && request != SYS_BLKSSZGET)
        return -ENOTTY;
    size_t n = request == SYS_BLKGETSIZE64 ? sizeof(size) : sizeof(ss);
    if (!user_writable(arg, n))
        return -EFAULT;
    memcpy((void *)arg, request == SYS_BLKGETSIZE64 ? (void *)&size : (void *)&ss, n);
    return 0;
}

static void disk_close(struct file *f)
{
    if ((f->flags & O_ACCMODE) != O_RDONLY)
        block_sync();
}

static const struct file_ops disk_ops = { .read = disk_read, .write = disk_write, .ioctl = disk_ioctl, .close = disk_close };

static const struct file_ops ptmx_ops; // a marker: /dev/ptmx makes a pty (pty.h)
static const struct file_ops tap_marker, kvm_marker, gpu_marker, fuse_marker;

static struct dev_node nodes[] = {
    { .name = "null", .ops = &null_ops, .mode = 0666 },
    { .name = "zero", .ops = &zero_ops, .mode = 0666 },
    { .name = "tty",  .ops = NULL, .mode = 0666 },          // the caller's controlling terminal
    { .name = "ptmx", .ops = &ptmx_ops, .mode = 0666 },     // a new pty's master
#ifdef KCOV
    { .name = "kcov", .ops = &kcov_ops, .mode = 0600 },     // the fuzzer's
#endif
    { .name = "tap", .ops = &tap_marker, .mode = 0666 },    // a network of its own behind NAT (net/tap.c)
    { .name = "fuse", .ops = &fuse_marker, .mode = 0666 },  // filesystems that programs implement (fuse.c)
    { .name = "kvm", .ops = &kvm_marker, .mode = 0666 },    // virtual machines (arch/x86_64/kvm.c)
    { .name = "gpu", .ops = &gpu_marker, .mode = 0666 },    // 3D for programs (drivers/gpu.h)
    { .name = "fb0",  .ops = &fb_ops, .mode = 0600, .seat = true },       // the screen: only its owner reads it
    { .name = "fbinfo", .ops = &fbinfo_ops, .mode = 0644 },
    { .name = "input", .ops = &input_ops, .mode = 0600, .seat = true },   // every key typed: no keyloggers
    { .name = "dsp", .ops = &dsp_ops, .mode = 0600 },       // the sound: the console's user's
    { .name = "fbmode", .ops = &fbmode_ops, .mode = 0600, .seat = true }, // the screen's resolution and pointer: its owner's
    { .name = "fbcursor", .ops = &fbcursor_ops, .mode = 0600, .seat = true },
    { .name = "urandom", .ops = &random_ops, .mode = 0666 },
    { .name = "random", .ops = &random_ops, .mode = 0666 },
    { .name = "kmsg", .ops = &kmsg_ops, .mode = 0600 },     // the kernel log (M37f); root only, as Linux with dmesg_restrict (M46a)
};
#define NODE_COUNT (sizeof(nodes) / sizeof(nodes[0]))

struct disk_node { struct dev_node dev; struct block_dev *disk; };
static const struct vnode_ops dev_ops;
static struct vnode dir, *shm_dir;

static struct block_dev *disk_of(struct file *f)
{
    return ((struct disk_node *)f->vnode)->disk;
}

// made at the first lookup and kept, as the block_dev is
static struct vnode *disk_vnode(struct block_dev *d)
{
    static struct mutex lock = MUTEX_INIT;
    static uint64_t next_ino = 1000;
    mutex_lock(&lock);
    if (d->node == NULL)
    {
        struct disk_node *n = kmalloc(sizeof(*n));
        *n = (struct disk_node){ .dev = { .name = d->name, .ops = &disk_ops, .mode = 0600 }, .disk = d };
        n->dev.vn = (struct vnode){ .type = VFS_DEV, .ops = &dev_ops, .mode = 0600, .dev = dir.dev, .ino = next_ino++, .nlink = 1 };
        d->node = n;
    }
    struct vnode *v = &((struct disk_node *)d->node)->dev.vn;
    v->size = d->sectors * d->sector_size;
    mutex_unlock(&lock);
    return v;
}

static struct vnode *devfs_lookup(struct vnode *dir, const char *name, size_t len)
{
    (void)dir;
    for (size_t i = 0; i < NODE_COUNT; i++)
        if (strlen(nodes[i].name) == len && memcmp(nodes[i].name, name, len) == 0)
            return &nodes[i].vn;
    if (len == 3 && memcmp(name, "pts", 3) == 0)
        return pty_dir();
    if (len == 3 && memcmp(name, "shm", 3) == 0) // Linux's shm_open puts its files here (M50c)
    {
        vfs_ref(shm_dir);
        return shm_dir;
    }
    char disk[16];
    if (len >= sizeof(disk))
        return NULL;
    memcpy(disk, name, len);
    disk[len] = '\0';
    struct block_dev *d = block_find(disk);
    return d != NULL ? disk_vnode(d) : NULL;
}

static int devfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    (void)dir;
    if (index == NODE_COUNT || index == NODE_COUNT + 1)
    {
        memcpy(out->name, index == NODE_COUNT ? "pts" : "shm", 4);
        out->type = VFS_DIR;
        return 0;
    }
    if (index > NODE_COUNT + 1)
    {
        uint64_t i = index - NODE_COUNT - 2;
        struct block_dev *d = block_devices();
        while (d != NULL && (d->sectors == 0 || i-- > 0))
            d = d->next;
        if (d == NULL)
            return -1;
        memcpy(out->name, d->name, strlen(d->name) + 1);
        out->type = VFS_DISK;
        return 0;
    }
    memcpy(out->name, nodes[index].name, strlen(nodes[index].name) + 1);
    out->type = VFS_DEV;
    return 0;
}

static const struct vnode_ops dir_ops = { .lookup = devfs_lookup, .readdir = devfs_readdir };
// chmod and chown change a device until the next boot
static int devfs_setattr(struct vnode *node, uint32_t mode, uint32_t uid, uint32_t gid)
{
    bool other = node->uid != uid;
    node->mode = mode;
    node->uid = uid;
    node->gid = gid;
    if (other && !pty_is_slave(node) && ((struct dev_node *)node)->seat)
    {
        __atomic_add_fetch(&((struct dev_node *)node)->owners, 1, __ATOMIC_RELEASE);
        poll_notify();
    }
    return 0;
}

// devices are opened with devfs_open, not read through the vfs
static const struct vnode_ops dev_ops = { .setattr = devfs_setattr };
static struct vnode dir = { // the /dev directory
    .type = VFS_DIR, .ops = &dir_ops, .mode = 0755, .ino = 1, .nlink = 2 };

struct vnode *devfs_init(void *fb, uint32_t width, uint32_t height, uint32_t pitch, uint32_t bpp)
{
    shm_dir = tmpfs_new(01777);
    uint32_t devno = vfs_new_dev();
    dir.dev = devno;
    fb_bytes = fb;
    fb_info = (typeof(fb_info)){ width, height, pitch, bpp };
    full_w = width;
    full_h = height;
    for (size_t i = 0; i < NODE_COUNT; i++)
        nodes[i].vn = (struct vnode){ .type = VFS_DEV, .ops = &dev_ops, .mode = nodes[i].mode, .dev = devno,
                                      .ino = i + 2, .nlink = 1, .size = nodes[i].ops == &fb_ops ? (uint64_t)pitch * height : 0 };
    pty_init(devno);
    return &dir;
}

struct file *devfs_open(struct vnode *dev, uint64_t flags, int64_t *err)
{
    if (pty_is_slave(dev))
        return pty_open_slave(dev, flags, err);
    struct dev_node *n = (struct dev_node *)dev;
    if (n->ops == NULL) // /dev/tty: the controlling terminal; the console without one
    {
        struct tty *t = process_ctty();
        struct file *f = t == NULL || t == &console_tty ? console_open() : pty_open_tty(t, flags, err);
        if (t != NULL)
            tty_put(t);
        return f;
    }
    if (n->ops == &ptmx_ops)
        return pty_open_master(err);
    if (n->ops == &tap_marker)
        return tap_open(err);
    if (n->ops == &fuse_marker)
    {
        struct file *f = fuse_open();
        f->flags = flags & (O_ACCMODE | O_NONBLOCK);
        return f;
    }
    if (n->ops == &kvm_marker)
        return kvm_open(err);
    if (n->ops == &gpu_marker)
        return gpu_open(err);
    if ((n->ops == &dsp_ops && audio_devices() == NULL) || (n->ops == &fb_ops && fb_bytes == NULL))
    {
        *err = -ENXIO; // no sound card, or no screen
        return NULL;
    }

    struct file *f = file_alloc(n->ops, n->ops == &disk_ops ? SYS_STAT_BLK : SYS_STAT_CHR);
    f->vnode = dev;
    if (n->seat)
        f->priv = (void *)(uintptr_t)n->owners;
    f->flags = flags & (O_ACCMODE | (n->ops == &disk_ops ? 0 : O_NONBLOCK)); // only /dev/dsp can block; /dev/input reads give 0 bytes when empty, not EAGAIN
    if (n->ops == &input_ops)
        input_open();
    if (n->ops == &fb_ops)
        console_pause(true);
    return f;
}

uint32_t devfs_stat_type(struct vnode *dev)
{
    if (!pty_is_slave(dev) && ((struct dev_node *)dev)->ops == &disk_ops)
        return SYS_STAT_BLK;
    return pty_is_slave(dev) || ((struct dev_node *)dev)->ops == NULL ? SYS_STAT_TTY : SYS_STAT_CHR;
}
