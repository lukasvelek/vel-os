#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

// Address translation (M56) for the networks behind /dev/tap (virtual machines): their packets leave with this machine's
// address and a port of ours, and the answers find their way back. TCP, UDP and ping over IPv4.
// Both rewrite the IPv4 packet ip (len bytes) in place, checksums included. Addresses are in network order. net.c calls
// them under lwIP's core lock.
// shortcut: no fragments, and no ICMP errors for a guest's connections (it waits for its own timeout instead)
bool nat_out(uint8_t *ip, size_t len, int tap, uint32_t self, uint64_t now); // from tap to the world, as self; false: can't
int nat_in(uint8_t *ip, size_t len, uint32_t self, uint64_t now);            // an answer to self: the tap it is for, or -1: not one
void nat_forget(int tap); // it is gone
