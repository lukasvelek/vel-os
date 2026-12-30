#pragma once
// lwIP's configuration for VEL OS. lwip/opt.h lists every option and its default.
#include "mm/heap.h"

// threads (sys_arch.c); one big lock instead of messages to the tcpip thread for API calls
#define NO_SYS                      0
#define SYS_LIGHTWEIGHT_PROT        1
#define LWIP_TCPIP_CORE_LOCKING     1

// all memory from the kernel heap, no static pools
#define MEM_CUSTOM_ALLOCATOR        1
#define MEMP_MEM_MALLOC             1
#define MEM_CUSTOM_MALLOC           kmalloc
#define MEM_CUSTOM_FREE             kfree
#define MEM_CUSTOM_CALLOC           lwip_port_calloc
void *lwip_port_calloc(size_t count, size_t size);
#define MEM_ALIGNMENT               8

// IPv4 and IPv6 over Ethernet: IPv6 gets a link-local address and, from router advertisements, SLAAC addresses
// (M31b); no MLD (QEMU delivers multicast to everyone), no DHCPv6, no forwarding
#define LWIP_IPV4                   1
#define LWIP_IPV6                   1
#define LWIP_IPV6_MLD               0
#define LWIP_IPV6_DHCP6             0
#define IPV6_FRAG_COPYHEADER        1 // required where struct ip6_reass_helper is bigger than the fragment header (64-bit)
#define LWIP_ARP                    1
#define LWIP_ETHERNET               1
#define LWIP_ICMP                   1
#define LWIP_RAW                    1
#define LWIP_UDP                    1
#define LWIP_TCP                    1
#define LWIP_DHCP                   1
#define LWIP_DHCP_DOES_ACD_CHECK    0 // no address conflict probe: the address is usable at once
// only so DHCP asks for and keeps the DNS servers (M26f: /proc/net/resolv.conf, which
// /etc/resolv.conf links to); mlibc resolves names itself
#define LWIP_DNS                    1
#define DNS_MAX_SERVERS             2
#define LWIP_HAVE_LOOPIF            1 // 127.0.0.1
#define LWIP_NETIF_LOOPBACK         1
#define LWIP_NETIF_STATUS_CALLBACK  1
#define LWIP_RANDOMIZE_INITIAL_LOCAL_PORTS 1

// the socket API, called by the kernel's socket layer (net/socket.c), not by user space
#define LWIP_NETCONN                1
#define LWIP_SOCKET                 1
#define LWIP_COMPAT_SOCKETS         0 // no socket()/connect() macros: only the lwip_ names
#define LWIP_POSIX_SOCKETS_IO_NAMES 0
#define LWIP_SOCKET_POLL            1
#define LWIP_PROVIDE_ERRNO          1 // Linux's errno numbers, the same as syscall.h
#define SO_REUSE                    1
#define LWIP_SO_RCVBUF              1 // counts what waits to be read, for FIONREAD
#define LWIP_FIONREAD_LINUXMODE     1 // of datagrams: the next one's size
#define MEMP_NUM_NETCONN            16384 // also the number of sockets the whole system can have open (M51b)

#define LWIP_TCPIP_CORE_LOCKING_INPUT 1 // a card's receive thread takes the packets through the stack itself
#define TCPIP_MBOX_SIZE             128
#define DEFAULT_RAW_RECVMBOX_SIZE   32
#define DEFAULT_UDP_RECVMBOX_SIZE   128
#define DEFAULT_TCP_RECVMBOX_SIZE   240 // more than TCP_WND / TCP_MSS: a full one loses what the peer was told arrived
#define DEFAULT_ACCEPTMBOX_SIZE     255 // lwIP keeps the backlog in a byte
// how long an acknowledgement may wait for data to go with it. A sender that holds back a small piece until the last one is
// acknowledged (Nagle's algorithm: ssh, among others) waits for it each time; Linux takes 40 ms at most
#define TCP_TMR_INTERVAL 50
#define TCP_LISTEN_BACKLOG          1   // a full queue leaves the SYN unanswered (the peer asks again); without it, a reset

// M51b: 256 KiB under way, enough for 1 Gbit/s at 2 ms
#define LWIP_WND_SCALE              1
#define TCP_RCV_SCALE               3
#define TCP_MSS                     1460
#define TCP_WND                     (180 * TCP_MSS)
#define TCP_SND_BUF                 (180 * TCP_MSS)
#define TCP_SND_QUEUELEN            (4 * TCP_SND_BUF / TCP_MSS)
#define TCP_SNDLOWAT                (32 * TCP_MSS) // lwIP keeps it in 16 bits
#define MEMP_NUM_TCP_SEG            TCP_SND_QUEUELEN
#define LWIP_TCP_SACK_OUT           1

#define LWIP_STATS                  0

// calls lwIP makes on the way (net/net.c)
#define LWIP_HOOK_FILENAME          "net/hooks.h"
#define LWIP_HOOK_IP4_INPUT(p, in)  lwip_port_ip4_input(p, in)

// eight bytes at a time (sys_arch.c); lwIP's own takes two
#include <stdint.h>
uint16_t lwip_port_chksum(const void *data, int len);
#define LWIP_CHKSUM                 lwip_port_chksum
