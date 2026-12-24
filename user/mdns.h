// M43: who offers a service on this network (DNS-SD over multicast DNS, RFC 6762 and 6763). A one-shot question: it is asked from an
// ordinary port, so whoever has an answer sends it to us alone, and there is no group to join; the firewall lets those answers in.
// shortcut: IPv4, on the default card, and nothing of ours is announced; a responder when this machine offers something (M57a)
#pragma once
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct mdns_found { char name[64], host[128], address[16], txt[512]; int port; }; // txt: "key=value\n" lines; port 0: not all is known

// a DNS name at *at in the message, as text; *at moves past it. The first label may have dots and spaces: it is the printer's name
static inline bool mdns_name(const uint8_t *m, size_t len, size_t *at, char *out, size_t size, size_t *first)
{
    size_t p = *at, n = 0;
    bool jumped = false;
    for (int hops = 0; hops < 32;)
    {
        if (p >= len)
            return false;
        uint8_t c = m[p];
        if (c >= 0xC0)
        {
            if (p + 1 >= len)
                return false;
            if (!jumped)
                *at = p + 2;
            jumped = true, hops++;
            p = (size_t)(c & 63) << 8 | m[p + 1];
            continue;
        }
        if (c == 0)
        {
            if (!jumped)
                *at = p + 1;
            out[n] = '\0';
            return true;
        }
        if (c > 63 || p + 1 + c > len || n + c + 2 > size)
            return false;
        if (n > 0)
            out[n++] = '.';
        for (int i = 0; i < c; i++)
            out[n++] = m[p + 1 + i] < ' ' ? '?' : (char)m[p + 1 + i];
        if (first != NULL && *first == 0)
            *first = n;
        p += 1u + c;
    }
    return false;
}

// takes what an answer says into out[0..n); returns the new n
static inline int mdns_take(const uint8_t *m, size_t len, const char *service, struct mdns_found *out, int n, int max)
{
    if (len < 12 || !(m[2] & 0x80))
        return n;
    size_t start = 12;
    char name[256], to[256];
    for (int q = m[4] << 8 | m[5]; q > 0; q--)
    {
        if (!mdns_name(m, len, &start, name, sizeof(name), NULL))
            return n;
        start += 4;
    }
    int records = (m[6] << 8 | m[7]) + (m[8] << 8 | m[9]) + (m[10] << 8 | m[11]);
    for (int pass = 0; pass < 3; pass++) // who there is, then where and what, then the hosts' addresses: they come in any order
    {
        size_t at = start;
        for (int r = 0; r < records; r++)
        {
            if (!mdns_name(m, len, &at, name, sizeof(name), NULL) || at + 10 > len)
                return n;
            int type = m[at] << 8 | m[at + 1];
            size_t data = at + 10, dlen = (size_t)(m[at + 8] << 8 | m[at + 9]), p = data, first = 0;
            at = data + dlen;
            if (at > len)
                return n;
            if (pass == 0 && type == 12 && strcasecmp(name, service) == 0 && mdns_name(m, len, &p, to, sizeof(to), &first) && first < sizeof(out->name))
            {
                int i = 0;
                to[first] = '\0';
                while (i < n && strcmp(out[i].name, to) != 0)
                    i++;
                if (i == n && n < max)
                    memset(&out[n], 0, sizeof(*out)), strcpy(out[n++].name, to);
            }
            for (int i = 0; pass == 1 && i < n; i++)
            {
                size_t k = strlen(out[i].name);
                if (strncmp(name, out[i].name, k) != 0 || name[k] != '.' || strcasecmp(name + k + 1, service) != 0)
                    continue;
                p = data + 6;
                if (type == 33 && dlen > 6 && mdns_name(m, len, &p, to, sizeof(to), NULL) && strlen(to) < sizeof(out->host))
                    strcpy(out[i].host, to), out[i].port = m[data + 4] << 8 | m[data + 5];
                if (type == 16)
                    for (size_t t = data, o = 0; t < data + dlen && t + 1 + m[t] <= data + dlen && o + m[t] + 2u < sizeof(out->txt); t += 1u + m[t])
                        o += (size_t)snprintf(out[i].txt + o, sizeof(out->txt) - o, "%.*s\n", m[t], (const char *)m + t + 1);
            }
            for (int i = 0; pass == 2 && type == 1 && dlen == 4 && i < n; i++)
                if (strcasecmp(name, out[i].host) == 0)
                    snprintf(out[i].address, sizeof(out->address), "%u.%u.%u.%u", m[data], m[data + 1], m[data + 2], m[data + 3]);
        }
    }
    return n;
}

