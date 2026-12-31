// Sockets as files, on lwIP's socket API. Every lwIP socket is non-blocking, so lwIP never
// sleeps for long inside a call: its waits can't be cut short by a signal. When a call would
// block, the socket waits here instead, in poll slices, checking for signals between them.
#include <stdint.h>
#include <stdbool.h>
#include "core/group.h"
#include "net/container.h"
#include "net/firewall.h"
#include "net/socket.h" // before lwIP's header, which skips the O_ flags syscall.h already has
#include "lwip/api.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/priv/sockets_priv.h"
#include "core/kprintf.h"
#include "fs/epoll.h"
#include "core/syscall_impl.h"
#include "core/process.h"
#include "core/sched.h"
#include "drivers/timer.h"
#include "mm/heap.h"

#define SLICE_MS 100 // how long a blocked call may take to notice a signal

// M56: who has each of lwIP's sockets: whoever opened, bound or accepted it last
static struct owner { bool used, listening; uint8_t kind; uint32_t uid; int64_t pid; char exe[64]; } owners[MEMP_NUM_NETCONN];
static spinlock_t owners_lock = SPINLOCK_INIT;

static void own(int s, int kind, bool listening)
{
    struct process *p = thread_current_process();
    struct owner o = { .used = true, .listening = listening, .kind = (uint8_t)kind, .uid = current_cred()->euid, .pid = p->pid };
    memcpy(o.exe, p->name, sizeof(o.exe));
    uint64_t flags = spin_lock_irqsave(&owners_lock);
    if (kind == 0)
        o.kind = owners[s].kind;
    owners[s] = o;
    spin_unlock_irqrestore(&owners_lock, flags);
}

static int sock(struct file *f)
{
    return (int)(intptr_t)f->priv;
}

static int64_t lwip_error(void)
{
    return -(int64_t)errno; // lwIP's errno is per thread (port/arch/cc.h), with Linux's numbers
}

static bool nonblocking(struct file *f, uint64_t flags)
{
    return (flags & SYS_MSG_DONTWAIT) || (f->flags & SYS_SOCK_NONBLOCK);
}

// the user's address as lwIP's (either family); *len is the size lwIP takes
static int64_t to_lwip(const union sys_sockaddr *in, struct sockaddr_storage *out, socklen_t *len)
{
    memset(out, 0, sizeof(*out));
    if (in->family == SYS_AF_INET)
    {
        struct sockaddr_in *a = (struct sockaddr_in *)out;
        *a = (struct sockaddr_in){ .sin_len = sizeof(*a), .sin_family = AF_INET, .sin_port = in->in.port };
        a->sin_addr.s_addr = in->in.addr;
        *len = sizeof(*a);
        return 0;
    }
    if (in->family != SYS_AF_INET6)
        return -EAFNOSUPPORT;
    struct sockaddr_in6 *a = (struct sockaddr_in6 *)out;
    *a = (struct sockaddr_in6){ .sin6_len = sizeof(*a), .sin6_family = AF_INET6, .sin6_port = in->in6.port,
                                .sin6_flowinfo = in->in6.flowinfo, .sin6_scope_id = in->in6.scope_id };
    memcpy(&a->sin6_addr, in->in6.addr, 16);
    *len = sizeof(*a);
    return 0;
}

static void from_lwip(const struct sockaddr_storage *in, union sys_sockaddr *out)
{
    memset(out, 0, sizeof(*out));
    if (in->ss_family == AF_INET6)
    {
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)in;
        out->in6 = (struct sys_sockaddr_in6){ .family = SYS_AF_INET6, .port = a->sin6_port, .flowinfo = a->sin6_flowinfo,
                                              .scope_id = a->sin6_scope_id };
        memcpy(out->in6.addr, &a->sin6_addr, 16);
        return;
    }
    const struct sockaddr_in *a = (const struct sockaddr_in *)in;
    out->in = (struct sys_sockaddr_in){ .family = SYS_AF_INET, .port = a->sin_port, .addr = a->sin_addr.s_addr };
}

// ---- a container's address (M60a, net/container.h) ----

static uint32_t own_address(void)
{
    return group_address(thread_current_process()->group);
}

