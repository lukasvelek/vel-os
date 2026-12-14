// sudo command [args]: runs a command as root. Setuid root (Makefile PERMS); a caller must be in
// group wheel (/etc/group) and type their own password. Root is let through without either.
#include <grp.h>
#include <pwd.h>
#include "auth.h"

static int in_wheel(const char *name)
{
    struct group *gr = getgrnam("wheel");
    for (char **m = gr != NULL ? gr->gr_mem : NULL; m != NULL && *m != NULL; m++)
        if (strcmp(*m, name) == 0)
            return 1;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        fprintf(stderr, "usage: sudo command [args]\n");
        return 1;
    }

    uid_t uid = getuid();
    struct passwd *pw = getpwuid(uid);
    if (uid != 0)
    {
        if (pw == NULL || !in_wheel(pw->pw_name))
        {
            fprintf(stderr, "sudo: you are not in group wheel\n");
            return 1;
        }
        char prompt[96], password[128];
        snprintf(prompt, sizeof(prompt), "[sudo] password for %s: ", pw->pw_name);
        for (int tries = 0;; tries++)
        {
            ask(prompt, password, sizeof(password), 0);
            if (password_ok(pw->pw_name, password))
                break;
            sleep(1); // slows down guessing
            fprintf(stderr, "sudo: wrong password\n");
            if (tries == 2)
                return 1;
        }
    }

    // euid is 0 here, so these set the real and saved ids too: the command is fully root
    if (setgroups(0, NULL) < 0 || setgid(0) < 0 || setuid(0) < 0)
    {
        perror("sudo: cannot become root");
        return 1;
    }
    execvp(argv[1], argv + 1);
    fprintf(stderr, "sudo: %s: ", argv[1]);
    perror(NULL);
    return 127;
}
