#pragma once
#include <stdint.h>
#include "fs/vfs.h"

// The page cache (M26c): whole pages of regular files, shared by every mapping of them (mmap,
// ld.so's libraries) for as long as the vnode lives. A page comes in on its first fault; read
// and write see what mappings changed, and change it too, so a file and its mappings agree. When
// memory runs out, pages nothing maps are dropped (pcache_evict) and read again when next needed.
// A MAP_SHARED mapping's dirty pages go back to the file when it is unmapped (uspace.c).

// The page index of v (offset index * PAGE_SIZE) with a reference for the caller (pmm_free
// it); read from the file the first time, zeros past its end. Negative errno on failure.
int64_t pcache_get(struct vnode *v, uint64_t index);
// For vfs_read: copies what the cache has of [off, off + len) over buf, which already holds the
// file's bytes (a mapping may have changed them since).
void pcache_overlay(struct vnode *v, uint64_t off, void *buf, uint64_t len);
// For vfs_write: puts the bytes just written into the cached pages they fall in.
void pcache_update(struct vnode *v, uint64_t off, const void *buf, uint64_t len);
// For vfs_truncate: drops pages past size and zeros the tail of the last.
void pcache_truncate(struct vnode *v, uint64_t size);
// The filesystem frees v: its pages go (mappings hold vnode references, so none maps them).
void pcache_free(struct vnode *v);
// Out of memory: drops the cached pages no mapping uses; -> how many
uint64_t pcache_evict(void);
// The path v was first mapped by, for backtraces and /proc/PID/maps: kept until v is freed.
// shortcut: a file renamed since shows its old path; names in the filesystem if that misleads someone
void pcache_set_path(struct vnode *v, const char *path);
const char *pcache_path(struct vnode *v); // NULL if it has none; valid while the caller holds v
uint64_t pcache_pages(void); // pages held by every file's cache, mapped or not
