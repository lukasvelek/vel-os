#include "core/kprintf.h"
#include "drivers/efi.h"
#include "drivers/rtc.h"

// shortcut: the firmware's clock is taken as UTC, and there is none without UEFI
uint64_t rtc_read_seconds(void)
{
    uint64_t s = efi_seconds();
    kprintf("rtc: %lu seconds since 1970\n", s);
    return s;
}
