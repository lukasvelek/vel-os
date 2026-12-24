#pragma once
#include <stdint.h>

// The CMOS real-time clock, read once at boot; after that the wall clock runs on timer_ns().

void rtc_init(void);            // after timer_init and acpi_init (the FADT names the century register)
uint64_t rtc_realtime_ns(void); // nanoseconds since 1970-01-01 UTC (the RTC is assumed to hold UTC)
void rtc_set_realtime_ns(uint64_t ns); // sets the wall clock (clock_settime, M26f)
uint64_t rtc_read_seconds(void); // kernel/arch: the hardware clock, as seconds since 1970
int64_t rtc_days_from_civil(int64_t y, unsigned m, unsigned d);
