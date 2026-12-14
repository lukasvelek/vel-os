#pragma once
#include <stdint.h>
#include "fs/vfs.h"

// tmpfs (M45c): an empty filesystem in memory; its root directory gets permission bits mode
struct vnode *tmpfs_new(uint32_t mode);
