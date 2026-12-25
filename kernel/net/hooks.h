#pragma once
#include <stdint.h>
struct pbuf;
struct netif;
int lwip_port_ip4_input(struct pbuf *p, struct netif *in); // 0: lwIP goes on with it; 1: it was dropped (net/net.c)
// a container's address (M60a, net/container.c): only a socket bound to it hears what comes there, not one bound to any address
int lwip_port_apart(uint32_t addr);
#define LWIP_PORT_APART(ip) (IP_IS_V4(ip) && lwip_port_apart(ip4_addr_get_u32(ip_2_ip4(ip))))
// ... or the gateway's: a datagram may leave from either towards another of them
#define LWIP_PORT_LOCAL(ip) (LWIP_PORT_APART(ip) || ip4_addr_get_u32(ip_2_ip4(ip)) == 0x0100580Au)
