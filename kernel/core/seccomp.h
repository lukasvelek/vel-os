#pragma once
#include <stdbool.h>
#include <stdint.h>

// Linux's system call filters (seccomp): small programs in classic BPF that look at a call and say what becomes of it. Only
// the language is here; syscall.c keeps the filters with those of M38a and acts on what they say.

struct bpf_insn { uint16_t code; uint8_t jt, jf; uint32_t k; }; // Linux's struct sock_filter

struct seccomp_data { // what a filter may look at
    int32_t nr;
    uint32_t arch;
    uint64_t ip, args[6];
};

#define BPF_MAX 4096                       // instructions in one filter
#define AUDIT_ARCH_X86_64 0xC000003Eu
#define AUDIT_ARCH_I386   0x40000003u

// what a filter answers: one of these, with 16 bits of data below
#define SECCOMP_KILL_PROCESS 0x80000000u
#define SECCOMP_KILL_THREAD  0x00000000u
#define SECCOMP_TRAP         0x00030000u
#define SECCOMP_ERRNO        0x00050000u
#define SECCOMP_USER_NOTIF   0x7FC00000u
#define SECCOMP_TRACE        0x7FF00000u
#define SECCOMP_LOG          0x7FFC0000u
#define SECCOMP_ALLOW        0x7FFF0000u
#define SECCOMP_ACTION       0xFFFF0000u

bool bpf_valid(const struct bpf_insn *p, uint32_t n);
uint32_t bpf_run(const struct bpf_insn *p, const struct seccomp_data *d); // p: one bpf_valid said yes to
