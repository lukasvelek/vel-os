// netconf (M32c): sets a network card's address through /proc/net/config, which only root may write, so it is setuid
// root like ping. `netconf en1 dhcp`, or `netconf en1 10.0.2.20/24 10.0.2.2 [10.0.2.3]` (address/prefix, gateway,
// DNS). The kernel checks the numbers; any user may run it, as on a desktop whose owner sets the network.
// shortcut: no way to ask which cards there are (cat /proc/net/status), and the setting is lost at reboot.
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    char line[128] = "";
    if (argc < 3 || argc > 5)
    {
        fprintf(stderr, "usage: netconf CARD dhcp | netconf CARD ADDRESS/PREFIX GATEWAY [DNS]\n");
        return 2;
    }
    for (int i = 1; i < argc; i++)
        if (strlen(line) + strlen(argv[i]) + 2 >= sizeof(line))
            return fprintf(stderr, "netconf: too long\n"), 2;
        else
            strcat(strcat(line, i > 1 ? " " : ""), argv[i]);
    int fd = open("/proc/net/config", O_WRONLY);
    if (fd < 0 || write(fd, line, strlen(line)) < 0)
    {
        perror("netconf");
        return 1;
    }
    close(fd);
    return 0;
}
