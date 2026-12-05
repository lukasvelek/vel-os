// ntpdate [server [port]]: sets the clock from an (S)NTP server (RFC 4330), pool.ntp.org by
// default. Root only (clock_settime). init runs it once at boot (M26f).
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#define NTP_UNIX_OFFSET 2208988800ULL // seconds from 1900 (NTP's epoch) to 1970

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return v;
}

static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 7; i >= 0; i--, v >>= 8)
        p[i] = (uint8_t)v;
}

// a timespec as an NTP timestamp (seconds since 1900, 32.32 fixed point)
static uint64_t to_ntp(const struct timespec *t)
{
    return (uint64_t)(t->tv_sec + NTP_UNIX_OFFSET) << 32 | (uint64_t)t->tv_nsec * (1ULL << 32) / 1000000000;
}

static int64_t ntp_to_ns(uint64_t ntp)
{
    return (int64_t)((ntp >> 32) - NTP_UNIX_OFFSET) * 1000000000 + (int64_t)((ntp & 0xFFFFFFFF) * 1000000000 >> 32);
}

int main(int argc, char **argv)
{
    const char *server = argc > 1 ? argv[1] : "pool.ntp.org", *port = argc > 2 ? argv[2] : "123";
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai;
    int e = getaddrinfo(server, port, &hints, &ai);
    if (e != 0)
    {
        fprintf(stderr, "ntpdate: %s: %s\n", server, gai_strerror(e));
        return 1;
    }
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0 || connect(s, ai->ai_addr, ai->ai_addrlen) < 0)
    {
        perror("ntpdate");
        return 1;
    }
    freeaddrinfo(ai);

    for (int attempt = 0; attempt < 3; attempt++)
    {
        uint8_t req[48] = { 0x23 }, rep[48]; // no leap warning, version 4, mode 3 (client)
        struct timespec sent, got;
        clock_gettime(CLOCK_REALTIME, &sent);
        uint64_t stamp = to_ntp(&sent);
        put64(req + 40, stamp); // the transmit timestamp, which the server echoes as the originate one
        struct timespec mono0, mono1;
        clock_gettime(CLOCK_MONOTONIC, &mono0);
        if (send(s, req, sizeof(req), 0) != sizeof(req))
            break;
        struct pollfd pfd = { .fd = s, .events = POLLIN };
        if (poll(&pfd, 1, 2000) <= 0)
            continue;
        ssize_t n = recv(s, rep, sizeof(rep), 0);
        clock_gettime(CLOCK_MONOTONIC, &mono1);
        // a server's answer (mode 4) to this request, from a synchronised server (stratum 1-15)
        if (n < 48 || (rep[0] & 7) != 4 || rep[1] == 0 || rep[1] > 15 || get64(rep + 24) != stamp)
            continue;
        int64_t rtt = (mono1.tv_sec - mono0.tv_sec) * 1000000000LL + (mono1.tv_nsec - mono0.tv_nsec);
        int64_t now = ntp_to_ns(get64(rep + 40)) + rtt / 2; // its transmit time, half the round trip ago
        got = (struct timespec){ .tv_sec = now / 1000000000, .tv_nsec = now % 1000000000 };
        if (clock_settime(CLOCK_REALTIME, &got) < 0)
        {
            perror("ntpdate: clock_settime");
            return 1;
        }
        int64_t local = sent.tv_sec * 1000000000LL + sent.tv_nsec + rtt; // our clock when the answer came
        printf("ntpdate: clock set from %s (it was %+lld s off)\n", server, (long long)((now - local) / 1000000000));
        return 0;
    }
    fprintf(stderr, "ntpdate: no answer from %s\n", server);
    return 1;
}
