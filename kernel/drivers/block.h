#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "core/spinlock.h"
#include "core/sched.h"
#include "core/syscall.h"

// Block devices (disks and their GPT partitions) and the block cache.

#define BLOCK_WRITE_MAX (56 * 1024) // the longest write command of any driver: what a virtio queue of 16 entries describes

struct block_dev {
    char name[16];          // "vda", "sda", "nvme0n1"; partitions add a number: "vda1", "nvme0n1p1"
    uint8_t guid[16];       // GPT: the disk GUID, or the partition's unique GUID (as stored on disk)
    char label[37];         // a partition's name in the GPT; what is not ASCII is a ?
    uint32_t sector_size;   // from the device (512 on qemu); at most PAGE_SIZE
    uint64_t sectors;
    // raw driver ops (NULL on partitions): kernel buffer, count * sector_size <= PAGE_SIZE,
    // may sleep, 0 or -EIO
    int (*read)(struct block_dev *d, uint64_t lba, uint32_t count, void *buf);
    int (*write)(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf); // up to max_write bytes
    int (*flush)(struct block_dev *d); // what was written is on the medium, not in the disk's own cache, when it returns; NULL: it always is
    int (*trim)(struct block_dev *d, uint64_t lba, uint32_t count); // M59b: nobody needs what is in these sectors; at most max_trim. NULL: the disk has no use for that
    uint32_t max_trim;
    bool unflushed;         // written to since the last flush
    int (*health)(struct block_dev *d, struct sys_disk_health *h); // NULL: the driver can't ask. h starts as all "doesn't say"
    uint32_t max_write;     // 0: PAGE_SIZE; at most BLOCK_WRITE_MAX
    void *priv;             // the driver's
    struct block_dev *parent;   // partitions: parent disk, and where they start in it
    uint64_t start;
    struct block_dev *next;
    bool mounted;               // a filesystem is on it: nothing else may write there
    struct block_dev *plain;    // an encrypted partition that is unlocked: its plain text (M36g)
    struct block_dev *sealed;   // on that one: the partition
    void *node;                 // its /dev entry (devfs.c)

    // for drivers, see block_begin. Start a block_dev as (struct block_dev){ .lock = SPINLOCK_INIT, ... }
    spinlock_t lock;
    struct waitq wq;
    bool busy;              // a command is in flight (guarded by lock)
    bool done;              // set by the IRQ handler (guarded by lock)
};

void block_register(struct block_dev *d); // adds it, reads its GPT and registers each partition
struct block_dev *block_devices(void);    // the first one; follow ->next
struct block_dev *block_find(const char *name);
// through the cache; lba is relative to d (partition or disk). 0, -EINVAL (out of range) or -EIO
int block_read(struct block_dev *d, uint64_t lba, uint32_t count, void *buf);
int block_write(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf); // writeback: on the disk within a second
// M59a: reads the disk's partition table again after it was changed. Partitions keep their block_dev; one that is gone has
// 0 sectors. -EBUSY if a mounted one would move, shrink or go; -EINVAL for a partition
int block_rescan(struct block_dev *disk);
void block_set_mounted(struct block_dev *d, bool mounted);
bool block_mounted(struct block_dev *d);
// may bytes [off, off + len) of d be written directly (/dev/NAME)? No, if a mounted filesystem is there
bool block_writable(struct block_dev *d, uint64_t off, uint64_t len);
struct block_dev *ramdisk_new(void *data, uint64_t bytes); // "ram0" (the live system's root, a module of the boot loader)
void block_sync(void); // every write so far is on its disk when this returns (unmount, fsync)
// Straight to or from the driver, past the cache, for the one owner of d (swap): a kernel buffer, at most PAGE_SIZE to
// read and the disk's max_write to write. 0, -EINVAL or -EIO
int block_direct(struct block_dev *d, uint64_t lba, uint32_t count, void *buf, bool write);
// M59b: tells the disk that these sectors hold nothing any more. Whoever owns them makes sure nobody writes there meanwhile, and
// that nothing unwritten of them is in the cache (block_sync). -EOPNOTSUPP: the disk doesn't want to know
int block_trim(struct block_dev *d, uint64_t lba, uint64_t count);
void block_forget(struct block_dev *d); // writes out what the cache has of d and drops it; before something else owns it
uint32_t block_crc32(const uint8_t *p, size_t n); // the GPT's
// M36g: sectors [first, first + count) of disk are encrypted on the medium (AES-256-XTS, the sector number from first as tweak): the
// cache holds them in plain text, decrypting as the driver reads and encrypting as it writes. key NULL: no longer.
// false: too many ranges, or none there
bool block_crypt_range(struct block_dev *disk, uint64_t first, uint64_t count, const uint8_t key[64]);
// a partition whose data after header_bytes is encrypted with key: *plain is a device for the plain text, with a "c" after
// its name. -EBUSY if it is mounted or unlocked already
int block_unlock(struct block_dev *part, uint32_t header_bytes, const uint8_t key[64], struct block_dev **plain);
int block_lock(struct block_dev *part); // -EBUSY while the plain text is mounted
// Any byte range at off bytes into d, through the cache: whole sectors go straight to buf,
// parts of sectors are read (and for a write patched and written back). 0, -EINVAL or -EIO
int block_access(struct block_dev *d, uint64_t off, void *buf, uint64_t len, bool write);

void block_text(char *out, const uint8_t *in, uint32_t n, uint32_t swap); // a disk's fixed-width text without its padding; swap 1: ATA's byte order

// One command at a time per disk. A driver op does:
//   block_begin(d);                          // sleeps until the device is free
//   flags = spin_lock_irqsave(&d->lock); d->done = false; <issue>; spin_unlock_irqrestore(...);
//   block_wait(d);                           // sleeps until the IRQ handler, holding d->lock,
//                                            // sets d->done and calls wake_all(&d->wq)
//   <check status, copy data out>
//   block_end(d);                            // frees the device for the next command
void block_begin(struct block_dev *d);
void block_wait(struct block_dev *d);
void block_end(struct block_dev *d);
