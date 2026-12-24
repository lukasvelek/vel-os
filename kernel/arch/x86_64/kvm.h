#pragma once
#include "fs/file.h"

// /dev/kvm (M52b): virtual machines with the cpu's help, through the part of Linux's KVM interface QEMU needs with the interrupt
// controllers in user space. AMD-V only.
struct file *kvm_open(int64_t *err); // -ENODEV without AMD-V
const uint64_t *kvm_run_pages(struct file *f, uint64_t *npages); // what mmap of a vcpu's descriptor maps; NULL: f is no vcpu
