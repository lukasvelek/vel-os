#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/cpu.h"
#include "core/kprintf.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"

#define CMOS_INDEX 0x70
#define CMOS_DATA  0x71
#define FADT_CENTURY 108 // byte offset of the century register's CMOS index in the FADT

static uint64_t boot_realtime_ns; // the wall clock when timer_ns() was 0

static uint8_t cmos(uint8_t reg)
{
    outb(CMOS_INDEX, reg); // bit 7 clear: NMIs stay enabled
    return inb(CMOS_DATA);
}

struct rtc_time { uint8_t sec, min, hour, day, mon, year, century; };

static void read_raw(struct rtc_time *t, uint8_t century_reg)
{
    while (cmos(0x0A) & 0x80) // update in progress: the registers are changing
        ;
    *t = (struct rtc_time){ cmos(0x00), cmos(0x02), cmos(0x04), cmos(0x07), cmos(0x08), cmos(0x09),
                            century_reg ? cmos(century_reg) : 0 };
}

static uint8_t from_bcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }

// days since 1970-01-01 of a date in the proleptic Gregorian calendar (Howard Hinnant's algorithm)
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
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
    struct sdt_header *fadt = acpi_find("FACP");
    uint8_t century_reg = fadt != NULL && fadt->length > FADT_CENTURY ? ((uint8_t *)fadt)[FADT_CENTURY] : 0;

    // read until two reads agree, so no update happened halfway through
    struct rtc_time a, b;
    read_raw(&b, century_reg);
    do {
        a = b;
        read_raw(&b, century_reg);
    } while (a.sec != b.sec || a.min != b.min || a.hour != b.hour || a.day != b.day
             || a.mon != b.mon || a.year != b.year || a.century != b.century);
    uint64_t now = timer_ns();

    uint8_t status_b = cmos(0x0B);
    bool pm = !(status_b & 0x02) && (a.hour & 0x80); // 12-hour mode keeps PM in bit 7
    a.hour &= 0x7F;
    if (!(status_b & 0x04)) // BCD
    {
        a.sec = from_bcd(a.sec); a.min = from_bcd(a.min); a.hour = from_bcd(a.hour);
        a.day = from_bcd(a.day); a.mon = from_bcd(a.mon); a.year = from_bcd(a.year);
        a.century = from_bcd(a.century);
    }
    if (!(status_b & 0x02)) // 12-hour: 12 AM is 0, 12 PM is 12
        a.hour = a.hour % 12 + (pm ? 12 : 0);

    int64_t year = (a.century ? a.century : 20) * 100 + a.year;
    int64_t secs = days_from_civil(year, a.mon, a.day) * 86400 + a.hour * 3600 + a.min * 60 + a.sec;
    __atomic_store_n(&boot_realtime_ns, (uint64_t)secs * 1000000000ULL - now, __ATOMIC_RELAXED);

    kprintf("rtc: %04ld-%02u-%02u %02u:%02u:%02u UTC\n", year, a.mon, a.day, a.hour, a.min, a.sec);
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
