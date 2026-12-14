// no extended attributes on VEL OS (yet: DESIGN.md, M54b); every call fails with ENOTSUP
#pragma once
#include <errno.h>
#include <sys/types.h>
#define XATTR_CREATE 1
#define XATTR_REPLACE 2
#define TOYBOX_NOXATTR { errno = ENOTSUP; return -1; }
static inline ssize_t getxattr(const char *p, const char *n, void *v, size_t s) { (void)p, (void)n, (void)v, (void)s; TOYBOX_NOXATTR }
static inline ssize_t lgetxattr(const char *p, const char *n, void *v, size_t s) { (void)p, (void)n, (void)v, (void)s; TOYBOX_NOXATTR }
static inline ssize_t fgetxattr(int f, const char *n, void *v, size_t s) { (void)f, (void)n, (void)v, (void)s; TOYBOX_NOXATTR }
static inline ssize_t listxattr(const char *p, char *l, size_t s) { (void)p, (void)l, (void)s; TOYBOX_NOXATTR }
static inline ssize_t llistxattr(const char *p, char *l, size_t s) { (void)p, (void)l, (void)s; TOYBOX_NOXATTR }
static inline ssize_t flistxattr(int f, char *l, size_t s) { (void)f, (void)l, (void)s; TOYBOX_NOXATTR }
static inline int setxattr(const char *p, const char *n, const void *v, size_t s, int fl) { (void)p, (void)n, (void)v, (void)s, (void)fl; TOYBOX_NOXATTR }
static inline int lsetxattr(const char *p, const char *n, const void *v, size_t s, int fl) { (void)p, (void)n, (void)v, (void)s, (void)fl; TOYBOX_NOXATTR }
static inline int fsetxattr(int f, const char *n, const void *v, size_t s, int fl) { (void)f, (void)n, (void)v, (void)s, (void)fl; TOYBOX_NOXATTR }
