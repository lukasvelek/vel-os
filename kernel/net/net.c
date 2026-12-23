// The network cards as lwIP netifs: each card gets a receive thread that feeds its frames to
// lwIP, its output goes to the driver's send, and DHCP configures it.
#include <stdint.h>
#include <stdbool.h>
#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/ethip6.h"
#include "lwip/ip6_addr.h"
#include "lwip/dns.h"
#include "net/net.h"
#include "net/firewall.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/syscall.h" // errno values
#include "lib/string.h"
#include "mm/heap.h"

#define CARDS_MAX 8

struct card {
    struct netif netif;
    struct nic *nic;            // NULL: unplugged, the struct is free for the next card
    bool configured;            // has had an address (tcpip thread only)
    uint8_t tx[NIC_FRAME_MAX];  // the frame being sent; output runs under lwIP's core lock
};

static struct card *cards[CARDS_MAX]; // guarded by lwIP's core lock once net_init has run; a struct is never freed
static int ncards;
static int configured;
static bool started;
static void card_up(struct card *c);

void net_register(struct nic *nic)
{
    if (started)
        LOCK_TCPIP_CORE();
    int i = 0;
    while (i < ncards && cards[i]->nic != NULL)
        i++;
    struct card *c = NULL;
    if (i < CARDS_MAX)
    {
        c = i < ncards ? cards[i] : kmalloc(sizeof(*c));
        memset(c, 0, sizeof(*c));
        c->nic = nic;
        cards[i] = c;
        ncards = i == ncards ? ncards + 1 : ncards;
        if (started)
            card_up(c);
    }
    else
        kprintf("net: more than %d cards, %s not used\n", CARDS_MAX, nic->driver);
    if (started)
        UNLOCK_TCPIP_CORE();
}

int net_configured(void)
{
    return __atomic_load_n(&configured, __ATOMIC_RELAXED);
}

size_t net_format_resolv(char *buf, size_t size)
{
    size_t n = 0;
    if (size > 0)
        buf[0] = '\0';
    LOCK_TCPIP_CORE();
    for (u8_t i = 0; i < DNS_MAX_SERVERS; i++)
    {
        const ip_addr_t *a = dns_getserver(i);
        if (ip_addr_isany(a))
            continue;
        char addr[48]; // IPv4 or IPv6 text
        ipaddr_ntoa_r(a, addr, sizeof(addr));
        n += ksnprintf(buf + (n < size ? n : size), n < size ? size - n : 0, "nameserver %s\n", addr);
    }
    UNLOCK_TCPIP_CORE();
    return n;
}

// /proc/net/status: a line per card, "name address/prefix gateway", or "name none" before DHCP answers
size_t net_format_status(char *buf, size_t size)
{
    size_t n = 0;
    if (size > 0)
        buf[0] = '\0';
    LOCK_TCPIP_CORE();
    for (int i = 0; i < ncards; i++)
    {
        if (cards[i]->nic == NULL)
            continue;
        struct netif *f = &cards[i]->netif;
        char name[8], addr[16], gw[16];
        ksnprintf(name, sizeof(name), "%c%c%u", f->name[0], f->name[1], f->num);
        if (ip4_addr_isany_val(*netif_ip4_addr(f)))
            n += ksnprintf(buf + (n < size ? n : size), n < size ? size - n : 0, "%s none\n", name);
        else
        {
            ip4addr_ntoa_r(netif_ip4_addr(f), addr, sizeof(addr));
            ip4addr_ntoa_r(netif_ip4_gw(f), gw, sizeof(gw));
            n += ksnprintf(buf + (n < size ? n : size), n < size ? size - n : 0, "%s %s/%d %s\n", name, addr,
                           __builtin_popcount(ip4_addr_get_u32(netif_ip4_netmask(f))), gw);
        }
    }
    UNLOCK_TCPIP_CORE();
    return n;
}

