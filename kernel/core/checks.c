// What the compiler's checks call when they fire (M26a): the stack protector (-fstack-protector)
// and UBSan (-fsanitize=undefined). Each is a kernel bug, so each panics.
#include <stdint.h>
#include "core/kprintf.h"
#include "core/sched.h"

uint64_t __stack_chk_guard = 0x595e9fbd94fda700; // until kmain sets a random one

__attribute__((noreturn)) void __stack_chk_fail(void)
{
    panic("stack smashing detected in thread %s, in the function returning to %p",
          thread_current_name(), __builtin_return_address(0));
}

// UBSan's handlers get a description of the check whose first member is where it is in the source
struct ubsan_loc {
    const char *file;
    uint32_t line, column;
};

struct ubsan_type_mismatch {
    struct ubsan_loc loc;
    const void *type;
    uint8_t log_alignment;
    uint8_t kind;
};

__attribute__((noreturn)) static void ubsan_report(const struct ubsan_loc *loc, const char *what)
{
    panic("ubsan: %s at %s:%u:%u", what, loc->file, loc->line, loc->column);
}

void __ubsan_handle_type_mismatch_v1(const struct ubsan_type_mismatch *d, uintptr_t ptr)
{
    if (ptr == 0)
        ubsan_report(&d->loc, "null pointer use");
    if (ptr & ((1ULL << d->log_alignment) - 1))
        panic("ubsan: misaligned access to %p (needs %u-byte alignment) at %s:%u:%u", (void *)ptr,
              1u << d->log_alignment, d->loc.file, d->loc.line, d->loc.column);
    ubsan_report(&d->loc, "access past the end of an object");
}

// the rest only say what went wrong; the values they also get are ignored
#define UBSAN(name, what) \
    void __ubsan_handle_##name(const struct ubsan_loc *loc) { ubsan_report(loc, what); }

UBSAN(add_overflow, "signed addition overflow")
UBSAN(sub_overflow, "signed subtraction overflow")
UBSAN(mul_overflow, "signed multiplication overflow")
UBSAN(negate_overflow, "signed negation overflow")
UBSAN(divrem_overflow, "division by zero or overflow")
UBSAN(shift_out_of_bounds, "shift out of bounds")
UBSAN(out_of_bounds, "array index out of bounds")
UBSAN(load_invalid_value, "load of an invalid bool or enum value")
UBSAN(builtin_unreachable, "__builtin_unreachable() reached")
UBSAN(vla_bound_not_positive, "variable-length array bound not positive")
UBSAN(nonnull_arg, "NULL passed as a nonnull argument")
UBSAN(nonnull_return_v1, "NULL returned from a returns_nonnull function")
UBSAN(pointer_overflow, "pointer arithmetic overflow")
UBSAN(invalid_builtin, "invalid argument to a builtin (ctz or clz of 0)")
UBSAN(alignment_assumption, "pointer not aligned as __builtin_assume_aligned says")
UBSAN(function_type_mismatch, "call through a function pointer of the wrong type")
