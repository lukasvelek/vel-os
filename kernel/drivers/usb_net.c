#include <stdint.h>
#include <stddef.h>
#include "drivers/timer.h"
#include "drivers/usb.h"
#include "core/kprintf.h"
#include "core/syscall.h" // errno values
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "net/net.h"

// USB Ethernet adapters (M29) of the CDC-ECM class, which need no driver of their own: a control interface whose
// descriptors name the MAC address and the data interface, whose second setting has a bulk endpoint each way; a frame is a
// transfer ended by a short packet. QEMU: usb-net.
// shortcut: no RNDIS (Windows' and older Android phones' tethering) and no NCM (newer adapters and phones, several frames in
// a transfer); add them when there is a device to try them with

struct ecm {
    struct nic nic; // first, so a nic * is an ecm *
    struct usb_dev *u;
    int in, out;    // endpoint ids
    uint32_t packet; // the largest packet of out
    uint64_t rx_phys, tx_phys;
};

static int ecm_send(struct nic *nic, const void *frame, size_t len) // under lwIP's lock: one at a time
{
    struct ecm *e = (struct ecm *)nic;
    memcpy(PHYS_TO_VIRT(e->tx_phys), frame, len);
    if (usb_bulk(e->u, e->out, e->tx_phys, (uint32_t)len) < 0)
        return -EIO;
    // whole packets only: an empty one says that the frame ends here
    return len % e->packet == 0 && usb_bulk(e->u, e->out, e->tx_phys, 0) < 0 ? -EIO : 0;
}

static size_t ecm_recv(struct nic *nic, void *frame)
{
    struct ecm *e = (struct ecm *)nic;
    for (;;)
    {
        int64_t n = usb_bulk(e->u, e->in, e->rx_phys, PAGE_SIZE);
        if (n > 0 && n <= NIC_FRAME_MAX)
        {
            memcpy(frame, PHYS_TO_VIRT(e->rx_phys), (size_t)n);
            return (size_t)n;
        }
        if (n < 0 && usb_gone(e->u))
            return NIC_GONE;
        if (n < 0)
            timer_sleep_ms(100); // a transfer error: the endpoint was reset
    }
}

static void ecm_release(struct nic *nic)
{
    struct ecm *e = (struct ecm *)nic;
    pmm_free(e->rx_phys);
    pmm_free(e->tx_phys);
    kfree(e);
}

static int hex(uint8_t c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

int usb_net_probe(struct usb_dev *u, const uint8_t *desc, const uint8_t *end)
{
    if (desc[5] != 2 || desc[6] != 6) // communications, Ethernet control model
        return -1;
    const uint8_t *p = desc + desc[0], *in = NULL, *out = NULL;
    int data = -1, mac_string = 0;
    for (; p + 2 <= end && p[0] >= 2 && p + p[0] <= end && p[1] != 4; p += p[0]) // the class's own descriptors
        if (p[1] == 0x24 && p[0] >= 5 && p[2] == 6) // union: control and data interface
            data = p[4];
        else if (p[1] == 0x24 && p[0] >= 13 && p[2] == 15) // Ethernet networking
            mac_string = p[3];
    int setting = -1;
    for (; p + 2 <= end && p[0] >= 2 && p + p[0] <= end; p += p[0])
        if (p[1] == 4 && p[0] >= 9)
        {
            if (in != NULL && out != NULL)
                break;
            in = out = NULL;
            setting = p[2] == data && p[5] == 10 ? p[3] : -1;
        }
        else if (p[1] == 5 && p[0] >= 7 && setting >= 0 && (p[3] & 3) == 2)
            *(p[2] & 0x80 ? &in : &out) = p;
    if (setting < 0 || in == NULL || out == NULL || mac_string == 0)
        return -1;

    struct ecm *e = kmalloc(sizeof(*e));
    *e = (struct ecm){ .nic = { .driver = "usb-ecm", .send = ecm_send, .recv = ecm_recv, .release = ecm_release }, .u = u,
                       .packet = (out[4] | out[5] << 8) & 0x7FF, .rx_phys = pmm_alloc(), .tx_phys = pmm_alloc() };
    uint8_t *s = PHYS_TO_VIRT(e->rx_phys); // the MAC address is a string of 12 hex digits (UTF-16)
    memset(s, 0, 26);
    bool ok = e->packet > 0 && usb_control(u, 0x80, 6, (uint16_t)(0x300 | mac_string), 0x409, 26, e->rx_phys) == 0 && s[0] >= 26;
    for (int i = 0; ok && i < 6; i++)
    {
        int hi = hex(s[2 + 4 * i]), lo = hex(s[4 + 4 * i]);
        ok = hi >= 0 && lo >= 0;
        e->nic.mac[i] = (uint8_t)(hi << 4 | lo);
    }
    ok = ok && !(e->nic.mac[0] & 1);
    if (ok && usb_control(u, 0x01, 11, (uint16_t)setting, (uint16_t)data, 0, 0) == 0 // SET_INTERFACE
        && (e->in = usb_endpoint(u, in)) > 0 && (e->out = usb_endpoint(u, out)) > 0)
    {
        // SET_ETHERNET_PACKET_FILTER: own address, broadcast, all multicast (IPv6); some adapters refuse it and pass everything
        usb_control(u, 0x21, 0x43, 0x0E, desc[2], 0, 0);
        net_register(&e->nic);
        return 0;
    }
    kprintf("usb network card: setup failed\n");
    ecm_release(&e->nic);
    return -1;
}
