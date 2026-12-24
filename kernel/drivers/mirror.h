#pragma once
#include <stddef.h>
#include <stdint.h>
#include "drivers/block.h"

// M51c: RAID 1. Two partitions or disks hold the same data and are one disk, /dev/md0: it goes on with one of them when the
// other fails, and copies everything to a new one while it is in use.

void mirror_scan(void); // starts the mirrors whose members are there and not in use: at boot, once every disk is known
struct block_dev *mirror_of(struct block_dev *member); // the running mirror it belongs to, or NULL
int64_t mirror_control(struct block_dev *d, const struct sys_mirror *what); // SYS_MIRROR
void mirror_settle(void); // power off: notes that the members are equal, or the next start would compare them by copying
size_t mirror_format(char *buf, size_t size); // /proc/mirrors
