#pragma once
struct pbuf;
int lwip_port_ip4_input(struct pbuf *p); // 0: lwIP goes on with it (net/net.c)
