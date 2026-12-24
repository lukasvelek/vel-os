#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "arch/cpu.h"
#include "core/kprintf.h"
#include "drivers/acpi.h"
#include "drivers/rtc.h"

// The PC's battery-backed clock.

#define CMOS_INDEX 0x70
#define CMOS_DATA  0x71
#define FADT_CENTURY 108 // byte offset of the century register's CMOS index in the FADT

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

uint64_t rtc_read_seconds(void)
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
    int64_t secs = rtc_days_from_civil(year, a.mon, a.day) * 86400 + a.hour * 3600 + a.min * 60 + a.sec;
    kprintf("rtc: %04ld-%02u-%02u %02u:%02u:%02u UTC\n", year, a.mon, a.day, a.hour, a.min, a.sec);
    return (uint64_t)secs;
}
