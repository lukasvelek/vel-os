// The firewall (M56): see firewall.h. A frame comes in if it belongs to something we started (TCP that isn't a new
// connection, an answer to a datagram we sent), is ARP, ICMP or DHCP's answer, or goes to an open port.
#include "net/firewall.h"
#include "core/kprintf.h"
#include "core/spinlock.h"
#include "core/syscall.h" // errno values
#include "drivers/timer.h"
#include "lib/string.h"

#define PORTS_MAX 32
#define OUT_MAX   16
#define FLOWS     512                       // datagram conversations remembered, a power of two
#define FLOW_NS   (60 * 1000000000ULL)
// New connections per second to all open ports together, and the burst. A listener's backlog bounds the half-open ones
// (M51b), so this only keeps a flood from taking all the CPU time.
#define SYN_RATE  5000

struct port { uint8_t proto; bool service; uint16_t port; }; // proto 0: unused
struct out_rule { bool used; uint32_t uid; char exe[64]; };  // exe "": the uid
struct flow { uint8_t addr[16]; uint16_t remote, local; uint64_t until; };

static spinlock_t lock = SPINLOCK_INIT;
static bool inbound_off;
static struct port ports[PORTS_MAX];
static struct out_rule outs[OUT_MAX];
static struct flow flows[FLOWS];
static uint64_t refused_in, refused_out;
static uint64_t syn_tokens = SYN_RATE, syn_time, log_time;

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

// shortcut: a table by hash with no chains: two busy conversations in one place push each other out, and an answer
// may then be lost (the sender asks again)
static struct flow *flow_of(const uint8_t addr[16], uint16_t remote, uint16_t local)
{
    uint32_t h = 2166136261u ^ remote ^ ((uint32_t)local << 16);
    for (int i = 0; i < 16; i++)
        h = (h ^ addr[i]) * 16777619u;
    return &flows[(h ^ (h >> 16)) % FLOWS];
}

static void widen(uint8_t out[16], bool ipv6, const uint8_t *addr) // IPv4 as ::ffff:a.b.c.d
{
    memset(out, 0, 16);
    if (ipv6)
        memcpy(out, addr, 16);
    else
    {
        out[10] = out[11] = 0xFF;
        memcpy(out + 12, addr, 4);
    }
}

void firewall_sent(bool ipv6, const uint8_t *addr, uint16_t remote_port, uint16_t local_port)
{
    uint8_t a[16];
    widen(a, ipv6, addr);
    uint64_t flags = spin_lock_irqsave(&lock);
    struct flow *f = flow_of(a, remote_port, local_port);
    *f = (struct flow){ .remote = remote_port, .local = local_port, .until = timer_ns() + FLOW_NS };
    memcpy(f->addr, a, 16);
    spin_unlock_irqrestore(&lock, flags);
}

static bool port_open(int proto, uint16_t port) // lock held
{
    for (int i = 0; i < PORTS_MAX; i++)
        if (ports[i].proto == proto && ports[i].port == port)
            return true;
    return inbound_off;
}

bool firewall_port_open(int proto, uint16_t port)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    bool open = port_open(proto, port);
    spin_unlock_irqrestore(&lock, flags);
    return open;
}

// what a frame is, as far as the rules care
struct packet {
    bool ipv6;
    const uint8_t *src;
    int proto;
    const uint8_t *l4;
    size_t len;
};

enum verdict { DROP, PASS, ASK }; // ASK: the ports decide

// finds the packet's TCP or UDP header; never reads past len
static enum verdict parse(const uint8_t *f, size_t len, struct packet *p)
{
    if (len < 14)
        return DROP;
    uint16_t ether = be16(f + 12);
    const uint8_t *ip = f + 14;
    len -= 14;
    if (ether == 0x0806)
        return PASS; // ARP
    if (ether == 0x0800)
    {
        size_t head = len >= 20 ? (ip[0] & 15) * 4u : 0, total = len >= 20 ? be16(ip + 2) : 0;
        if (head < 20 || (ip[0] >> 4) != 4 || total < head || total > len || ip[12] == 127 || ip[16] == 127)
            return DROP;
        uint16_t offset = be16(ip + 6) & 0x1FFF;
        *p = (struct packet){ .src = ip + 12, .proto = ip[9], .l4 = ip + head, .len = total - head };
        if (offset != 0) // a later piece: without the first, which is checked, it comes to nothing
            return offset * 8 < 20 ? DROP : PASS; // but not one that could overwrite the ports and flags
        if (p->proto == 1) // ICMP: echo, its answer, and errors; no redirects
            return p->len >= 8 && (p->l4[0] == 0 || p->l4[0] == 3 || p->l4[0] == 8 || p->l4[0] == 11 || p->l4[0] == 12) ? PASS : DROP;
        return ASK;
    }
    if (ether != 0x86DD || len < 40 || (ip[0] >> 4) != 6 || (size_t)be16(ip + 4) + 40 > len)
        return DROP;
    static const uint8_t loopback[16] = { [15] = 1 };
    if (memcmp(ip + 8, loopback, 16) == 0 || memcmp(ip + 24, loopback, 16) == 0)
        return DROP;
    int next = ip[6];
    size_t at = 40, end = 40 + (size_t)be16(ip + 4);
    for (int i = 0; i < 8; i++)
    {
        if (next == 58) // ICMPv6: IPv6 doesn't work without neighbours' and routers' messages; redirects stay out
            return at < end && ip[at] != 137 ? PASS : DROP;
        if (next == FW_TCP || next == FW_UDP)
        {
            *p = (struct packet){ .ipv6 = true, .src = ip + 8, .proto = next, .l4 = ip + at, .len = end - at };
            return ASK;
        }
        if ((next != 0 && next != 60 && next != 44) || at + 8 > end)
            return DROP;
        if (next == 44)
        {
            uint16_t offset = be16(ip + at + 2) >> 3;
            if (offset != 0)
                return offset * 8 < 20 ? DROP : PASS;
        }
        size_t size = next == 44 ? 8 : (ip[at + 1] + 1u) * 8;
        next = ip[at];
        at += size;
        if (at > end)
            return DROP;
    }
    return DROP;
}

