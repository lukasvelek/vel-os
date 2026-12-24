// What Linux programs start as "bwrap" (bubblewrap): GTK's image loaders, mostly. The real one asks for Linux's namespaces and mounts,
// which VEL OS doesn't have; this takes the same arguments and gives what VEL OS can (M38): no new rights, no network, and no
// other processes in sight.
// shortcut: the program sees every file the user can read, not just the ones named here, and a seccomp filter is left out;
// give it a root of its own when bind mounts exist
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "raw_syscall.h"

static const struct { const char *name; int args; } options[] = {
    { "--unshare-", 0 }, { "--share-net", 0 }, { "--die-with-parent", 0 }, { "--new-session", 0 }, { "--as-pid-1", 0 }, { "--clearenv", 0 },
    { "--disable-userns", 0 }, { "--assert-userns-disabled", 0 },
    { "--chdir", 1 }, { "--unsetenv", 1 }, { "--dev", 1 }, { "--proc", 1 }, { "--tmpfs", 1 }, { "--mqueue", 1 }, { "--dir", 1 }, { "--remount-ro", 1 },
    { "--seccomp", 1 }, { "--add-seccomp-fd", 1 }, { "--lock-file", 1 }, { "--sync-fd", 1 }, { "--cap-drop", 1 }, { "--perms", 1 }, { "--size", 1 },
    { "--setenv", 2 }, { "--symlink", 2 }, { "--bind", 2 }, { "--bind-try", 2 }, { "--ro-bind", 2 }, { "--ro-bind-try", 2 }, { "--dev-bind", 2 },
    { "--dev-bind-try", 2 }, { "--chmod", 2 },
};

extern char **environ;

int main(int argc, char **argv)
{
    unsigned long apart = 0;
    const char *dir = NULL;
    char *nothing[] = { NULL };
    int i = 1;
    for (; i < argc && strncmp(argv[i], "--", 2) == 0; i++)
    {
        const char *o = argv[i];
        if (o[2] == '\0')
        {
            i++;
            break;
        }
        size_t k = 0, n = sizeof(options) / sizeof(options[0]);
        while (k < n && (k == 0 ? strncmp(o, options[0].name, 10) : strcmp(o, options[k].name)) != 0)
            k++;
        // another root, or an option whose promise nobody here would keep: better not to run
        if (k == n || i + options[k].args >= argc || (strstr(o, "bind") != NULL && strcmp(argv[i + 2], "/") == 0 && strcmp(argv[i + 1], "/") != 0))
        {
            fprintf(stderr, "bwrap: VEL OS can't do %s\n", o);
            return 1;
        }
        if (strcmp(o, "--unshare-all") == 0)
            apart = SYS_CLONE_NEWPID | SYS_CLONE_NEWNET;
        else if (strcmp(o, "--unshare-net") == 0)
            apart |= SYS_CLONE_NEWNET;
        else if (strcmp(o, "--unshare-pid") == 0)
            apart |= SYS_CLONE_NEWPID;
        else if (strcmp(o, "--share-net") == 0)
            apart &= ~(unsigned long)SYS_CLONE_NEWNET;
        else if (strcmp(o, "--clearenv") == 0)
            environ = nothing;
        else if (strcmp(o, "--setenv") == 0)
            setenv(argv[i + 1], argv[i + 2], 1);
        else if (strcmp(o, "--unsetenv") == 0)
            unsetenv(argv[i + 1]);
        else if (strcmp(o, "--chdir") == 0)
            dir = argv[i + 1];
        i += options[k].args;
    }
    if (i >= argc)
    {
        fprintf(stderr, "usage: bwrap [options] program [arguments]\n");
        return 1;
    }
    if (RAW0(SYS_NO_NEW_PRIVS) < 0 || (apart != 0 && RAW1(SYS_UNSHARE, apart) < 0) || (dir != NULL && chdir(dir) < 0))
    {
        fprintf(stderr, "bwrap: no sandbox\n");
        return 1;
    }
    static const char *const where[] = { "", "/usr/bin/" }; // as Linux programs see it; the tree first
    char path[600];
    for (int k = strchr(argv[i], '/') == NULL; k < 2; k = 2)
        for (int tree = 1; tree >= 0; tree--)
        {
            snprintf(path, sizeof(path), "%s%s%s", tree ? "/compat/linux" : "", where[k], argv[i]);
            execv(path, argv + i);
        }
    fprintf(stderr, "bwrap: %s: %s\n", argv[i], strerror(errno));
    return 127;
}
