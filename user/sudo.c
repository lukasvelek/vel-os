// sudo command [args]: runs a command as root. Setuid root (Makefile PERMS); a caller must be allowed by
// /etc/sudoers and type their own password, which is good for five minutes in that session (M46b). Root is let
// through without either. sudo -k forgets the password.
#include <grp.h>
#include <pwd.h>
#include "auth.h"

static int in_group(const char *group, const char *name)
{
    struct group *gr = getgrnam(group);
    for (char **m = gr != NULL ? gr->gr_mem : NULL; m != NULL && *m != NULL; m++)
        if (strcmp(*m, name) == 0)
            return 1;
    return 0;
}

// M46b: /etc/sudoers names who may, a line each: a user's name or %group, then what they may run.
// shortcut: only ALL (anything) is understood; lines naming commands are ignored, until someone needs those
static int allowed(const char *name)
{
    FILE *f = fopen("/etc/sudoers", "r");
    char line[256];
    int ok = 0;
    while (f && !ok && fgets(line, sizeof(line), f))
    {
        char *who = strtok(line, " \t\n"), *what = strtok(NULL, " \t\n");
        if (who == NULL || who[0] == '#' || what == NULL || strcmp(what, "ALL") != 0)
            continue;
        ok = who[0] == '%' ? in_group(who + 1, name) : strcmp(who, name) == 0;
    }
    if (f)
        fclose(f);
    return ok;
}

// the time the caller last typed their password in this session, kept in a root-only folder.
// shortcut: keyed by the session id, which a later boot may give out again; the clock is the uptime, so a stamp from
// before a reboot is only taken in the rare case its time is behind the new uptime and within five minutes of it
static void stamp_path(uid_t uid, char *path, size_t size)
{
    snprintf(path, size, "/var/lib/sudo/%u-%d", (unsigned)uid, (int)getsid(0));
}

static long uptime(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec;
}

static int stamp_fresh(uid_t uid)
{
    char path[64];
    stamp_path(uid, path, sizeof(path));
    FILE *f = fopen(path, "r");
    long then = -1;
    if (f)
    {
        if (fscanf(f, "%ld", &then) != 1)
            then = -1;
        fclose(f);
    }
    return then >= 0 && uptime() >= then && uptime() - then < 300;
}

static void stamp_write(uid_t uid)
{
    char path[64];
    stamp_path(uid, path, sizeof(path));
    mkdir("/var/lib", 0755);
    mkdir("/var/lib/sudo", 0700);
    FILE *f = fopen(path, "w");
    if (f)
    {
        fprintf(f, "%ld\n", uptime());
        fclose(f);
    }
}

int main(int argc, char **argv)
{
    uid_t uid = getuid();
    if (argc == 2 && strcmp(argv[1], "-k") == 0)
    {
        char path[64];
        stamp_path(uid, path, sizeof(path));
        unlink(path);
        return 0;
    }
    if (argc < 2)
    {
        fprintf(stderr, "usage: sudo command [args] | sudo -k\n");
        return 1;
    }

    struct passwd *pw = getpwuid(uid);
    if (uid != 0 && pw != NULL && allowed(pw->pw_name) && stamp_fresh(uid))
        auth_log("sudo", pw->pw_name, "ran as root (password typed in the last five minutes)");
    else if (uid != 0)
    {
        if (pw == NULL || !allowed(pw->pw_name))
        {
            if (pw != NULL)
                auth_log("sudo", pw->pw_name, "refused: not in /etc/sudoers");
            fprintf(stderr, "sudo: /etc/sudoers does not let you\n");
            return 1;
        }
        char prompt[96], password[128];
        snprintf(prompt, sizeof(prompt), "[sudo] password for %s: ", pw->pw_name);
        for (int tries = 0;; tries++)
        {
            ask(prompt, password, sizeof(password), 0);
            long wait = 0;
            int ok = auth_check("sudo", pw->pw_name, password, &wait);
            if (ok == 1)
            {
                stamp_write(uid);
                break;
            }
            if (ok < 0)
            {
                fprintf(stderr, "sudo: too many wrong passwords: try again in %ld s\n", wait);
                return 1;
            }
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
