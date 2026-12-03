#pragma once
#include <stdint.h>

// USB devices on xHCI root ports (drivers/xhci.c), as seen by the class drivers
// (usb_hid.c, usb_storage.c). Buffers are physical addresses of DMA memory (pmm_alloc pages).

struct usb_dev;

// a request on endpoint 0 with len bytes of data (at most a page) at phys. 0 or -EIO
int usb_control(struct usb_dev *u, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                uint16_t len, uint64_t phys);
// sets up the endpoint an endpoint descriptor describes; its endpoint id (DCI, > 1) or -EIO
int usb_endpoint(struct usb_dev *u, const uint8_t *desc);
// one bulk transfer of at most a page; bytes moved or -EIO. Sleeps; one at a time per endpoint
int64_t usb_bulk(struct usb_dev *u, int dci, uint64_t phys, uint32_t len);
// polls an interrupt IN endpoint for good: each report (up to len bytes, into phys) is passed to
// report() in IRQ context, with how many bytes came
void usb_poll(struct usb_dev *u, int dci, uint64_t phys, uint32_t len,
              void (*report)(void *arg, uint32_t len), void *arg);

// Class drivers. desc is an interface descriptor of the device's configuration, end is past
// the configuration. 0 = claimed.
int usb_hid_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end);
int usb_storage_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end);

extern int usb_keyboards, usb_mice; // bound so far (make test checks them)

// /dev/mouse: boot-protocol reports, 3 bytes each (buttons, dx, dy as int8); whole reports
// only, 0 if none are waiting (it doesn't block)
int64_t usb_mouse_read(void *buf, uint64_t len);