// /proc/net/config, written by root: "NAME dhcp" asks DHCP again, "NAME ADDR/PREFIX GATEWAY [DNS]" sets a fixed
// address (DHCP stops on that card). 0, -EINVAL for a line that doesn't parse, -ENODEV for an unknown card.
// shortcut: IPv4 only, and nothing is kept past a reboot (the card asks DHCP again at boot)
int net_configure(const char *line)
{
    char text[128], *tok[5];
    int nt = 0;
    size_t len = strlen(line);
    if (len == 0 || len >= sizeof(text))
        return -EINVAL;
    memcpy(text, line, len + 1);
    for (char *p = text; *p && nt < 5;)
    {
        while (*p == ' ' || *p == '\n')
            *p++ = '\0';
        if (*p)
            tok[nt++] = p;
        while (*p && *p != ' ' && *p != '\n')
            p++;
    }
    if (nt < 2)
        return -EINVAL;
    struct netif *n = NULL;
    for (int i = 0; i < ncards; i++)
    {
        if (cards[i]->nic == NULL)
            continue;
        char name[8];
        struct netif *f = &cards[i]->netif;
        ksnprintf(name, sizeof(name), "%c%c%u", f->name[0], f->name[1], f->num);
        if (strcmp(name, tok[0]) == 0)
            n = f;
    }
    if (n == NULL)
        return -ENODEV;
    ip4_addr_t addr, mask, gw, dns;
    bool dhcp = strcmp(tok[1], "dhcp") == 0, have_dns = false;
    if (!dhcp)
    {
        char *slash = strchr(tok[1], '/');
        int prefix = -1;
        if (slash && slash[1] >= '0' && slash[1] <= '9')
            prefix = slash[2] >= '0' && slash[2] <= '9' ? (slash[1] - '0') * 10 + (slash[2] - '0') : slash[1] - '0';
        if (slash == NULL || prefix < 1 || prefix > 30 || nt < 3)
            return -EINVAL;
        *slash = '\0';
        if (!ip4addr_aton(tok[1], &addr) || !ip4addr_aton(tok[2], &gw) || ip4_addr_isany_val(addr))
            return -EINVAL;
        ip4_addr_set_u32(&mask, lwip_htonl(0xFFFFFFFFu << (32 - prefix)));
        if (nt >= 4)
        {
            if (!ip4addr_aton(tok[3], &dns))
                return -EINVAL;
            have_dns = true;
        }
    }
    LOCK_TCPIP_CORE();
    dhcp_stop(n);
    if (dhcp)
    {
        netif_set_addr(n, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
        dhcp_start(n);
    }
    else
    {
        netif_set_addr(n, &addr, &mask, &gw);
        if (have_dns)
        {
            ip_addr_t d;
            ip_addr_copy_from_ip4(d, dns);
            dns_setserver(0, &d);
        }
    }
    UNLOCK_TCPIP_CORE();
    return 0;
}

static err_t card_output(struct netif *n, struct pbuf *p)
{
    struct card *c = n->state;
    if (p->tot_len > NIC_FRAME_MAX)
        return ERR_BUF;
    pbuf_copy_partial(p, c->tx, p->tot_len, 0);
    return c->nic->send(c->nic, c->tx, p->tot_len) == 0 ? ERR_OK : ERR_IF;
}

static err_t card_init(struct netif *n)
{
    struct card *c = n->state;
    n->name[0] = 'e';
    n->name[1] = 'n';
    n->output = etharp_output;
    n->output_ip6 = ethip6_output;
    n->linkoutput = card_output;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    memcpy(n->hwaddr, c->nic->mac, 6);
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    return ERR_OK;
}

// in the tcpip thread, when the card's address changes (DHCP)
static void card_status(struct netif *n)
{
    struct card *c = n->state;
    if (ip4_addr_isany_val(*netif_ip4_addr(n)))
        return;

    char addr[16], gw[16];
    ip4addr_ntoa_r(netif_ip4_addr(n), addr, sizeof(addr));
    ip4addr_ntoa_r(netif_ip4_gw(n), gw, sizeof(gw));
    kprintf("net: %c%c%u (%s) is %s/%d, gateway %s\n", n->name[0], n->name[1], n->num, c->nic->driver,
            addr, __builtin_popcount(ip4_addr_get_u32(netif_ip4_netmask(n))), gw);

    if (netif_default == NULL)
        netif_set_default(n); // the first card with an address carries traffic for other networks
    if (!c->configured)
    {
        c->configured = true;
        __atomic_fetch_add(&configured, 1, __ATOMIC_RELAXED);
    }
}

static void card_down(struct card *c)
{
    LOCK_TCPIP_CORE();
    kprintf("net: %c%c%u (%s) is gone\n", c->netif.name[0], c->netif.name[1], c->netif.num, c->nic->driver);
    dhcp_stop(&c->netif);
    dhcp_cleanup(&c->netif);
    netif_remove(&c->netif);
    struct nic *nic = c->nic;
    c->nic = NULL;
    for (int i = 0; i < ncards && netif_default == NULL; i++) // another card carries the traffic now
        if (cards[i]->nic != NULL && !ip4_addr_isany_val(*netif_ip4_addr(&cards[i]->netif)))
            netif_set_default(&cards[i]->netif);
    if (netif_default != NULL && dhcp_supplied_address(netif_default)) // the name servers may be the lost card's: ask for ours again
    {
        for (u8_t i = 0; i < DNS_MAX_SERVERS; i++)
            dns_setserver(i, NULL);
        dhcp_renew(netif_default);
    }
    UNLOCK_TCPIP_CORE();
    if (nic->release != NULL)
        nic->release(nic);
}

static void rx_thread(void *arg)
{
    struct card *c = arg;
    for (;;)
    {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, NIC_FRAME_MAX, PBUF_RAM); // one piece, so recv can fill it
        if (p == NULL)
        {
            thread_yield();
            continue;
        }
        size_t len = c->nic->recv(c->nic, p->payload);
        if (len == NIC_GONE)
        {
            pbuf_free(p);
            card_down(c);
            return;
        }
        if (!firewall_in(p->payload, len))
        {
            pbuf_free(p);
            continue;
        }
        pbuf_realloc(p, (u16_t)len);
        if (c->netif.input(p, &c->netif) != ERR_OK)
            pbuf_free(p);
    }
}

static void card_up(struct card *c) // under lwIP's core lock
{
    struct netif *n = &c->netif;
    netif_add(n, NULL, NULL, NULL, c, card_init, tcpip_input);
    netif_set_status_callback(n, card_status);
    netif_set_up(n);
    n->ip6_autoconfig_enabled = 1;
    netif_create_ip6_linklocal_address(n, 1);
    netif_set_link_up(n); // shortcut: link state is not watched; a card is assumed plugged in
    dhcp_start(n);
    const uint8_t *m = c->nic->mac;
    kprintf("net: %c%c%u is %s, MAC %02x:%02x:%02x:%02x:%02x:%02x, asking DHCP for an address\n",
            n->name[0], n->name[1], n->num, c->nic->driver, m[0], m[1], m[2], m[3], m[4], m[5]);
    thread_create("net-rx", rx_thread, c, 0);
}

void net_init(void)
{
    tcpip_init(NULL, NULL); // also adds 127.0.0.1 (lo)

    LOCK_TCPIP_CORE();
    for (int i = 0; i < ncards; i++)
        card_up(cards[i]);
    started = true;
    UNLOCK_TCPIP_CORE();
}
