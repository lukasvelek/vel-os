#pragma once
#include "core/syscall.h"
#include "fs/file.h"

// /dev/kvm is x86's only (AMD-V)
static inline struct file *kvm_open(int64_t *err) { *err = -ENODEV; return NULL; }
static inline const uint64_t *kvm_run_pages(struct file *f, uint64_t *npages) { (void)f, (void)npages; return NULL; }