// is addr one of this machine's
static bool local_address(uint32_t addr)
{
    bool found = (addr & 0xFF) == 127;
    struct netif *n;
    LOCK_TCPIP_CORE();
    NETIF_FOREACH(n)
        found |= addr != 0 && ip4_addr_get_u32(netif_ip4_addr(n)) == addr;
    UNLOCK_TCPIP_CORE();
    return found;
}

// A socket about to reach a: in a container "localhost" is the container itself, and what it says to another address here comes
// from its own; out in the world it goes by the card's (who asks from there finds no way in, as behind NAT). The system speaks
// to containers as the gateway.
static int64_t set_source(int s, struct sockaddr_storage *a)
{
    uint32_t own = own_address();
    struct sockaddr_in *to = (struct sockaddr_in *)a;
    if (own == 0 && (a->ss_family != AF_INET || !container_net_address(to->sin_addr.s_addr)))
        return 0;
    if (a->ss_family != AF_INET)
        return -EAFNOSUPPORT;
    if (own != 0 && (to->sin_addr.s_addr == 0 || (to->sin_addr.s_addr & 0xFF) == 127))
        to->sin_addr.s_addr = own;
    bool here = local_address(to->sin_addr.s_addr);
    uint32_t source = !here ? 0 : own != 0 ? own : CONTAINER_GATEWAY;
    struct netconn *c = lwip_socket_dbg_get_socket(s)->conn;
    int64_t err = 0;
    LOCK_TCPIP_CORE();
    bool tcp = NETCONNTYPE_GROUP(c->type) == NETCONN_TCP;
    struct ip_pcb *pcb = c->pcb.ip;
    uint32_t now = pcb != NULL && IP_IS_V4_VAL(pcb->local_ip) ? ip4_addr_get_u32(ip_2_ip4(&pcb->local_ip)) : 0;
    if (pcb == NULL || (tcp && c->pcb.tcp->state != CLOSED) || now == source || (own == 0 && now != 0))
        ; // connected, as it should be, or the system's socket is bound to an address of its choice
    else if (!tcp && !here && c->pcb.udp->local_port != 0)
    {
        // a port of the container's own is not the system's: outside it is another, as NAT would have it
        ip_addr_t any = IPADDR4_INIT(0);
        err = udp_bind(c->pcb.udp, &any, 0) == ERR_OK ? 0 : -EADDRINUSE;
    }
    else
        ip_addr_set_ip4_u32(&pcb->local_ip, source);
    UNLOCK_TCPIP_CORE();
    return err;
}

static bool may_send(const struct sockaddr_storage *a)
{
    bool v6 = a->ss_family == AF_INET6;
    return firewall_out(current_cred()->euid, thread_current_process()->name, v6,
                        v6 ? (const void *)&((const struct sockaddr_in6 *)a)->sin6_addr : (const void *)&((const struct sockaddr_in *)a)->sin_addr);
}

// a datagram left socket s: its answers may come in
static void sent(int s, const struct sockaddr_storage *to)
{
    struct sockaddr_storage local, peer;
    socklen_t n = sizeof(local), pn = sizeof(peer);
    if (owners[s].kind != SOCK_DGRAM || lwip_getsockname(s, (struct sockaddr *)&local, &n) < 0
        || (to == NULL && lwip_getpeername(s, (struct sockaddr *)&peer, &pn) < 0))
        return;
    to = to != NULL ? to : &peer;
    bool v6 = to->ss_family == AF_INET6; // the port is in the same place in both
    firewall_sent(v6, v6 ? (const void *)&((const struct sockaddr_in6 *)to)->sin6_addr : (const void *)&((const struct sockaddr_in *)to)->sin_addr,
                  lwip_ntohs(((const struct sockaddr_in *)to)->sin_port), lwip_ntohs(((const struct sockaddr_in *)&local)->sin_port));
}

// Waits until socket s has one of events (lwIP's POLL bits), or -EINTR.
static int64_t wait_ready(int s, short events)
{
    struct pollfd p = { .fd = s, .events = events };
    while (lwip_poll(&p, 1, SLICE_MS) == 0)
        if (signal_pending())
            return -EINTR;
    return 0;
}

static int64_t sock_read(struct file *f, void *buf, uint64_t len)
{
    return socket_recvfrom(f, buf, len, 0, NULL);
}

static int64_t sock_write(struct file *f, const void *buf, uint64_t len)
{
    return socket_sendto(f, buf, len, 0, NULL);
}