static bool ask(const struct packet *p) // lock held
{
    uint64_t now = timer_ns();
    if (p->proto == FW_TCP)
    {
        if (p->len < 20)
            return false;
        if ((p->l4[13] & 0x12) != 0x02) // SYN without ACK opens a connection; the rest the stack knows or resets
            return true;
        if (!port_open(FW_TCP, be16(p->l4 + 2)))
            return false;
        uint64_t add = (now - syn_time) * SYN_RATE / 1000000000ULL;
        if (add > 0)
        {
            syn_tokens = syn_tokens + add > SYN_RATE ? SYN_RATE : syn_tokens + add;
            syn_time = syn_tokens == SYN_RATE ? now : syn_time + add * 1000000000ULL / SYN_RATE;
        }
        return syn_tokens > 0 && syn_tokens-- > 0;
    }
    if (p->proto != FW_UDP || p->len < 8)
        return false;
    uint16_t from = be16(p->l4), to = be16(p->l4 + 2);
    if (port_open(FW_UDP, to) || (!p->ipv6 && from == 67 && to == 68)) // or DHCP's answer
        return true;
    uint8_t a[16];
    widen(a, p->ipv6, p->src);
    struct flow *f = flow_of(a, from, to);
    if (f->until > now && f->remote == from && f->local == to && memcmp(f->addr, a, 16) == 0)
        return true;
    if (p->ipv6 || from != 5353)
        return false;
    static const uint8_t everybody[4] = { 224, 0, 0, 251 }; // M43: a question to all (multicast DNS) is answered by whoever knows
    widen(a, false, everybody);
    f = flow_of(a, from, to);
    return f->until > now && f->remote == from && f->local == to && memcmp(f->addr, a, 16) == 0;
}

bool firewall_in(const uint8_t *frame, size_t len)
{
    struct packet p = { 0 };
    enum verdict v = parse(frame, len, &p);
    if (v == PASS)
        return true;
    uint64_t flags = spin_lock_irqsave(&lock);
    bool ok = v == ASK && ask(&p), log = false;
    if (!ok)
    {
        refused_in++;
        uint64_t now = timer_ns();
        log = v == ASK && p.len >= 4 && (p.proto == FW_TCP || p.proto == FW_UDP) && now - log_time > 1000000000ULL;
        if (log)
            log_time = now;
    }
    spin_unlock_irqrestore(&lock, flags);
    // at most one line a second; broadcasts nobody here asked for would fill the log
    if (log && !p.ipv6 && !(frame[0] & 1))
        kprintf("firewall: refused %s from %u.%u.%u.%u to port %u\n", p.proto == FW_TCP ? "tcp" : "udp", p.src[0], p.src[1],
                p.src[2], p.src[3], be16(p.l4 + 2));
    return ok;
}

bool firewall_out(uint32_t uid, const char *exe, bool ipv6, const uint8_t *addr)
{
    static const uint8_t mapped[13] = { [10] = 0xFF, [11] = 0xFF, [12] = 127 };
    uint8_t a[16];
    widen(a, ipv6, addr);
    if (memcmp(a, mapped, 13) == 0 || (ipv6 && memcmp(a, (uint8_t[16]){ [15] = 1 }, 16) == 0))
        return true;
    uint64_t flags = spin_lock_irqsave(&lock);
    bool ok = true;
    for (int i = 0; i < OUT_MAX && ok; i++)
        ok = !outs[i].used || (outs[i].exe[0] != '\0' ? strcmp(outs[i].exe, exe) != 0 : outs[i].uid != uid);
    refused_out += !ok;
    spin_unlock_irqrestore(&lock, flags);
    return ok;
}

// ---- the rules ----

