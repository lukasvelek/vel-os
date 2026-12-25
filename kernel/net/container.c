#include "net/container.h"
#include "net/hooks.h"
#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lib/string.h"

#define ADDRESSES 65 // the gateway and 64 containers; lwIP has room for 254 netifs in all

static struct netif nets[ADDRESSES]; // guarded by lwIP's core lock; never freed: a packet on its way may still name one
static bool used[ADDRESSES];

static uint32_t address(uint32_t i)
{
    return CONTAINER_GATEWAY + (i << 24);
}

static err_t output(struct netif *n, struct pbuf *p, const ip4_addr_t *to)
{
    (void)to;
    return netif_loop_output(n, p);
}

static err_t init(struct netif *n)
{
    n->name[0] = 'c';
    n->name[1] = 't';
    n->output = output;
    return ERR_OK;
}

static void add(uint32_t i)
{
    ip4_addr_t self = { address(i) }, mask = { IPADDR_BROADCAST }, none = { 0 };
    netif_add(&nets[i], &self, &mask, &none, NULL, init, tcpip_input);
    netif_set_link_up(&nets[i]);
    netif_set_up(&nets[i]);
    __atomic_store_n(&used[i], true, __ATOMIC_RELEASE);
}

uint32_t container_net_new(void)
{
    static uint32_t last; // not the address that was just let go: somebody may still mean the old one
    uint32_t addr = 0;
    LOCK_TCPIP_CORE();
    if (!used[0])
        add(0);
    for (uint32_t n = 1; n < ADDRESSES && addr == 0; n++)
    {
        uint32_t i = 1 + (last + n - 1) % (ADDRESSES - 1);
        if (used[i])
            continue;
        add(i);
        last = i;
        addr = address(i);
    }
    UNLOCK_TCPIP_CORE();
    return addr;
}

void container_net_drop(uint32_t addr)
{
    uint32_t i = addr >> 24;
    i -= CONTAINER_GATEWAY >> 24;
    LOCK_TCPIP_CORE();
    __atomic_store_n(&used[i], false, __ATOMIC_RELEASE);
    netif_remove(&nets[i]); // its connections end
    UNLOCK_TCPIP_CORE();
}

bool container_net_address(uint32_t addr)
{
    uint32_t i = (addr >> 24) - (CONTAINER_GATEWAY >> 24);
    return ((addr ^ CONTAINER_GATEWAY) & 0xFFFFFF) == 0 && i >= 1 && i < ADDRESSES && __atomic_load_n(&used[i], __ATOMIC_ACQUIRE);
}

int lwip_port_apart(uint32_t addr)
{
    return container_net_address(addr);
}
