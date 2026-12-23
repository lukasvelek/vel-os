// velrun (M54c): starts a bundle's program with the permissions its Info declares (permissions=, space separated):
// without "network" it runs under the M38a filter with sockets refused; always with no_new_privs, and with its
// ~/.config/<id> and ~/.cache/<id> made. The panel, the dock and file associations start bundles through it.
//   velrun BUNDLE.app [ARGS...]
// shortcut: network is the only permission enforced (no camera, microphone or file permissions, and no powerbox file
// dialog yet); a refused socket also means no AF_UNIX one (soundd); when a bundle needs one of those
#define _DEFAULT_SOURCE
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <velos/vui.h>
#include "raw_syscall.h"
#include "session.h"

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        fprintf(stderr, "usage: velrun BUNDLE.app [ARGS...]\n");
        return 2;
    }
    char want[PATH_MAX], real[PATH_MAX];
    snprintf(want, sizeof(want), "%s", argv[1]);
    size_t len = strlen(want);
    while (len > 1 && want[len - 1] == '/')
        want[--len] = '\0';
    if (realpath(want, real) == NULL)
        return perror(argv[1]), 127;
    static struct vui_bundle b[64];
    int n = vui_bundles(b, 64), found = -1;
    for (int i = 0; i < n; i++)
    {
        char bp[PATH_MAX];
        if (realpath(b[i].path, bp) != NULL && strcmp(bp, real) == 0)
            found = i;
    }
    if (found < 0) // only installed bundles: what /Applications or ~/Applications holds
        return fprintf(stderr, "velrun: %s is not an installed app\n", argv[1]), 127;
    struct vui_bundle *a = &b[found];
    int network = 0;
    for (char *p = a->permissions, *end; *p; p = *end ? end + 1 : end)
    {
        end = p + strcspn(p, " ");
        network |= end - p == 7 && strncmp(p, "network", 7) == 0;
    }
    network = network && app_network(a->id, -1); // Settings can take it back
    const char *home = getenv("HOME");
    if (home != NULL && a->id[0] && strchr(a->id, '/') == NULL && a->id[0] != '.')
    {
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s/.config", home), mkdir(dir, 0700);
        snprintf(dir, sizeof(dir), "%s/.config/%s", home, a->id), mkdir(dir, 0700);
        snprintf(dir, sizeof(dir), "%s/.cache", home), mkdir(dir, 0700);
        snprintf(dir, sizeof(dir), "%s/.cache/%s", home, a->id), mkdir(dir, 0700);
    }
    RAW0(SYS_NO_NEW_PRIVS);
    if (!network)
    {
        struct sys_filter f = { .action = SYS_FILTER_EPERM, .allow = { ~0ull, ~0ull } };
        static const int no[] = { SYS_SOCKET, SYS_CONNECT, SYS_BIND, SYS_LISTEN, SYS_ACCEPT, SYS_ACCEPT4, SYS_SOCKETPAIR };
        for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++)
            f.allow[no[i] / 64] &= ~(1ull << (no[i] % 64));
        if (RAW1(SYS_FILTER, &f) < 0)
            return fprintf(stderr, "velrun: the filter was refused\n"), 126;
    }
    argv[1] = a->exec;
    execv(a->exec, argv + 1);
    perror(a->exec);
    return 127;
}