static bool number(const char *s, uint32_t *out)
{
    uint64_t n = 0;
    if (*s == '\0')
        return false;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9' || (n = n * 10 + (uint64_t)(*s - '0')) > UINT32_MAX)
            return false;
    }
    *out = (uint32_t)n;
    return true;
}

static bool parse_port(const char *s, struct port *out)
{
    uint32_t n;
    bool tcp = strncmp(s, "tcp/", 4) == 0;
    if ((!tcp && strncmp(s, "udp/", 4) != 0) || !number(s + 4, &n) || n == 0 || n > 65535)
        return false;
    *out = (struct port){ .proto = tcp ? FW_TCP : FW_UDP, .port = (uint16_t)n };
    return true;
}

int firewall_write(const char *line)
{
    char text[512], *tok[PORTS_MAX + 1];
    struct port list[PORTS_MAX];
    int nt = 0;
    size_t len = strlen(line);
    if (len >= sizeof(text))
        return -EINVAL;
    memcpy(text, line, len + 1);
    for (char *p = text; *p != '\0';)
    {
        while (*p == ' ' || *p == '\n')
            *p++ = '\0';
        if (*p == '\0')
            break;
        if (nt == PORTS_MAX + 1)
            return -ENOSPC;
        tok[nt++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\n')
            p++;
    }
    if (nt == 0)
        return -EINVAL;

    bool services = strcmp(tok[0], "services") == 0, allow = strcmp(tok[0], "allow") == 0, remove = strcmp(tok[0], "remove") == 0;
    bool deny_out = strcmp(tok[0], "deny-out") == 0, allow_out = strcmp(tok[0], "allow-out") == 0;
    int err = 0;
    if (services || ((allow || remove) && nt == 2))
    {
        for (int i = 1; i < nt; i++)
        {
            if (!parse_port(tok[i], &list[i - 1]))
                return -EINVAL;
            list[i - 1].service = services;
        }
        uint64_t flags = spin_lock_irqsave(&lock);
        for (int i = 0; i < PORTS_MAX; i++)
            if (services ? ports[i].service : !ports[i].service && ports[i].proto == list[0].proto && ports[i].port == list[0].port)
                ports[i] = (struct port){ 0 };
        for (int k = 0; k < nt - 1 && !remove; k++)
        {
            int i = 0;
            while (i < PORTS_MAX && ports[i].proto != 0)
                i++;
            if (i == PORTS_MAX)
                err = -ENOSPC;
            else
                ports[i] = list[k];
        }
        spin_unlock_irqrestore(&lock, flags);
        return err;
    }
    if (strcmp(tok[0], "inbound") == 0 && nt == 2 && (strcmp(tok[1], "on") == 0 || strcmp(tok[1], "off") == 0))
    {
        uint64_t flags = spin_lock_irqsave(&lock);
        inbound_off = tok[1][1] == 'f';
        spin_unlock_irqrestore(&lock, flags);
        return 0;
    }
    struct out_rule r = { .used = true };
    if (!(deny_out || allow_out) || nt != 3)
        return -EINVAL;
    if (strcmp(tok[1], "exe") == 0 && tok[2][0] == '/' && strlen(tok[2]) < sizeof(r.exe))
        memcpy(r.exe, tok[2], strlen(tok[2]) + 1);
    else if (strcmp(tok[1], "uid") != 0 || !number(tok[2], &r.uid))
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&lock);
    int spare = -1;
    for (int i = 0; i < OUT_MAX; i++)
    {
        if (outs[i].used && outs[i].uid == r.uid && strcmp(outs[i].exe, r.exe) == 0)
            outs[i].used = false;
        if (!outs[i].used)
            spare = i;
    }
    if (deny_out && spare < 0)
        err = -ENOSPC;
    else if (deny_out)
        outs[spare] = r;
    spin_unlock_irqrestore(&lock, flags);
    return err;
}

size_t firewall_format(char *buf, size_t size)
{
    size_t n = 0;
#define ADD(...) (n += ksnprintf(buf + (n < size ? n : size), n < size ? size - n : 0, __VA_ARGS__))
    uint64_t flags = spin_lock_irqsave(&lock);
    ADD("inbound %s\n", inbound_off ? "off" : "on");
    for (int i = 0; i < PORTS_MAX; i++)
        if (ports[i].proto != 0)
            ADD("%s %s/%u\n", ports[i].service ? "service" : "allow", ports[i].proto == FW_TCP ? "tcp" : "udp", ports[i].port);
    for (int i = 0; i < OUT_MAX; i++)
        if (outs[i].used && outs[i].exe[0] != '\0')
            ADD("deny-out exe %s\n", outs[i].exe);
        else if (outs[i].used)
            ADD("deny-out uid %u\n", outs[i].uid);
    ADD("refused in %lu out %lu\n", refused_in, refused_out);
#undef ADD
    spin_unlock_irqrestore(&lock, flags);
    return n;
}
