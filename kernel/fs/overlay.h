#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fs/vfs.h"

// Directories laid over each other (M60a): a tree that shows upper's files and, where it has none of that name, lower's.
// Changes go to upper only: a file of lower is copied up before the first. As in OCI images, a file .wh.NAME in upper hides
// lower's NAME, and .wh..wh..opq in a directory everything lower has there. Takes over both references; both are directories.
// Several layers are overlays over overlays. rdonly: nothing can change, upper neither
struct vnode *overlay_new(struct vnode *upper, struct vnode *lower, bool rdonly);
