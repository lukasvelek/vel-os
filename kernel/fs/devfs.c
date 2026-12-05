#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "fs/devfs.h"
#include "core/syscall.h"
#include "lib/string.h"
#include "drivers/input.h"
#include "drivers/console.h"
#include "drivers/audio.h"
#include "drivers/pty.h"
#include "drivers/tty.h"
#include "core/process.h"
#include "mm/uspace.h"

struct dev_node {
    struct vnode vn;    // first, so a vnode * is a dev_node *
    const char *name;
    const struct file_ops *ops; // NULL: the console
    uint32_t mode;              // at boot; login gives the screen and input devices to its user
};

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
    len = fb_span(f, len);
    memcpy(buf, fb_bytes + f->offset, len);
    f->offset += len;
    return len;
}

static struct { uint32_t width, height, pitch, bpp; } fb_info; // /dev/fbinfo, for programs that draw on fb0

static int64_t fb_write(struct file *f, const void *buf, uint64_t len)
{
    uint64_t n = fb_span(f, len);
    if (n == 0 && len > 0)
        return -ENOSPC;
    memcpy(fb_bytes + f->offset, buf, n);
    screen_changed(f->offset / fb_info.pitch, (f->offset + n - 1) / fb_info.pitch + 1);
    f->offset += n;
    return n;
}

// while fb0 is open, its owner has the screen: the kernel console stops drawing on it
static void fb_close(struct file *f)
{
    (void)f;
    console_pause(false);
}

static const struct file_ops null_ops = { .read = null_read, .write = sink_write };
static const struct file_ops zero_ops = { .read = zero_read, .write = sink_write };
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
    (void)f;
    return input_read(buf, len);
}

static void input_dev_close(struct file *f)
{
    (void)f;
    input_close();
}

static const struct file_ops fbinfo_ops = { .read = fbinfo_read, .write = sink_write };
static int16_t input_dev_poll(struct file *f, int16_t events)
{
    (void)f;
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

static const struct file_ops input_ops = { .read = input_dev_read, .write = sink_write, .close = input_dev_close,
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

static const struct file_ops ptmx_ops; // a marker: /dev/ptmx makes a pty (pty.h)

static struct dev_node nodes[] = {
    { .name = "null", .ops = &null_ops, .mode = 0666 },
    { .name = "zero", .ops = &zero_ops, .mode = 0666 },
    { .name = "tty",  .ops = NULL, .mode = 0666 },          // the caller's controlling terminal
    { .name = "ptmx", .ops = &ptmx_ops, .mode = 0666 },     // a new pty's master
    { .name = "fb0",  .ops = &fb_ops, .mode = 0600 },       // the screen: only its owner reads it
    { .name = "fbinfo", .ops = &fbinfo_ops, .mode = 0644 },
    { .name = "input", .ops = &input_ops, .mode = 0600 },   // every key typed: no keyloggers
    { .name = "dsp", .ops = &dsp_ops, .mode = 0600 },       // the sound: the console's user's
};
#define NODE_COUNT (sizeof(nodes) / sizeof(nodes[0]))

static struct vnode *devfs_lookup(struct vnode *dir, const char *name, size_t len)
{
    (void)dir;
    for (size_t i = 0; i < NODE_COUNT; i++)
        if (strlen(nodes[i].name) == len && memcmp(nodes[i].name, name, len) == 0)
            return &nodes[i].vn;
    if (len == 3 && memcmp(name, "pts", 3) == 0)
        return pty_dir();
    return NULL;
}

static int devfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out)
{
    (void)dir;
    if (index == NODE_COUNT)
    {
        memcpy(out->name, "pts", 4);
        out->type = VFS_DIR;
        return 0;
    }
    if (index > NODE_COUNT)
        return -1;
    memcpy(out->name, nodes[index].name, strlen(nodes[index].name) + 1);
    out->type = VFS_DEV;
    return 0;
}

static const struct vnode_ops dir_ops = { .lookup = devfs_lookup, .readdir = devfs_readdir };
// chmod and chown change a device until the next boot
static int devfs_setattr(struct vnode *node, uint32_t mode, uint32_t uid, uint32_t gid)
{
    node->mode = mode;
    node->uid = uid;
    node->gid = gid;
    return 0;
}

// devices are opened with devfs_open, not read through the vfs
static const struct vnode_ops dev_ops = { .setattr = devfs_setattr };
static struct vnode dir = { .type = VFS_DIR, .ops = &dir_ops, .mode = 0755, .ino = 1, .nlink = 2 };

struct vnode *devfs_init(void *fb, uint32_t width, uint32_t height, uint32_t pitch, uint32_t bpp)
{
    uint32_t devno = vfs_new_dev();
    dir.dev = devno;
    fb_bytes = fb;
    fb_info = (typeof(fb_info)){ width, height, pitch, bpp };
    for (size_t i = 0; i < NODE_COUNT; i++)
        nodes[i].vn = (struct vnode){ .type = VFS_DEV, .ops = &dev_ops, .mode = nodes[i].mode, .dev = devno,
                                      .ino = i + 2, .nlink = 1 };
    nodes[4].vn.size = (uint64_t)pitch * height; // fb0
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
    if (n->ops == &dsp_ops && audio_devices() == NULL)
    {
        *err = -ENXIO; // no sound card
        return NULL;
    }

    struct file *f = file_alloc(n->ops, SYS_STAT_CHR);
    f->vnode = dev;
    f->flags = flags & O_NONBLOCK; // shortcut: only /dev/dsp looks at it
    if (n->ops == &input_ops)
        input_open();
    if (n->ops == &fb_ops)
        console_pause(true);
    return f;
}

uint32_t devfs_stat_type(struct vnode *dev)
{
    return pty_is_slave(dev) || ((struct dev_node *)dev)->ops == NULL ? SYS_STAT_TTY : SYS_STAT_CHR;
}
