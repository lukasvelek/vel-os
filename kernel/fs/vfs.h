#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define VFS_FILE 1
#define VFS_DIR  2
#define VFS_DEV  3 // a device in devfs; open it with devfs_open
#define VFS_DISK 6 // only as the type of an entry of /dev: a disk or partition (its vnode is a VFS_DEV)
#define VFS_LINK 4 // a symbolic link (M26c): lookups follow it to the path it holds
#define VFS_SOCK 5 // an AF_UNIX socket's name (M26e): bind makes it, connect finds it; it can't be opened

#define VFS_NAME_MAX 255
#define VFS_PATH_MAX 256 // with the NUL; what the syscalls copy in

// vfs_permitted's wants, as in a mode's rwx bits
#define VFS_R 4
#define VFS_W 2
#define VFS_X 1 // run a file; search (look up names in) a directory
// mode bits above rwxrwxrwx
#define VFS_SETUID 04000 // the program runs as the file's owner
#define VFS_SETGID 02000 // the program runs with the file's group
#define VFS_STICKY 01000 // in a directory: only a file's owner may remove it (/tmp)

// Linux programs (M50a) find their files here before the real /. A link in there with an absolute target means the tree's own
// file too, whoever follows it
#define LINUX_ROOT "/compat/linux"
bool vfs_linux_shared(const char *path); // but these are the system's, whatever the tree has: /proc, /dev, /tmp, /home, ...

struct vnode;

// M54c: what a process may not find (SYS_PATHS). The vnodes keep a reference, so none of their inode numbers is used again
#define PATHS_CLOSED 32
#define PATHS_OPEN   256 // the first nread of them can't be changed
struct pathrules { uint32_t nclosed, nread, nopen; struct vnode *closed[PATHS_CLOSED], *open[PATHS_OPEN]; };
struct pathrules *pathrules_copy(const struct pathrules *r); // NULL for NULL
void pathrules_free(struct pathrules *r);
bool vfs_changeable(const char *path); // false: the running process may only look at what is there (or not even that)
int pathrules_add(struct pathrules *r, struct vnode *v); // to open; takes a reference of its own. -ENOSPC

struct vfs_dirent {
    char name[VFS_NAME_MAX + 1];
    uint32_t type;
    uint64_t next; // the index to read next: index + 1 unless the filesystem says otherwise
};

// What a filesystem implements. A NULL entry means "not supported": a read-only filesystem
// leaves the write half NULL and the VFS returns -EROFS. Errors are -errno.
struct vfs_space { uint64_t block, blocks, free, files, files_free; }; // block: bytes

struct vfs_extent { uint64_t logical, physical, length; }; // bytes: where a piece of a file is on its disk