static inline size_t mdns_question(uint8_t *m, const char *name, size_t first, int type)
{
    memset(m, 0, 12);
    m[5] = 1;
    size_t n = 12;
    const char *p = name;
    while (*p)
    {
        size_t l = p == name && first ? first : strcspn(p, ".");
        m[n++] = (uint8_t)l;
        memcpy(m + n, p, l);
        n += l;
        p += l + (p[l] == '.');
    }
    memcpy(m + n, (uint8_t[]){ 0, 0, (uint8_t)type, 0x80, 1 }, 5); // class IN, and the answer to us alone, please
    return n + 5;
}

// service: "_ipp._tcp.local". Waits ms, asking again for what is missing; how many were found. $MDNS_SERVER, "127.0.0.1:5354", is asked
// instead of everybody (make test)
static inline int mdns_browse(const char *service, struct mdns_found *out, int max, int ms)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), n = 0;
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(5353) };
    const char *other = getenv("MDNS_SERVER");
    char address[32];
    snprintf(address, sizeof(address), "%s", other ? other : "224.0.0.251");
    char *colon = strchr(address, ':');
    if (colon)
        *colon = '\0', to.sin_port = htons((uint16_t)atoi(colon + 1));
    inet_pton(AF_INET, address, &to.sin_addr);
    if (s < 0)
        return 0;
    for (int part = 0; part < 4; part++)
    {
        uint8_t m[9000], q[400];
        if (part < 2) // a packet may be lost
            sendto(s, q, mdns_question(q, service, 0, 12), 0, (struct sockaddr *)&to, sizeof(to));
        for (int i = 0; part > 0 && i < n; i++)
        {
            char name[256];
            snprintf(name, sizeof(name), "%s.%s", out[i].name, service);
            if (out[i].port == 0)
                sendto(s, q, mdns_question(q, name, strlen(out[i].name), 255), 0, (struct sockaddr *)&to, sizeof(to));
            else if (out[i].address[0] == '\0')
                sendto(s, q, mdns_question(q, out[i].host, 0, 1), 0, (struct sockaddr *)&to, sizeof(to));
        }
        struct timespec from, now;
        clock_gettime(CLOCK_MONOTONIC, &from);
        for (;;)
        {
            clock_gettime(CLOCK_MONOTONIC, &now);
            long left = ms / 4 - ((now.tv_sec - from.tv_sec) * 1000 + (now.tv_nsec - from.tv_nsec) / 1000000);
            struct pollfd p = { .fd = s, .events = POLLIN };
            if (left <= 0 || poll(&p, 1, (int)left) <= 0)
                break;
            ssize_t len = recv(s, m, sizeof(m), 0);
            if (len > 0)
                n = mdns_take(m, (size_t)len, service, out, n, max);
        }
    }
    close(s);
    return n;
}

static inline bool mdns_txt(const struct mdns_found *f, const char *key, char *out, size_t size) // key's value, "" if it isn't there
{
    size_t k = strlen(key);
    out[0] = '\0';
    for (const char *p = f->txt; *p; p += strcspn(p, "\n"), p += *p == '\n')
        if (strncasecmp(p, key, k) == 0 && p[k] == '=')
            return snprintf(out, size, "%.*s", (int)strcspn(p + k + 1, "\n"), p + k + 1), true;
    return false;
}
