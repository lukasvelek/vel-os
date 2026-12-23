#pragma once
#include <stdbool.h>
#include <stdint.h>

// USB devices on xHCI root ports (drivers/xhci.c), as seen by the class drivers
// (usb_hid.c, usb_storage.c, usb_net.c). Buffers are physical addresses of DMA memory (pmm_alloc pages).

struct usb_dev;

// a request on endpoint 0 with len bytes of data (at most a page) at phys. 0 or -EIO
int usb_control(struct usb_dev *u, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                uint16_t len, uint64_t phys);
// sets up the endpoint an endpoint descriptor describes; its endpoint id (DCI, > 1) or -EIO
int usb_endpoint(struct usb_dev *u, const uint8_t *desc);
// one bulk transfer of at most a page; bytes moved or -EIO. Sleeps; one at a time per endpoint
int64_t usb_bulk(struct usb_dev *u, int dci, uint64_t phys, uint32_t len);
bool usb_gone(struct usb_dev *u); // unplugged: every transfer fails, and the controller no longer touches their buffers
// polls an interrupt IN endpoint for good: each report (up to len bytes, into phys) is passed to
// report() in IRQ context, with how many bytes came. The page at phys is the controller's from
// then on: it is freed when the device is unplugged
void usb_poll(struct usb_dev *u, int dci, uint64_t phys, uint32_t len,
              void (*report)(void *arg, uint32_t len), void *arg);

// Class drivers. desc is an interface descriptor of the device's configuration, end is past
// the configuration. 0 = claimed.
int usb_hid_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end);
int usb_storage_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end);
int usb_net_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end);

extern int usb_keyboards, usb_mice, usb_hubs; // bound so far (make test checks them)
