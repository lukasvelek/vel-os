#pragma once
#include <stdint.h>
#include <stddef.h>

// The network stack (lwIP, kernel/lib/lwip) and the network cards it runs on.

#define NIC_FRAME_MAX 1514 // an Ethernet frame without its checksum: what send and recv move

// A network card, as its driver hands it to the stack. Embed it first in the driver's struct.
struct nic {
    const char *driver;
    uint8_t mac[6];
    // sends one frame of len bytes, copied before it returns; may sleep. 0 or -errno
    int (*send)(struct nic *nic, const void *frame, size_t len);
    // sleeps until a frame arrives, copies it into frame (NIC_FRAME_MAX bytes) and returns its length
    size_t (*recv)(struct nic *nic, void *frame);
};

void net_register(struct nic *nic); // from a driver's probe, before net_init
// After pci_init: starts lwIP and its thread, brings up 127.0.0.1 and every registered card,
// and asks DHCP for their addresses (they arrive later; the boot log shows them).
void net_init(void);
int net_configured(void); // cards that got an address so far
// "nameserver a.b.c.d" lines for the DNS servers DHCP gave (resolv.conf's format) into buf, NUL
// terminated; the length they need (/proc/net/resolv.conf, M26f)
size_t net_format_resolv(char *buf, size_t size);
size_t net_format_status(char *buf, size_t size); // /proc/net/status
int net_configure(const char *line); // /proc/net/config