static void sock_close(struct file *f)
{
    owners[sock(f)].used = false; // before lwIP can give the number away again
    lwip_close(sock(f));
}

// What poll(2) needs from lwIP's socket, read directly: lwip_poll looks through every socket it is given, for each wait
static int16_t sock_poll(struct file *f, int16_t events)
{
    struct lwip_sock *k = lwip_socket_dbg_get_socket(sock(f));
    if (k == NULL)
        return SYS_POLLNVAL;
    SYS_ARCH_DECL_PROTECT(lev);
    SYS_ARCH_PROTECT(lev);
    int16_t r = (int16_t)((k->lastdata.pbuf != NULL || k->rcvevent > 0 ? events & SYS_POLLIN : 0) | (k->sendevent != 0 ? events & SYS_POLLOUT : 0)
                          | (k->errevent != 0 ? SYS_POLLERR : 0));
    SYS_ARCH_UNPROTECT(lev);
    return r;
}

static uint64_t poll_bit(int s) { return 2ULL << (s % 63); } // bit 0 is for everything else (fs/file.h)

static netconn_callback lwip_event; // what lwIP's socket layer does with a connection's events

// ... and after it: who polls hears of a socket that became ready, not of each packet
static void on_event(struct netconn *conn, enum netconn_evt evt, u16_t len)
{
    struct lwip_sock *k = conn->callback_arg.socket >= 0 ? lwip_socket_dbg_get_socket(conn->callback_arg.socket) : NULL;
    if (k != NULL && k->conn != conn) // netconn_delete tells of the close again, when the number may be another connection's
        return;
    bool could_send = k != NULL && k->sendevent != 0;
    lwip_event(conn, evt, len);
    if (k != NULL && (evt == NETCONN_EVT_ERROR || (evt == NETCONN_EVT_SENDPLUS && !could_send) || (evt == NETCONN_EVT_RCVPLUS && k->rcvevent <= 1)))
    {
        epoll_socket_event(conn->callback_arg.socket);
        poll_notify_mask(poll_bit(conn->callback_arg.socket));
    }
}

static int64_t sock_ioctl(struct file *f, uint64_t request, uint64_t arg)
{
    int n = 0;
    if (request != SYS_FIONREAD)
        return -ENOTTY;
    return lwip_ioctl(sock(f), FIONREAD, &n) != 0 ? lwip_error() : copy_to_user(arg, &n, sizeof(n)) < 0 ? -EFAULT : 0;
}

static const struct file_ops socket_ops = { .read = sock_read, .write = sock_write, .close = sock_close, .poll = sock_poll, .ioctl = sock_ioctl };

static struct file *wrap(int s, bool nonblock)
{
    int on = 1;
    lwip_ioctl(s, FIONBIO, &on);
    struct file *f = file_alloc(&socket_ops, SYS_STAT_SOCKET);
    f->priv = (void *)(intptr_t)s;
    f->flags |= nonblock ? SYS_SOCK_NONBLOCK : 0;
    return f;
}

struct file *socket_open(int64_t domain, int64_t type, int64_t protocol, int64_t *err)
{
    int64_t kind = type & ~(int64_t)(SYS_SOCK_NONBLOCK | SYS_SOCK_CLOEXEC);
    *err = 0;
    if (domain != SYS_AF_INET && domain != SYS_AF_INET6)
        *err = -EAFNOSUPPORT;
    else if ((kind != SOCK_STREAM && kind != SOCK_DGRAM && kind != SOCK_RAW) || protocol < 0 || protocol > 255)
        *err = -EINVAL;
    else if (domain == SYS_AF_INET6 && own_address() != 0)
        *err = -EAFNOSUPPORT; // a container's address is an IPv4 one
    else if (kind == SOCK_RAW && (current_cred()->euid != 0 || thread_current_process()->own_root))
        *err = -EPERM; // raw sockets can forge packets: root only (so ping is too)
    if (*err < 0)
        return NULL;

    int s = lwip_socket(domain == SYS_AF_INET6 ? AF_INET6 : AF_INET, (int)kind, (int)protocol);
    if (s < 0)
    {
        *err = lwip_error();
        return NULL;
    }
    own(s, (int)kind, false);
    struct netconn *conn = lwip_socket_dbg_get_socket(s)->conn;
    lwip_event = conn->callback; // always the same one
    conn->callback = on_event;   // a listening socket's connections get it too
    return wrap(s, type & SYS_SOCK_NONBLOCK);
}

