#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fs/vfs.h"
#include "fs/file.h"

// Pseudo-terminals (M26d). Opening /dev/ptmx makes a pair: the master is that file, the slave
// is /dev/pts/N, a terminal (tty.h) whose typing is what the master writes and whose output (with
// echo) is what the master reads. The slave opens once unlockpt has unlocked it.

void pty_init(uint32_t devno);                      // devfs's device number, for stat
struct vnode *pty_dir(void);                        // /dev/pts
struct file *pty_open_master(int64_t *err);         // NULL and -errno in *err if none is free
bool pty_is_slave(struct vnode *v);
struct file *pty_open_slave(struct vnode *v, uint64_t flags, int64_t *err);
struct tty;
struct file *pty_open_tty(struct tty *t, uint64_t flags, int64_t *err); // a pty's slave by its tty (/dev/tty)
