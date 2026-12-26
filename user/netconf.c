// netconf (M32c): sets a network card's address through /proc/net/config, which only root may write, so it is setuid
// root like ping. `netconf en1 dhcp`, or `netconf en1 10.0.2.20/24 10.0.2.2 [10.0.2.3]` (address/prefix, gateway,
// DNS; without one, the server in use now). The kernel checks the numbers; any user may run it, as on a desktop whose
// owner sets the network. A fixed address is kept in /etc/network, a line a card by its MAC (its name, en1, follows the
// order the kernel finds the cards in), and `netconf load` (/etc/vsvc/network)
// sets it again at boot. `netconf` alone shows the cards.
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define KEPT "/etc/network"

static int set(const char *line)
{
    int fd = open("/proc/net/config", O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int r = write(fd, line, strlen(line)) < 0 ? -1 : 0, e = errno;
    close(fd);
    errno = e;
    return r;
}

static bool is_for(const char *line, const char *card)
{
    size_t n = strlen(card);
    return strncmp(line, card, n) == 0 && line[n] == ' ';
}

// the lines of KEPT, with this one in place of the card's (a card on DHCP needs none)
static int keep(const char *card, const char *line, bool dhcp)
{
    char tmp[64], old[160], mac[24] = "";
    FILE *cards = fopen("/proc/net/config", "re");
    while (cards && fgets(old, sizeof(old), cards))
        if (is_for(old, card))
            snprintf(mac, sizeof(mac), "%.*s", (int)strcspn(old + strlen(card) + 1, "\n"), old + strlen(card) + 1);
    if (cards)
        fclose(cards);
    if (mac[0] == '\0')
        return -1;
    snprintf(tmp, sizeof(tmp), KEPT ".%d", (int)getpid());
    umask(022); // not the caller's
    FILE *in = fopen(KEPT, "re"), *out = fopen(tmp, "we");
    if (out == NULL)
        return in ? fclose(in), -1 : -1;
    while (in && fgets(old, sizeof(old), in))
        if (!is_for(old, mac) && !is_for(old, card)) // by name: kept by an older netconf
            fputs(old, out);
    if (in)
        fclose(in);
    if (!dhcp)
        fprintf(out, "%s%s\n", mac, line + strlen(card));
    bool ok = fflush(out) == 0 && fsync(fileno(out)) == 0;
    ok = fclose(out) == 0 && ok;
    if (!ok || rename(tmp, KEPT) < 0)
        return unlink(tmp), -1;
    return 0;
}

static int load(void)
{
    char line[160];
    int bad = 0;
    FILE *f = fopen(KEPT, "re");
    while (f && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        if (line[0] == '\0' || line[0] == '#')
            continue;
        int r = set(line);
        for (int i = 0; i < 20 && r < 0 && errno == ENODEV; i++) // a USB card takes a moment to be found
            usleep(500000), r = set(line);
        if (r < 0)
            fprintf(stderr, "netconf: %s: %s\n", line, strerror(errno)), bad = 1;
    }
    if (f)
        fclose(f);
    return bad;
}

static void dns_now(char *dns, size_t size) // the first server in use, or ""
{
    char line[128];
    FILE *f = fopen("/proc/net/resolv.conf", "re");
    dns[0] = '\0';
    if (f && fgets(line, sizeof(line), f) && strncmp(line, "nameserver ", 11) == 0 && strchr(line, ':') == NULL)
        snprintf(dns, size, "%.*s", (int)strcspn(line + 11, "\n"), line + 11);
    if (f)
        fclose(f);
}

int main(int argc, char **argv)
{
    char line[128] = "", dns[48];
    if (argc == 1)
    {
        FILE *f = fopen("/proc/net/status", "re");
        for (int c; f && (c = getc(f)) != EOF;)
            putchar(c);
        return f == NULL;
    }
    if (argc == 2 && strcmp(argv[1], "load") == 0)
        return load();
    if (argc < 3 || argc > 5)
    {
        fprintf(stderr, "usage: netconf | netconf CARD dhcp | netconf CARD ADDRESS/PREFIX GATEWAY [DNS]\n");
        return 2;
    }
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '\0' || argv[i][strspn(argv[i], "abcdefghijklmnopqrstuvwxyz0123456789./")] != '\0') // one line, for KEPT
            return fprintf(stderr, "netconf: %s?\n", argv[i]), 1;
        else if (strlen(line) + strlen(argv[i]) + 2 >= sizeof(line))
            return fprintf(stderr, "netconf: too long\n"), 2;
        else
            strcat(strcat(line, i > 1 ? " " : ""), argv[i]);
    bool dhcp = strcmp(argv[2], "dhcp") == 0;
    dns_now(dns, sizeof(dns));
    if (set(line) < 0)
    {
        perror("netconf");
        return 1;
    }
    if (!dhcp && argc == 4 && dns[0] && strlen(line) + strlen(dns) + 2 < sizeof(line))
        strcat(strcat(line, " "), dns);
    if (keep(argv[1], line, dhcp) < 0)
    {
        perror("netconf: " KEPT);
        return 3; // set, but only until the next restart
    }
    return 0;
}