int64_t socket_connect(struct file *f, const union sys_sockaddr *addr)
{
    struct sockaddr_storage a;
    socklen_t al;
    int64_t e = to_lwip(addr, &a, &al);
    if (e < 0)
        return e;

    if (!may_send(&a))
        return -EACCES;
    int s = sock(f);
    if ((e = set_source(s, &a)) < 0)
        return e;
    if (lwip_connect(s, (struct sockaddr *)&a, al) == 0)
        return 0;
    if (errno != EINPROGRESS || nonblocking(f, 0))
        return lwip_error();

    // TCP: wait for the handshake, which goes on if a signal ends the wait (as on Linux)
    if ((e = wait_ready(s, POLLOUT)) < 0)
        return e;
    int so_error = 0;
    socklen_t n = sizeof(so_error);
    lwip_getsockopt(s, SOL_SOCKET, SO_ERROR, &so_error, &n);
    return -(int64_t)so_error;
}

int64_t socket_bind(struct file *f, const union sys_sockaddr *addr)
{
    struct sockaddr_storage a;
    socklen_t al;
    int64_t e = to_lwip(addr, &a, &al);
    if (e < 0)
        return e;
    uint16_t port = lwip_ntohs(((struct sockaddr_in *)&a)->sin_port);
    if (port != 0 && port < 1024 && current_cred()->euid != 0)
        return -EACCES; // no user's program poses as a system service; vsvc's socket= hands such a port to one
    uint32_t own_addr = own_address(), *in = &((struct sockaddr_in *)&a)->sin_addr.s_addr;
    if (own_addr != 0)
    {
        if (a.ss_family != AF_INET)
            return -EAFNOSUPPORT;
        if (*in != 0 && *in != own_addr && (*in & 0xFF) != 127)
            return -EADDRNOTAVAIL;
        *in = own_addr; // shortcut: its 127.0.0.1 is its address too, so other containers reach what listens there
    }
    own(sock(f), 0, false);
    return lwip_bind(sock(f), (struct sockaddr *)&a, al) == 0 ? 0 : lwip_error();
}

int64_t socket_listen(struct file *f, int64_t backlog)
{
    if (own_address() != 0) // not bound yet: at its own address then, not the system's
    {
        union sys_sockaddr at;
        int64_t e = socket_name(f, false, &at);
        if (e == 0 && at.in.port == 0)
            e = socket_bind(f, &(union sys_sockaddr){ .in = { .family = SYS_AF_INET } });
        if (e < 0)
            return e;
    }
    backlog = backlog < 1 ? 1 : backlog > 255 ? 255 : backlog; // lwIP keeps it in a byte
    if (lwip_listen(sock(f), (int)backlog) != 0)
        return lwip_error();
    own(sock(f), 0, true);
    return 0;
}

// Linux's option numbers to lwIP's. The options lwIP does not have are accepted and ignored (shortcut).
int64_t socket_option(struct file *f, bool set, int level, int name, void *val, uint32_t *len)
{
    int lwip_level, lwip_name;
    if (level == 1) // SOL_SOCKET
    {
        lwip_level = SOL_SOCKET;
        switch (name)
        {
            case 2:  lwip_name = SO_REUSEADDR; break;
            case 3:  lwip_name = SO_TYPE; break;
            case 4:  lwip_name = SO_ERROR; break;
            case 6:  lwip_name = SO_BROADCAST; break;
            case 7:  lwip_name = SO_SNDBUF; break;
            case 8: // SO_RCVBUF: a hint. lwIP would drop the datagrams above it, however small it is
                if (!set && *len >= 4)
                    memcpy(val, &(int32_t){ TCP_WND }, *len = 4);
                return 0;
            case 9:  lwip_name = SO_KEEPALIVE; break;
            default: lwip_name = -1;
        }
    }
    else if (level == 6) // IPPROTO_TCP
    {
        lwip_level = IPPROTO_TCP;
        switch (name)
        {
            case 1:  lwip_name = TCP_NODELAY; break;
            case 4:  lwip_name = TCP_KEEPIDLE; break;
            case 5:  lwip_name = TCP_KEEPINTVL; break;
            case 6:  lwip_name = TCP_KEEPCNT; break;
            default: lwip_name = -1;
        }
    }
    // hints, and errors read separately (glibc's DNS lookups insist on IP_RECVERR): IP_TOS, IP_MTU_DISCOVER, IP_RECVERR and IPv6's
    else if ((level == 0 && (name == 1 || name == 10 || name == 11)) || (level == 41 && (name == 23 || name == 25 || name == 67)))
        lwip_level = lwip_name = -1;
    else
        return -ENOPROTOOPT;
    if (lwip_name < 0)
    {
        if (!set && *len >= 4)
            memset(val, 0, *len = 4);
        return 0;
    }
    int r;
    if (set)
        r = *len >= 4 ? lwip_setsockopt(sock(f), lwip_level, lwip_name, val, 4) : (errno = EINVAL, -1);
    else
    {
        socklen_t n = *len < 4 ? *len : 4;
        r = lwip_getsockopt(sock(f), lwip_level, lwip_name, val, &n);
        *len = n;
    }
    if (r != 0 && errno == ENOPROTOOPT && set)
        return 0; // lwIP was built without it
    return r == 0 ? 0 : lwip_error();
}

