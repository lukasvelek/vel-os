#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "core/spinlock.h"
#include "core/sched.h"

// Block devices (disks and their GPT partitions) and the block cache.

struct block_dev {
    char name[16];          // "vda", "sda", "nvme0n1"; partitions add a number: "vda1", "nvme0n1p1"
    uint8_t guid[16];       // GPT: the disk GUID, or the partition's unique GUID (as stored on disk)
    uint32_t sector_size;   // from the device (512 on qemu); at most PAGE_SIZE
    uint64_t sectors;
    // raw driver ops (NULL on partitions): kernel buffer, count * sector_size <= PAGE_SIZE,
    // may sleep, 0 or -EIO
    int (*read)(struct block_dev *d, uint64_t lba, uint32_t count, void *buf);
    int (*write)(struct block_dev *d, uint64_t lba, uint32_t count, const void *buf);
    void *priv;             // the driver's
    struct block_dev *parent;   // partitions: parent disk, and where they start in it
    uint64_t start;
    struct block_dev *next;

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
void block_sync(void); // every write so far is on its disk when this returns (unmount, fsync)
// M36g: sectors [first, first + count) of disk are encrypted on the medium (AES-256-XTS, the sector number from first as tweak): the
// cache holds them in plain text, decrypting as the driver reads and encrypting as it writes. One range.
void block_crypt_range(struct block_dev *disk, uint64_t first, uint64_t count, const uint8_t key[64]);
// Any byte range at off bytes into d, through the cache: whole sectors go straight to buf,
// parts of sectors are read (and for a write patched and written back). 0, -EINVAL or -EIO
int block_access(struct block_dev *d, uint64_t off, void *buf, uint64_t len, bool write);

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