struct block_dev;
struct vnode_ops {
    // bytes read, 0 at or past the end
    int64_t (*read)(struct vnode *node, uint64_t offset, void *buf, uint64_t len);
    // bytes written; writing past the end grows the file (a gap reads as zeros)
    int64_t (*write)(struct vnode *node, uint64_t offset, const void *buf, uint64_t len);
    int (*truncate)(struct vnode *node, uint64_t size);
    // child called name[0..len) of dir, with a reference; NULL if there is none
    struct vnode *(*lookup)(struct vnode *dir, const char *name, size_t len);
    // fills out with the index-th entry of dir ("." and ".." are not listed); -1 past the last, other
    // negative numbers are errors
    int (*readdir)(struct vnode *dir, uint64_t index, struct vfs_dirent *out);
    // makes an empty file or directory (type) called name[0..len) in dir, with permission bits
    // mode and owner uid:gid (a filesystem without owners ignores them); *out gets it with a
    // reference. -EEXIST if the name is taken
    int (*create)(struct vnode *dir, const char *name, size_t len, uint32_t type, uint32_t mode,
                  uint32_t uid, uint32_t gid, struct vnode **out);
    // removes name[0..len) from dir: a file (-EISDIR for a directory), or with is_dir an
    // empty directory (-ENOTDIR, -ENOTEMPTY). An open file lives on until its last put
    int (*unlink)(struct vnode *dir, const char *name, size_t len, bool is_dir);
    // drops a reference from lookup or create; NULL: the vnodes live forever (devfs)
    void (*put)(struct vnode *node);
    // on a mounted root at shutdown: marks the filesystem clean; it is read-only afterwards
    void (*unmount)(struct vnode *root);
    // M59a: unmounts and frees the filesystem unless something in it is in use (false). NULL: it can't go away
    bool (*release)(struct vnode *root);
    // chmod and chown: sets the vnode's mode (07777 bits), uid and gid and stores them.
    // NULL: they can't change (-EPERM)
    int (*setattr)(struct vnode *node, uint32_t mode, uint32_t uid, uint32_t gid);
    // utimensat (M37f): sets and stores the access and modification times (seconds). NULL: kept in memory only
    int (*settimes)(struct vnode *node, int64_t atime, int64_t mtime);
    // moves name[0..len) of dir to new_name[0..new_len) of new_dir, on the same filesystem,
    // replacing what is there (the VFS checked that types match and a directory is not moved
    // into itself). NULL: -EPERM
    int (*rename)(struct vnode *dir, const char *name, size_t len,
                  struct vnode *new_dir, const char *new_name, size_t new_len);
    // links (M26c). NULL: the filesystem has none (-EPERM).
    // a hard link: name[0..len) in dir becomes another name of node (a file, never a directory)
    int (*link)(struct vnode *dir, const char *name, size_t len, struct vnode *node);
    // a symbolic link called name[0..len) in dir holding target[0..target_len), owned by uid:gid
    int (*symlink)(struct vnode *dir, const char *name, size_t len, const char *target, size_t target_len,
                   uint32_t uid, uint32_t gid);
    // the target of the link node into buf (no NUL): its length, at most size
    int64_t (*readlink)(struct vnode *node, char *buf, uint64_t size);
    // statfs (M50b): the size of the filesystem node is on. NULL: it has none (devfs, /proc)
    void (*space)(struct vnode *node, struct vfs_space *out);
    // extended attributes (M54b), names with their namespace ("user.x"). get and list: the length, copied to buf if size is
    // enough (-ERANGE) and not 0; list gives names, each with its NUL. set: value buf (flags XATTR_CREATE 1, XATTR_REPLACE 2),
    // remove (buf NULL). -ENODATA: there is none, -ENOSPC. NULL: the filesystem has none (-EOPNOTSUPP)
    int64_t (*getxattr)(struct vnode *node, const char *name, void *buf, uint64_t size); // name NULL: list
    int64_t (*setxattr)(struct vnode *node, const char *name, const void *buf, uint64_t size, uint32_t flags);
    // a swap file (M65): *dev and the sector there of each of the file's first count pages, which nobody may write to or
    // free until it is called with dev NULL. -EINVAL: a hole, or a page in pieces. NULL: no swap files here
    int64_t (*swap_file)(struct vnode *node, struct block_dev **dev, uint64_t *sectors, uint64_t count);
    // M59b: tells the disk which blocks of [start, start + len) of node's filesystem are free, in runs of at least min bytes: how many bytes
    int64_t (*trim)(struct vnode *node, uint64_t start, uint64_t len, uint64_t min);
    // M59b: the first run of the file's blocks at or after byte at, holes skipped: 1, 0 past the last, -errno. A long run may come in pieces
    int (*extent)(struct vnode *node, uint64_t at, struct vfs_extent *out);
    // the vnode that holds node's bytes now, valid as long as node (overlay.c): the page cache keeps them once for every
    // tree that shows the file. NULL: node itself
    struct vnode *(*real)(struct vnode *node);
};

struct vnode {
    uint32_t type;
    uint64_t size;  // bytes; kept up to date by the filesystem
    uint32_t refs;  // for the filesystem's put (atomic)
    uint32_t mode;  // permission bits: VFS_SETUID etc. and rwxrwxrwx (07777)
    uint32_t uid, gid; // owner; kept up to date by the filesystem
    // for stat, kept up to date by the filesystem: (dev, ino) names the file, dev the filesystem
    // (vfs_new_dev); times are seconds since 1970 (0 if the filesystem has none)
    uint32_t dev, nlink;
    uint64_t ino;
    int64_t atime, mtime, ctime;
    uint32_t seals;        // memfd (M50c): what may not be done to it any more, tmpfs_seal
    uint32_t writers;      // shared mappings that can write to it (atomic)
    const struct vnode_ops *ops;
    struct pcache *cache;  // its pages that are mapped (fs/pcache.c); NULL until the first. The filesystem calls pcache_free when it frees the vnode
};

uint32_t vfs_new_dev(void); // a dev number for a filesystem being mounted