struct file *socket_accept(struct file *f, union sys_sockaddr *peer, int64_t *err)
{
    for (;;)
    {
        struct sockaddr_storage a;
        socklen_t n = sizeof(a);
        int s = lwip_accept(sock(f), (struct sockaddr *)&a, &n);
        if (s >= 0)
        {
            from_lwip(&a, peer);
            own(s, SOCK_STREAM, false);
            return wrap(s, false);
        }
        *err = lwip_error();
        if (*err != -EAGAIN || nonblocking(f, 0))
            return NULL;
        if ((*err = wait_ready(sock(f), POLLIN)) < 0)
            return NULL;
    }
}

int64_t socket_sendto(struct file *f, const void *buf, uint64_t len, uint64_t flags, const union sys_sockaddr *to)
{
    if (flags & ~(uint64_t)(SYS_MSG_DONTWAIT | SYS_MSG_NOSIGNAL))
        return -EOPNOTSUPP;
    struct sockaddr_storage a;
    socklen_t al = 0;
    int64_t e = to != NULL ? to_lwip(to, &a, &al) : 0;
    if (e < 0)
        return e;

    if (to != NULL && !may_send(&a))
        return -EACCES;
    int s = sock(f);
    if (to != NULL && (e = set_source(s, &a)) < 0)
        return e;
    uint64_t done = 0;
    do // a stream may take several calls; a datagram always goes in one
    {
        uint64_t chunk = len - done < INT_MAX ? len - done : INT_MAX;
        int n = lwip_sendto(s, (const char *)buf + done, chunk, 0,
                            to != NULL ? (struct sockaddr *)&a : NULL, al);
        if (n >= 0)
        {
            done += n;
            sent(s, to != NULL ? &a : NULL);
            continue;
        }
        e = lwip_error();
        if (e != -EAGAIN || nonblocking(f, flags) || (e = wait_ready(s, POLLOUT)) < 0)
        {
            if (done == 0 && e == -EPIPE && !(flags & SYS_MSG_NOSIGNAL))
                process_kill(thread_current_process()->pid, SIGPIPE);
            return done > 0 ? (int64_t)done : e;
        }
    } while (done < len);
    return done;
}

int64_t socket_recvfrom(struct file *f, void *buf, uint64_t len, uint64_t flags, union sys_sockaddr *from)
{
    if (flags & ~(uint64_t)(SYS_MSG_DONTWAIT | SYS_MSG_PEEK))
        return -EOPNOTSUPP;
    int s = sock(f);
    for (;;)
    {
        struct sockaddr_storage a;
        socklen_t n = sizeof(a);
        int r = lwip_recvfrom(s, buf, len < INT_MAX ? len : INT_MAX, flags & SYS_MSG_PEEK ? MSG_PEEK : 0,
                              (struct sockaddr *)&a, &n);
        if (r >= 0)
        {
            if (from != NULL)
                from_lwip(&a, from);
            return r;
        }
        int64_t e = lwip_error();
        if (e != -EAGAIN || nonblocking(f, flags) || (e = wait_ready(s, POLLIN)) < 0)
            return e;
    }
}

bool socket_is_stream(struct file *f)
{
    return owners[sock(f)].kind == SOCK_STREAM;
}

