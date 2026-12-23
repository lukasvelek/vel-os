// vfw (M56): the firewall's rules, and which program has which port. The rules that last are in /etc/vfw.conf, a line
// each in the kernel's words (kernel/net/firewall.h); the service "firewall" loads them at boot.
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define KERNEL "/proc/net/firewall"
#define CONF   "/etc/vfw.conf"

static int tell(const char *line)
{
    int fd = open(KERNEL, O_WRONLY | O_CLOEXEC);
    int r = fd < 0 || write(fd, line, strlen(line)) < 0 ? -1 : 0;
    if (r < 0)
        fprintf(stderr, "vfw: %s: %s\n", line, errno == EACCES ? "only root may (sudo vfw ...)" : errno == EINVAL ? "not a rule" : strerror(errno));
    if (fd >= 0)
        close(fd);
    return r;
}

static int show(const char *path)
{
    char buf[4096];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;
    if (fd < 0)
    {
        perror(path);
        return 1;
    }
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        fwrite(buf, 1, (size_t)n, stdout);
    close(fd);
    return 0;
}

static int ports(void)
{
    char line[256];
    FILE *f = fopen("/proc/net/sockets", "re");
    if (f == NULL)
    {
        perror("/proc/net/sockets");
        return 1;
    }
    printf("%-5s %-28s %-8s %-10s %-6s %s\n", "", "address", "outside", "user", "pid", "program");
    while (fgets(line, sizeof(line), f) != NULL)
    {
        char proto[8], state[16], addr[80], reach[16], exe[80] = "";
        unsigned uid;
        long pid;
        if (sscanf(line, "%7s %15s %79s uid %u pid %ld %15s %79s", proto, state, addr, &uid, &pid, reach, exe) < 6 || strcmp(state, "connected") == 0)
            continue;
        struct passwd *pw = getpwuid(uid);
        char user[16];
        snprintf(user, sizeof(user), "%u", uid);
        printf("%-5s %-28s %-8s %-10s %-6ld %s\n", proto, addr, reach, pw != NULL ? pw->pw_name : user, pid, exe);
    }
    fclose(f);
    return 0;
}

// keeps CONF in step: without the lines `drop` and `drop2`, with `add` (NULL: nothing) at its end
static int save(const char *drop, const char *drop2, const char *add)
{
    char line[256];
    FILE *in = fopen(CONF, "re"), *out = fopen(CONF ".new", "we");
    if (out == NULL)
    {
        perror(CONF ".new");
        return 1;
    }
    while (in != NULL && fgets(line, sizeof(line), in) != NULL)
    {
        line[strcspn(line, "\n")] = '\0';
        if (strcmp(line, drop) != 0 && strcmp(line, drop2) != 0)
            fprintf(out, "%s\n", line);
    }
    if (in != NULL)
        fclose(in);
    if (add != NULL)
        fprintf(out, "%s\n", add);
    if (fflush(out) != 0 || fsync(fileno(out)) != 0 || fclose(out) != 0 || rename(CONF ".new", CONF) != 0)
    {
        perror(CONF);
        return 1;
    }
    return 0;
}

static int load(void)
{
    char line[256];
    int r = 0;
    FILE *f = fopen(CONF, "re");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
    {
        line[strcspn(line, "\n")] = '\0';
        if (line[0] != '\0' && line[0] != '#')
            r |= tell(line) < 0;
    }
    if (f != NULL)
        fclose(f);
    return r;
}

static int usage(void)
{
    fprintf(stderr, "usage: vfw                          the rules\n"
                    "       vfw ports                    the ports programs listen on, and whether they are reachable from outside\n"
                    "       vfw allow|remove tcp/PORT    opens or closes a port (or udp/PORT)\n"
                    "       vfw deny-out|allow-out user NAME | program /PATH\n"
                    "                                    whether a user's programs, or one program, may connect out\n"
                    "       vfw on|off                   filters incoming connections, or lets all in\n");
    return 2;
}

int main(int argc, char **argv)
{
    char line[256], other[256];
    if (argc == 1)
        return show(KERNEL);
    if (argc == 2 && strcmp(argv[1], "ports") == 0)
        return ports();
    if (argc == 2 && strcmp(argv[1], "load") == 0)
        return load();
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0))
    {
        snprintf(line, sizeof(line), "inbound %s", argv[1]);
        return tell(line) < 0 || save("inbound off", "inbound on", argv[1][1] == 'f' ? line : NULL);
    }
    if (argc == 3 && (strcmp(argv[1], "allow") == 0 || strcmp(argv[1], "remove") == 0))
    {
        snprintf(line, sizeof(line), "%s %s", argv[1], argv[2]);
        snprintf(other, sizeof(other), "allow %s", argv[2]);
        return tell(line) < 0 || save(other, other, argv[1][0] == 'a' ? line : NULL);
    }
    if (argc == 4 && (strcmp(argv[1], "deny-out") == 0 || strcmp(argv[1], "allow-out") == 0))
    {
        char what[128];
        struct passwd *pw = strcmp(argv[2], "user") == 0 ? getpwnam(argv[3]) : NULL;
        if (strcmp(argv[2], "user") == 0 && pw == NULL)
        {
            fprintf(stderr, "vfw: no user %s\n", argv[3]);
            return 1;
        }
        if (pw != NULL)
            snprintf(what, sizeof(what), "uid %u", (unsigned)pw->pw_uid);
        else if (strcmp(argv[2], "program") == 0 && argv[3][0] == '/' && strlen(argv[3]) < 64)
            snprintf(what, sizeof(what), "exe %s", argv[3]);
        else
            return usage();
        snprintf(line, sizeof(line), "%s %s", argv[1], what);
        snprintf(other, sizeof(other), "deny-out %s", what);
        return tell(line) < 0 || save(other, other, argv[1][0] == 'd' ? line : NULL);
    }
    return usage();
}
