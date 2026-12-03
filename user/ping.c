// ping [-c count] host: sends ICMP echo requests from a raw socket, one a second, and prints the
// replies. Exits 0 if every request got a reply within a second.
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define ICMP_ECHO_REPLY   0
#define ICMP_ECHO_REQUEST 8
#define PACKET_SIZE       64 // 8 bytes of ICMP header, 56 of data, as ping on Linux

static uint16_t checksum(const uint8_t *p, size_t len) // the Internet checksum, in network byte order
{
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2)
        sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (len % 2)
        sum += (uint32_t)p[len - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return htons((uint16_t)~sum);
}

static long ms_since(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

// waits up to a second for the reply to our request seq; 1 if it came
static int wait_reply(int s, uint16_t id, uint16_t seq, const struct timespec *sent, const char *addr)
{
    long left;
    while ((left = 1000 - ms_since(sent)) > 0)
    {
        struct pollfd p = { .fd = s, .events = POLLIN };
        if (poll(&p, 1, (int)left) <= 0)
            return 0;

        uint8_t buf[1500];
        ssize_t n = recv(s, buf, sizeof(buf), 0); // the IP packet, header first
        if (n < 20)
            continue;
        size_t ihl = (buf[0] & 0x0F) * 4;
        const uint8_t *icmp = buf + ihl;
        if ((size_t)n < ihl + 8 || icmp[0] != ICMP_ECHO_REPLY || (icmp[4] << 8 | icmp[5]) != id
            || (icmp[6] << 8 | icmp[7]) != seq)
            continue; // someone else's ICMP, or a request we see because we ping ourselves
        printf("%zu bytes from %s: icmp_seq=%u ttl=%u time=%ld ms\n", (size_t)n - ihl, addr, seq, buf[8], ms_since(sent));
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int count = 3;
    const char *host = NULL;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc)
            count = atoi(argv[++i]);
        else
            host = argv[i];
    }
    if (host == NULL || count < 1)
    {
        fprintf(stderr, "usage: ping [-c count] host\n");
        return 2;
    }

    struct addrinfo hints = { .ai_family = AF_INET }, *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0)
    {
        fprintf(stderr, "ping: unknown host %s\n", host);
        return 2;
    }
    struct sockaddr_in to = *(struct sockaddr_in *)res->ai_addr;
    freeaddrinfo(res);

    int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (s < 0)
    {
        perror("ping: socket");
        return 2;
    }

    char addr[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &to.sin_addr, addr, sizeof(addr));
    printf("PING %s (%s): %d data bytes\n", host, addr, PACKET_SIZE - 8);

    uint16_t id = (uint16_t)getpid();
    int received = 0;
    for (int seq = 1; seq <= count; seq++)
    {
        uint8_t pkt[PACKET_SIZE] = { ICMP_ECHO_REQUEST, 0, 0, 0, id >> 8, id & 0xFF, seq >> 8, seq & 0xFF };
        for (int i = 8; i < PACKET_SIZE; i++)
            pkt[i] = (uint8_t)i;
        uint16_t sum = checksum(pkt, sizeof(pkt));
        memcpy(pkt + 2, &sum, 2);

        struct timespec sent;
        clock_gettime(CLOCK_MONOTONIC, &sent);
        if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to)) < 0)
            perror("ping: sendto");
        else
            received += wait_reply(s, id, (uint16_t)seq, &sent, addr);

        long left = 1000 - ms_since(&sent);
        if (seq < count && left > 0)
            usleep(left * 1000);
    }

    printf("%d packets transmitted, %d received\n", count, received);
    return received == count ? 0 : 1;
}