int64_t socket_shutdown(struct file *f, int64_t how)
{
    if (how < 0 || how > 2)
        return -EINVAL;
    return lwip_shutdown(sock(f), (int)how) == 0 ? 0 : lwip_error();
}

int64_t socket_name(struct file *f, bool peer, union sys_sockaddr *out)
{
    struct sockaddr_storage a;
    socklen_t n = sizeof(a);
    int r = peer ? lwip_getpeername(sock(f), (struct sockaddr *)&a, &n)
                 : lwip_getsockname(sock(f), (struct sockaddr *)&a, &n);
    if (r < 0)
        return lwip_error();
    from_lwip(&a, out);
    return 0;
}

int64_t socket_poll(struct file *const files[], struct sys_pollfd *fds, uint64_t n, int64_t timeout_ms)
{
    uint64_t mask = 0;
    for (uint64_t i = 0; i < n; i++)
        if (fds[i].fd >= 0 && files[i] != NULL) // an epoll in it may hold any socket
            mask |= files[i]->ops == &socket_ops ? poll_bit(sock(files[i])) : files[i]->type == SYS_STAT_EPOLL ? ~0ULL : 1;

    struct poller me;
    poll_begin(&me, mask, NULL);
    uint64_t deadline = timeout_ms < 0 ? UINT64_MAX : timer_ns() + (uint64_t)timeout_ms * 1000000;
    int64_t ready;
    for (;;)
    {
        ready = 0;
        for (uint64_t i = 0; i < n; i++)
        {
            struct file *f = files[i];
            fds[i].revents = fds[i].fd < 0 ? 0 : f == NULL ? SYS_POLLNVAL
                           : f->ops->poll != NULL ? f->ops->poll(f, fds[i].events)
                           : fds[i].events & (SYS_POLLIN | SYS_POLLOUT); // regular files and most devices never block
            ready += fds[i].revents != 0;
        }
        uint64_t now = timer_ns();
        if (ready > 0 || now >= deadline)
            break;
        if (signal_pending())
        {
            ready = -EINTR;
            break;
        }
        poll_sleep(&me, deadline - now >= SLICE_MS * 1000000ULL ? now + SLICE_MS * 1000000ULL : deadline);
    }
    poll_end(&me);
    return ready;
}

size_t socket_format(char *buf, size_t size)
{
    size_t n = 0;
    if (size > 0)
        buf[0] = '\0';
    for (int s = 0; s < MEMP_NUM_NETCONN; s++)
    {
        uint64_t flags = spin_lock_irqsave(&owners_lock);
        struct owner o = owners[s];
        spin_unlock_irqrestore(&owners_lock, flags);
        struct sockaddr_storage a;
        socklen_t len = sizeof(a);
        if (!o.used || (o.kind != SOCK_STREAM && o.kind != SOCK_DGRAM) || lwip_getsockname(s, (struct sockaddr *)&a, &len) < 0)
            continue;
        uint16_t port = lwip_ntohs(((struct sockaddr_in *)&a)->sin_port);
        if (port == 0)
            continue;
        char addr[48];
        bool v6 = a.ss_family == AF_INET6, tcp = o.kind == SOCK_STREAM, loop;
        if (v6)
        {
            const struct in6_addr *in = &((struct sockaddr_in6 *)&a)->sin6_addr;
            lwip_inet_ntop(AF_INET6, in, addr, sizeof(addr));
            loop = strcmp(addr, "::1") == 0;
        }
        else
        {
            lwip_inet_ntop(AF_INET, &((struct sockaddr_in *)&a)->sin_addr, addr, sizeof(addr));
            loop = strncmp(addr, "127.", 4) == 0 || container_net_address(((struct sockaddr_in *)&a)->sin_addr.s_addr);
        }
        const char *reach = tcp && !o.listening ? "-" : loop ? "local" : firewall_port_open(tcp ? FW_TCP : FW_UDP, port) ? "open" : "closed";
        n += ksnprintf(buf + (n < size ? n : size), n < size ? size - n : 0, "%s %s %s%s%s:%u uid %u pid %ld %s %s\n", tcp ? "tcp" : "udp",
                       !tcp ? "-" : o.listening ? "listen" : "connected", v6 ? "[" : "", addr, v6 ? "]" : "", port, o.uid, o.pid, reach, o.exe);
    }
    return n;
}

int socket_number(struct file *f)
{
    return f->ops == &socket_ops ? sock(f) : -1;
}