// Boot only, before other cpus look up paths. The mounted roots keep a reference forever.
// source and type are what /proc/mounts shows (a block device's name, "ext2"); kept, not copied
void vfs_mount_root(struct vnode *root, const char *source, const char *type);
void vfs_mount(const char *path, struct vnode *root, const char *source, const char *type); // path must be a directory
size_t vfs_format_mounts(char *buf, size_t size); // /proc/mounts' lines into buf; the length they need
// while running (M59a): the filesystem on the block device source ("/dev/vdb1") on the directory path, and off again.
// 0, or -EBUSY (mounted, files open), -ENODEV, -EINVAL (no filesystem we know; nothing mounted there), ...
int vfs_mount_dev(const char *source, const char *path);
int vfs_umount(const char *path);
int vfs_bind(const char *source, const char *path); // path shows source (M60a); both directories, or neither
int vfs_mount_fuse(struct vnode *fs, const char *path, const char *type); // fuse.c's; type is kept, not copied
bool vfs_mount_mine(const char *path); // the current user mounted a FUSE filesystem there
int vfs_overlay(char *layers, const char *path, bool rdonly); // "top:...:base", cut up here (fs/overlay.h)
void vfs_unmount_all(void); // shutdown: every mounted filesystem, then the root

// Makes path absolute (cwd in front of a relative one) and canonical in out: "." and ".."
// resolved by name, no repeated or trailing slashes. shortcut: ".." after a symlink goes back
// past the link's name, not to the target's parent (Linux's "logical" path, as cd does in a shell)
// 0, -ENOENT for "", -ENAMETOOLONG.
int vfs_abspath(const char *cwd, const char *path, char out[VFS_PATH_MAX]);

// Absolute paths ("/bin/hello"). Every vnode returned has a reference: vfs_put it when done.
// Permissions are checked for the current process (current_cred); the kernel may do anything.
struct vnode *vfs_lookup(const char *path); // NULL if it does not exist or a directory on the way can't be searched
struct vnode *vfs_lookup_link(const char *path); // the same, but a symlink at the end is returned itself (lstat)
int vfs_link(const char *old_path, const char *new_path); // a hard link: new_path names old_path's file too
int vfs_symlink(const char *target, const char *path); // path becomes a symlink holding target
int64_t vfs_readlink(const char *path, char *buf, uint64_t size); // length, or -EINVAL if not a link
void vfs_ref(struct vnode *node);
void vfs_put(struct vnode *node);
// may the current process do want (VFS_R | VFS_W | VFS_X) to node?
bool vfs_permitted(struct vnode *node, uint32_t want);
// the same for user uid in group gid (access() checks with the real ids)
bool vfs_permitted_as(struct vnode *node, uint32_t want, uint32_t uid, uint32_t gid);
int vfs_rename(const char *old_path, const char *new_path); // both canonical (vfs_abspath)
// mode: the new node's permission bits (the caller applied the umask); out may be NULL
int vfs_create(const char *path, uint32_t type, uint32_t mode, struct vnode **out);
int vfs_unlink(const char *path, bool dir); // dir: rmdir, otherwise unlink
int vfs_chmod(const char *path, uint32_t mode); // the owner or root
// with the caller's permissions: user. attributes as the file's contents are, trusted. and security. only root's to set.
// For the ops' name, buf, size and flags, kernel memory; path only for inotify, or NULL
int64_t vfs_getxattr(struct vnode *v, const char *name, void *buf, uint64_t size);
int64_t vfs_setxattr(struct vnode *v, const char *path, const char *name, const void *buf, uint64_t size, uint32_t flags);
#define XATTR_NAME_MAX 255
#define XATTR_SIZE_MAX 65536
int vfs_chown(const char *path, uint32_t uid, uint32_t gid); // UINT32_MAX keeps that id; who is not root: only their file's group, to one of theirs
int vfs_utimens(const char *path, int64_t atime, int64_t mtime); // owner or root; SYS_UTIME_NOW, SYS_UTIME_OMIT (M37f)

int64_t vfs_read(struct vnode *node, uint64_t offset, void *buf, uint64_t len);
int64_t vfs_write(struct vnode *node, uint64_t offset, const void *buf, uint64_t len);
// at the file's end, wherever other writers move it meanwhile; *at: where that was
int64_t vfs_append(struct vnode *node, const void *buf, uint64_t len, uint64_t *at);
int vfs_truncate(struct vnode *node, uint64_t size);
int vfs_readdir(struct vnode *dir, uint64_t index, struct vfs_dirent *out);
