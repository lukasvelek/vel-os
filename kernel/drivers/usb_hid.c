#include <stdint.h>
#include <stdbool.h>
#include "drivers/usb.h"
#include "drivers/tty.h"
#include "core/spinlock.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "drivers/input.h"
#include "drivers/console.h"

// USB keyboards and mice in the HID boot protocol (fixed report layouts), and pointers that only
// speak the report protocol, like QEMU's usb-tablet: their report descriptor says where the
// buttons, X and Y are. Keys go to the tty like PS/2 ones (to /dev/input while it is open);
// mouse reports to /dev/input.
// shortcut: no key repeat here (wm repeats keys for its clients), no caps lock or keypad;
// add them when the shell needs them

int usb_keyboards, usb_mice;

// usages 0x04 (a) to 0x38 (/), us layout; 0 = key without character
static const char normal[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\\0;'`,./";
static const char shifted[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|\0:\"~<>?";
_Static_assert(sizeof(normal) == sizeof(shifted) && sizeof(normal) == 0x38 - 0x04 + 2, "layout tables");

struct field { uint16_t bit, size; };

struct hid {
    uint8_t *report;
    uint8_t last[8];    // keyboard: the previous report, to tell new key presses
    // report-protocol pointers: where the fields are; size 0 = not there
    struct field buttons, x, y, wheel;
    bool absolute;
    int32_t max_x, max_y;
};

// HID usages 0x04-0x38 as scancode set 1; bit 7 = extended (0xE0 prefix). /dev/input only
static const uint8_t usage_set1[] = {
    0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32, // a-m
    0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C, // n-z
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,                   // 1-0
    0x1C, 0x01, 0x0E, 0x0F, 0x39, 0x0C, 0x0D, 0x1A, 0x1B, 0x2B, 0, 0x27, 0x28, 0x29, 0x33, 0x34, 0x35,
};

_Static_assert(sizeof(usage_set1) == 0x38 - 0x04 + 1, "usage table");
// usages 0x46-0x52: print screen, scroll lock and pause (not sent), insert, home, page up, delete, end, page down, right, left, down, up
static const uint8_t middle_set1[] = { 0xB7, 0, 0, 0xD2, 0xC7, 0xC9, 0xD3, 0xCF, 0xD1, 0xCD, 0xCB, 0xD0, 0xC8 };
static const uint8_t mods_set1[] = { 0x1D, 0x2A, 0x38, 0xDB, 0x9D, 0x36, 0xB8, 0xDC }; // modifier bits 0-7

static uint8_t usage_sc(uint8_t k)
{
    if (k >= 0x3A && k <= 0x45) // F1-F12
        return k <= 0x43 ? k + 1 : k + 0x13;
    return k >= 0x04 && k <= 0x38 ? usage_set1[k - 0x04] : k >= 0x46 && k <= 0x52 ? middle_set1[k - 0x46] : 0;
}

static void raw_send(uint8_t v, bool released)
{
    if (v == 0)
        return;
    if (v & 0x80)
        input_key_set1(0xE0);
    input_key_set1((v & 0x7F) | (released ? 0x80 : 0));
}

static bool has_key(const uint8_t *r, uint8_t k)
{
    for (int i = 2; i < 8; i++)
        if (r[i] == k)
            return true;
    return false;
}

// a report as press/release events: whatever changed since the last one
static void raw_report(const uint8_t *r, const uint8_t *last)
{
    for (int b = 0; b < 8; b++)
        if ((r[0] ^ last[0]) & 1u << b)
            raw_send(mods_set1[b], !(r[0] & 1u << b));

    for (int i = 2; i < 8; i++)
    {
        if (!has_key(r, last[i]))
            raw_send(usage_sc(last[i]), true);
        if (!has_key(last, r[i]))
            raw_send(usage_sc(r[i]), false);
    }
}

static void keyboard_report(void *arg, uint32_t len)
{
    struct hid *h = arg;
    uint8_t *r = h->report;
    if (len < 8 || r[2] == 1) // too short, or rollover error (too many keys down)
        return;
    
    if (input_active())
    {
        raw_report(r, h->last);
        memcpy(h->last, r, 8);
        return;
    }

    bool shift = r[0] & 0x22, ctrl = r[0] & 0x11;
    for (int i = 2; i < 8; i++)
    {
        uint8_t k = r[i];
        bool held = false; // since the last report
        for (int j = 2; j < 8; j++)
            held = held || h->last[j] == k;
        if (k < 0x04 || k > 0x38 || held)
            continue;
        char c = (shift ? shifted : normal)[k - 0x04];
        if (c == 0)
            continue;
        if (ctrl && c >= 'a' && c <= 'z')
            c &= 0x1F; // Ctrl-C is 3, as on PS/2
        tty_input(&console_tty, &c, 1);
    }
    memcpy(h->last, r, 8);
}

static void mouse_report(void *arg, uint32_t len)
{
    struct hid *h = arg;
    if (len >= 3)
        input_mouse(h->report[0], false, (int8_t)h->report[1], (int8_t)h->report[2], len >= 4 ? (int8_t)h->report[3] : 0);
}

// f's bits of the report (at most 32), sign-extended if signed
static int32_t get(const uint8_t *r, uint32_t len, struct field f, bool sign)
{
    uint32_t v = 0;
    for (uint32_t i = 0; i < f.size; i++)
    {
        uint32_t bit = f.bit + i;
        if (bit / 8 < len && (r[bit / 8] >> bit % 8 & 1))
            v |= 1u << i;
    }
    if (sign && f.size > 0 && f.size < 32 && (v >> (f.size - 1) & 1))
        v |= ~0u << f.size;
    return (int32_t)v;
}

static void pointer_report(void *arg, uint32_t len)
{
    struct hid *h = arg;
    int32_t x = get(h->report, len, h->x, !h->absolute), y = get(h->report, len, h->y, !h->absolute);
    if (h->absolute) // shortcut: scaled to screen pixels: Linux says the range by ioctl, which we lack
    {
        uint32_t width, height;
        screen_visible(&width, &height); // a smaller mode (fbmode) is the whole tablet
        x = (int64_t)x * width / ((int64_t)h->max_x + 1);
        y = (int64_t)y * height / ((int64_t)h->max_y + 1);
    }
    input_mouse(get(h->report, len, h->buttons, false) & 7, h->absolute, x, y, h->wheel.size ? get(h->report, len, h->wheel, true) : 0);
}

// Finds buttons, X and Y in a report descriptor (HID 1.11, 6.2.2): only what simple pointers use.
// shortcut: devices with report IDs (several reports) are refused; parse them when one needs it
static bool parse_pointer(struct hid *h, const uint8_t *d, uint32_t n)
{
    uint32_t page = 0, size = 0, count = 0, bit = 0, usages[8], nusages = 0, umin = 0;
    int32_t lmax = 0;
    for (uint32_t i = 0; i < n; )
    {
        uint8_t prefix = d[i];
        uint32_t len = (prefix & 3) == 3 ? 4 : prefix & 3, v = 0;
        if (prefix == 0xFE || i + 1 + len > n) // a long item, or cut off
            return false;
        for (uint32_t k = 0; k < len; k++)
            v |= (uint32_t)d[i + 1 + k] << 8 * k;
        i += 1 + len;
        switch (prefix & 0xFC)
        {
            case 0x04: page = v; break;                                       // usage page
            case 0x24: lmax = len == 1 ? (int8_t)v : len == 2 ? (int16_t)v : (int32_t)v; break; // logical maximum
            case 0x74: size = v; break;                                       // report size
            case 0x94: count = v; break;                                      // report count
            case 0x84: return false;                                          // report ID
            case 0x08: if (nusages < 8) usages[nusages++] = v; break;         // usage
            case 0x18: umin = v; break;                                       // usage minimum
            case 0x80:                                                        // input
                for (uint32_t k = 0; k < count && !(v & 1); k++) // bit 0: constant (padding)
                {
                    uint32_t usage = nusages == 0 ? umin + k : usages[k < nusages ? k : nusages - 1];
                    struct field f = { bit + k * size, size };
                    if (page == 9 && usage == 1 && size == 1)
                        h->buttons = (struct field){ f.bit, count < 3 ? count : 3 };
                    else if (page == 1 && usage == 0x38 && size <= 32 && (v & 4))
                        h->wheel = f;
                    else if (page == 1 && (usage == 0x30 || usage == 0x31) && size <= 32)
                    {
                        *(usage == 0x30 ? &h->x : &h->y) = f;
                        *(usage == 0x30 ? &h->max_x : &h->max_y) = lmax;
                        h->absolute = !(v & 4); // bit 2: relative
                    }
                }
                bit += size * count;
                nusages = umin = 0;
                break;
            case 0xA0: case 0xB0: case 0xC0: nusages = umin = 0; break;       // the other main items
        }
    }
    return h->x.size > 0 && h->y.size > 0 && (!h->absolute || (h->max_x > 0 && h->max_y > 0));
}

int usb_hid_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end)
{
    uint8_t iface = desc[2], protocol = desc[7];
    bool boot = desc[6] == 1 && (protocol == 1 || protocol == 2); // boot interface, keyboard or mouse
    if (desc[5] != 3 || (desc[6] != 0 && !boot)) // HID
        return -1;

    // its first interrupt IN endpoint
    const uint8_t *ep = NULL;
    for (const uint8_t *p = desc + desc[0]; p + 2 <= end && p[0] >= 2 && p + p[0] <= end && p[1] != 4; p += p[0])
        if (p[1] == 5 && p[0] >= 7 && (p[2] & 0x80) && (p[3] & 3) == 3)
        {
            ep = p;
            break;
        }
    if (ep == NULL)
        return -1;

    struct hid *h = kmalloc(sizeof(*h));
    uint64_t phys = pmm_alloc();
    *h = (struct hid){ .report = PHYS_TO_VIRT(phys) };
    bool ok = true;
    if (!boot)
    {
        // a pointer, if its report descriptor (the HID descriptor after the interface gives its length) says so
        const uint8_t *hd = desc + desc[0];
        uint16_t rlen = hd + 9 <= end && hd[1] == 0x21 ? hd[7] | hd[8] << 8 : 0;
        ok = rlen > 0 && rlen <= PAGE_SIZE && usb_control(u, 0x81, 6, 0x2200, iface, rlen, phys) == 0
             && parse_pointer(h, h->report, rlen);
        protocol = 2;
    }
    // boot devices: the boot protocol, and reports only on change (idle 0; others may refuse it)
    if (ok && boot)
        ok = usb_control(u, 0x21, 0x0B, 0, iface, 0, 0) == 0 && usb_control(u, 0x21, 0x0A, 0, iface, 0, 0) == 0;
    else if (ok)
        usb_control(u, 0x21, 0x0A, 0, iface, 0, 0);
    int dci = ok ? usb_endpoint(u, ep) : -1;
    if (dci < 0)
    {
        pmm_free(phys);
        kfree(h);
        return -1;
    }
    uint32_t len = ep[4] | ep[5] << 8;
    if (len < 8)
        len = 8;
    if (protocol == 1)
        usb_keyboards++;
    else
        usb_mice++;
    usb_poll(u, dci, phys, len, protocol == 1 ? keyboard_report : boot ? mouse_report : pointer_report, h);
    return 0;
}
