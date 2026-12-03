#include <stdint.h>
#include <stdbool.h>
#include "drivers/usb.h"
#include "drivers/tty.h"
#include "core/spinlock.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"

// USB keyboards and mice in the HID boot protocol: fixed report layouts, no report descriptor.
// Keys go to the tty like PS/2 ones; mouse reports queue up for /dev/mouse.
// shortcut: no key repeat (USB keyboards leave it to the host), no caps lock or keypad;
// add them when the shell needs them

int usb_keyboards, usb_mice;

// usages 0x04 (a) to 0x38 (/), us layout; 0 = key without character
static const char normal[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\\0;'`,./";
static const char shifted[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|\0:\"~<>?";
_Static_assert(sizeof(normal) == sizeof(shifted) && sizeof(normal) == 0x38 - 0x04 + 2, "layout tables");

struct hid {
    uint8_t *report;
    uint8_t last[8];    // keyboard: the previous report, to tell new key presses
};

static void keyboard_report(void *arg, uint32_t len)
{
    struct hid *h = arg;
    uint8_t *r = h->report;
    if (len < 8 || r[2] == 1) // too short, or rollover error (too many keys down)
        return;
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
        tty_input(c);
    }
    memcpy(h->last, r, 8);
}

static spinlock_t mouse_lock = SPINLOCK_INIT;
static uint8_t mouse_queue[3 * 64];
static uint32_t mouse_head, mouse_count; // in bytes

static void mouse_report(void *arg, uint32_t len)
{
    struct hid *h = arg;
    if (len < 3)
        return;
    spin_lock(&mouse_lock); // in the xhci irq: interrupts are off
    if (mouse_count < sizeof(mouse_queue)) // full: drop it, nobody is reading
        for (int i = 0; i < 3; i++)
            mouse_queue[(mouse_head + mouse_count++) % sizeof(mouse_queue)] = h->report[i];
    spin_unlock(&mouse_lock);
}

int64_t usb_mouse_read(void *buf, uint64_t len)
{
    uint8_t *out = buf;
    uint64_t flags = spin_lock_irqsave(&mouse_lock);
    uint64_t n = len / 3 * 3 < mouse_count ? len / 3 * 3 : mouse_count;
    for (uint64_t i = 0; i < n; i++)
        out[i] = mouse_queue[(mouse_head + i) % sizeof(mouse_queue)];
    mouse_head = (mouse_head + n) % sizeof(mouse_queue);
    mouse_count -= n;
    spin_unlock_irqrestore(&mouse_lock, flags);
    return n;
}

int usb_hid_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end)
{
    uint8_t iface = desc[2], protocol = desc[7];
    if (desc[5] != 3 || desc[6] != 1 || (protocol != 1 && protocol != 2)) // HID, boot interface, keyboard or mouse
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

    // boot protocol, and reports only on change (idle 0)
    if (usb_control(u, 0x21, 0x0B, 0, iface, 0, 0) < 0 || usb_control(u, 0x21, 0x0A, 0, iface, 0, 0) < 0)
        return -1;
    int dci = usb_endpoint(u, ep);
    if (dci < 0)
        return -1;

    struct hid *h = kmalloc(sizeof(*h));
    uint64_t phys = pmm_alloc();
    *h = (struct hid){ .report = PHYS_TO_VIRT(phys) };
    uint32_t len = ep[4] | ep[5] << 8;
    if (len < 8)
        len = 8;
    if (protocol == 1)
        usb_keyboards++;
    else
        usb_mice++;
    usb_poll(u, dci, phys, len, protocol == 1 ? keyboard_report : mouse_report, h);
    return 0;
}
