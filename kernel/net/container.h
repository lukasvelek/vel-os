#pragma once
#include <stdint.h>
#include <stdbool.h>

// The containers' network (M60a), 10.88.0.0/24: every resource group that asked for one has an address of its own on it, the
// system is 10.88.0.1. All of it is this machine's one network stack: a container's sockets are tied to its address
// (net/socket.c), out to the world they go with the card's. Addresses are in network order.

#define CONTAINER_GATEWAY 0x0100580Au // 10.88.0.1

uint32_t container_net_new(void); // a free address, or 0; may sleep
void container_net_drop(uint32_t addr);
bool container_net_address(uint32_t addr); // some container's now
