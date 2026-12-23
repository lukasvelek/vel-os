#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

// The firewall (M56). Inbound: every frame a card receives passes firewall_in before the network stack sees it. Outbound:
// connect and sendto ask firewall_out, which knows the user and the program. Loopback is never filtered.
// Rules are text, written to /proc/net/firewall by root (vfw, and vsvc for the ports of running services):
//   inbound on|off          off lets everything in
//   services tcp/22 udp/53  the open ports of running services, all of them each time (vsvc)
//   allow tcp/8080          a port opened by hand; "remove tcp/8080" closes it
//   deny-out uid 1000       that user's programs can't connect out; "allow-out uid 1000" ends it
//   deny-out exe /bin/x     nor can that program

#define FW_TCP 6
#define FW_UDP 17

bool firewall_in(const uint8_t *frame, size_t len); // may this frame come in?
bool firewall_out(uint32_t uid, const char *exe, bool ipv6, const uint8_t *addr); // may this program send to addr (4 or 16 bytes)?
// a datagram went out: answers from there to that local port come in for a minute (ports in host order)
void firewall_sent(bool ipv6, const uint8_t *addr, uint16_t remote_port, uint16_t local_port);
bool firewall_port_open(int proto, uint16_t port);
int firewall_write(const char *line); // 0 or -EINVAL, -ENOSPC
size_t firewall_format(char *buf, size_t size); // the rules and what was refused, in the same words
