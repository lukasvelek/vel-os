#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void kprintf(const char *fmt, ...);
void vkprintf(const char *fmt, va_list args);
// M37f: up to len bytes of the kernel log from *off, a position in everything printed (one before the oldest kept, the
// last 64 KiB, reads from that); *off moves past what was copied
size_t klog_copy(char *out, uint64_t *off, size_t len);
// A panic's call trace with function names, from the kernel's own ELF file (symbols.c)
void symbols_init(const void *elf, uint64_t size, uint64_t slide);
void symbols_print(uint64_t addr);        // one line: the address and the function it is in
const char *symbols_name(uint64_t addr, uint64_t *offset); // the function addr is in and the offset; NULL if none
void symbols_backtrace(uint64_t rbp);     // the frames above frame pointer rbp
// kprintf's formats into buf (always NUL-terminated); the length the whole text has, as snprintf
size_t ksnprintf(char *buf, size_t size, const char *fmt, ...);
__attribute__((noreturn)) void panic(const char *fmt, ...);

// isa-debug-exit: QEMU exits with status 1 (pass) or 3 (fail). Only present under make test.
__attribute__((noreturn)) void qemu_exit(bool pass);
extern bool panic_exits_qemu; // set under make test: panic() then calls qemu_exit(false)
extern int panic_reboot_secs; // `panic=N` on the command line (M36d): panic() restarts the machine after N seconds

extern uint64_t __stack_chk_guard; // the stack canary (-fstack-protector), set once in kmain

#define kassert(cond) \
    do { if (!(cond)) panic("assertion failed: %s (%s:%d)", #cond, __FILE__, __LINE__); } while (0)