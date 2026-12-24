#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "drivers/rtc.h"
#include "drivers/timer.h"

static uint64_t boot_realtime_ns; // the wall clock when timer_ns() was 0

// days since 1970-01-01 of a date in the proleptic Gregorian calendar (Howard Hinnant's algorithm)
int64_t rtc_days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

void rtc_init(void)
{
    uint64_t secs = rtc_read_seconds();
    __atomic_store_n(&boot_realtime_ns, secs * 1000000000ULL - timer_ns(), __ATOMIC_RELAXED);
}

uint64_t rtc_realtime_ns(void)
{
    return __atomic_load_n(&boot_realtime_ns, __ATOMIC_RELAXED) + timer_ns();
}

void rtc_set_realtime_ns(uint64_t ns)
{
    // shortcut: the CMOS clock itself isn't written, so the next boot starts from its old time
    // again; write it back when machines without network time need it
    __atomic_store_n(&boot_realtime_ns, ns - timer_ns(), __ATOMIC_RELAXED);
}
