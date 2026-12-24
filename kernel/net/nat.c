#include "net/nat.h"
#include "arch/x86_64/cpu.h"
#include "core/syscall.h"
#include "lib/string.h"

#define ENTRIES   4096
#define WAYS      8      // where a conversation's hash points, one of so many entries is its
#define PORT_BASE 30000  // entry i has port PORT_BASE + i: below the ports our own connections use
#define SEC       1000000000ULL

struct entry { uint64_t until; uint32_t guest, remote; uint16_t guest_port, remote_port; uint8_t proto; int8_t tap; }; // until 0: free
static struct entry table[ENTRIES];
static uint32_t seed;

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

// the checksum at sum after n bytes (even) at p change to to (RFC 1624)
static void change(uint8_t *sum, const uint8_t *p, const uint8_t *to, size_t n)
{
    uint32_t s = (uint16_t)~get16(sum);
    for (size_t i = 0; i < n; i += 2)
        s += (uint16_t)~get16(p + i) + get16(to + i);
    while (s >> 16)
        s = (s & 0xFFFF) + (s >> 16);
    put16(sum, (uint16_t)~s);
}

struct packet { uint8_t *l4, *sum; uint8_t proto; uint16_t src, dst; uint8_t *src_at, *dst_at; bool ends, begins; };

static bool parse(uint8_t *ip, size_t len, struct packet *p)
{
    size_t head = len >= 20 ? (ip[0] & 15) * 4u : 0;
    if (head < 20 || ip[0] >> 4 != 4 || get16(ip + 2) > len || get16(ip + 2) < head + 8 || (get16(ip + 6) & 0x3FFF) != 0)
        return false;
    size_t rest = get16(ip + 2) - head;
    uint8_t *t = ip + head;
    *p = (struct packet){ .l4 = t, .proto = ip[9], .src_at = t, .dst_at = t + 2, .begins = true };
    if (p->proto == 6 && rest >= 20)
    {
        p->sum = t + 16;
        p->ends = (t[13] & 5) != 0;           // FIN or RST
        p->begins = (t[13] & 0x12) == 0x02;   // SYN alone
    }
    else if (p->proto == 17)
        p->sum = get16(t + 6) != 0 ? t + 6 : NULL; // none was computed
    else if (p->proto == 1 && (t[0] == 8 || t[0] == 0) && t[1] == 0)
    {
        p->sum = t + 2;
        p->src_at = p->dst_at = t + 4;        // the echo's id stands for the port
        p->begins = t[0] == 8;
    }
    else
        return false;
    p->src = get16(p->src_at);
    p->dst = p->proto == 1 ? 0 : get16(p->dst_at);
    return true;
}

static void set_address(uint8_t *ip, struct packet *p, uint8_t *at, uint32_t addr)
{
    change(ip + 10, at, (uint8_t *)&addr, 4);
    if (p->sum != NULL && p->proto != 1) // the pseudo header has the addresses; ICMP has none
        change(p->sum, at, (uint8_t *)&addr, 4);
    memcpy(at, &addr, 4);
}

static void set_port(struct packet *p, uint8_t *at, uint16_t port)
{
    uint8_t to[2];
    put16(to, port);
    if (p->sum != NULL)
        change(p->sum, at, to, 2);
    memcpy(at, to, 2);
}

static bool hop(uint8_t *ip) // one router further; false: it was the last
{
    if (ip[8] <= 1)
        return false;
    uint8_t to[2] = { (uint8_t)(ip[8] - 1), ip[9] };
    change(ip + 10, ip + 8, to, 2);
    ip[8]--;
    return true;
}

static uint64_t lifetime(const struct packet *p)
{
    return p->proto == 6 && !p->ends ? 3600 * SEC : 60 * SEC;
}

bool nat_out(uint8_t *ip, size_t len, int tap, uint32_t self, uint64_t now)
{
    struct packet p;
    if (!parse(ip, len, &p) || (p.proto == 1 && p.l4[0] != 8))
        return false;
    while (seed == 0)
        seed = (uint32_t)random_u64();
    uint32_t guest = get32(ip + 12), remote = get32(ip + 16), h = seed;
    uint32_t parts[] = { guest, remote, (uint32_t)p.src << 16 | p.dst, (uint32_t)tap << 8 | p.proto };
    for (int i = 0; i < 4; i++)
        h = (h ^ parts[i]) * 0x9E3779B1u, h ^= h >> 15;
    struct entry *set = &table[h % (ENTRIES / WAYS) * WAYS], *e = NULL, *oldest = set;
    for (int i = 0; i < WAYS && e == NULL; i++)
    {
        struct entry *x = &set[i];
        if (x->until > now && x->tap == tap && x->proto == p.proto && x->guest == guest && x->remote == remote
            && x->guest_port == p.src && x->remote_port == p.dst)
            e = x;
        if (x->until < oldest->until)
            oldest = x;
    }
    if ((e == NULL && !p.begins) || !hop(ip)) // a connection we don't know: from before a restart, or a scan
        return false;
    if (e == NULL)
    {
        e = oldest;
        *e = (struct entry){ .guest = guest, .remote = remote, .guest_port = p.src, .remote_port = p.dst, .proto = p.proto, .tap = (int8_t)tap };
    }
    e->until = now + lifetime(&p);
    set_address(ip, &p, ip + 12, self);
    set_port(&p, p.src_at, (uint16_t)(PORT_BASE + (e - table)));
    return true;
}

int nat_in(uint8_t *ip, size_t len, uint32_t self, uint64_t now)
{
    struct packet p;
    if (!parse(ip, len, &p) || get32(ip + 16) != self || (p.proto == 1 && p.l4[0] != 0))
        return -1;
    uint16_t port = get16(p.dst_at);
    if (port < PORT_BASE || port >= PORT_BASE + ENTRIES)
        return -1;
    struct entry *e = &table[port - PORT_BASE];
    if (e->until <= now || e->proto != p.proto || e->remote != get32(ip + 12) || (p.proto != 1 && e->remote_port != p.src) || !hop(ip))
        return -1;
    if (p.proto != 6 || p.ends)
        e->until = now + lifetime(&p);
    set_address(ip, &p, ip + 16, e->guest);
    set_port(&p, p.dst_at, e->guest_port);
    return e->tap;
}

void nat_forget(int tap)
{
    for (int i = 0; i < ENTRIES; i++)
        if (table[i].tap == tap)
            table[i].until = 0;
}
