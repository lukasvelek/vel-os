// Asking for and checking passwords: shared by login and sudo, which run as root to read /etc/shadow.
#include <grp.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "crypt.h"

// prints prompt to stderr and reads one line into buf, without the newline; echo off for
// passwords when stdin is a terminal. Ctrl-D (end of input) exits with 1.
__attribute__((unused)) static void ask(const char *prompt, char *buf, size_t size, int echo) // (the greeter does not use it)
{
    struct termios saved, t;
    int tty = tcgetattr(STDIN_FILENO, &saved) == 0;
    t = saved;
    if (tty && !echo)
    {
        t.c_lflag &= ~ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
    }

    fprintf(stderr, "%s", prompt);
    char *line = fgets(buf, size, stdin);
    if (tty && !echo)
    {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        fprintf(stderr, "\n"); // the Enter the user typed wasn't shown either
    }
    if (line == NULL)
        exit(1);
    buf[strcspn(buf, "\n")] = '\0';
}

// whether password is name's; wipes password
static int password_ok(const char *name, char *password)
{
    // /etc/shadow holds sha512-crypt hashes (crypt.h); anything else never matches
    struct spwd *sp = getspnam(name);
    char hash[SHA512_CRYPT_MAX];
    int ok = sp != NULL && sha512_crypt(password, sp->sp_pwdp, hash) != NULL && strcmp(hash, sp->sp_pwdp) == 0;
    memset(password, 0, strlen(password));
    memset(hash, 0, sizeof(hash));
    return ok;
}

// M46b: every try goes to /var/log/auth.log (root's, 0600): when, which program, whose name, what came of it
static void auth_log(const char *who, const char *name, const char *what)
{
    mkdir("/var", 0755);
    mkdir("/var/log", 0755);
    int fd = open("/var/log/auth.log", O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0)
        return;
    time_t t = time(NULL);
    char when[32];
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", gmtime(&t));
    char clean[64]; // a typed name, so nothing in it can start a line of its own
    snprintf(clean, sizeof(clean), "%s", name);
    for (char *c = clean; *c; c++)
        if ((unsigned char)*c < ' ')
            *c = '?';
    dprintf(fd, "%s %s: %s: %s\n", when, who, clean, what);
    close(fd);
}

// M46b: wrong passwords in a row per user, in /var/lib/auth/<name> ("count time-of-the-last"). The first five are
// free; after them each try waits 30 s more than the one before (at most 5 minutes) from the last wrong one
#define AUTH_FREE_TRIES 5

static void auth_state(const char *name, char *path, size_t size)
{
    snprintf(path, size, "/var/lib/auth/%s", name);
}

static long auth_wait(const char *name)
{
    char path[128];
    auth_state(name, path, sizeof(path));
    FILE *f = fopen(path, "r");
    long count = 0, last = 0;
    if (f)
    {
        if (fscanf(f, "%ld %ld", &count, &last) != 2)
            count = 0;
        fclose(f);
    }
    if (count < AUTH_FREE_TRIES)
        return 0;
    long delay = 30 * (count - AUTH_FREE_TRIES + 1), left = last + (delay < 300 ? delay : 300) - (long)time(NULL);
    return left > 0 ? left : 0;
}

static void auth_count(const char *name, int ok)
{
    char path[128];
    auth_state(name, path, sizeof(path));
    if (ok)
    {
        unlink(path);
        return;
    }
    mkdir("/var/lib", 0755);
    mkdir("/var/lib/auth", 0700);
    long count = 0, last = 0;
    FILE *f = fopen(path, "r");
    if (f)
    {
        if (fscanf(f, "%ld %ld", &count, &last) != 2)
            count = 0;
        fclose(f);
    }
    f = fopen(path, "w");
    if (f)
    {
        fprintf(f, "%ld %ld\n", count + 1, (long)time(NULL));
        fclose(f);
    }
}

__attribute__((unused)) static int auth_in_group(const char *group, const char *name)
{
    struct group *gr = getgrnam(group);
    for (char **m = gr != NULL ? gr->gr_mem : NULL; m != NULL && *m != NULL; m++)
        if (strcmp(*m, name) == 0)
            return 1;
    return 0;
}

// M46b: /etc/sudoers names who may, a line each: a user's name or %group, then what they may run.
// shortcut: only ALL (anything) is understood; lines naming commands are ignored, until someone needs those
__attribute__((unused)) static int auth_sudoer(const char *name)
{
    FILE *f = fopen("/etc/sudoers", "r");
    char line[256];
    int ok = 0;
    while (f && !ok && fgets(line, sizeof(line), f))
    {
        char *who = strtok(line, " \t\n"), *what = strtok(NULL, " \t\n");
        if (who == NULL || who[0] == '#' || what == NULL || strcmp(what, "ALL") != 0)
            continue;
        ok = who[0] == '%' ? auth_in_group(who + 1, name) : strcmp(who, name) == 0;
    }
    if (f)
        fclose(f);
    return ok;
}

// 1 if password is name's, 0 if not, -1 if it is too soon to try (too many wrong ones; *wait: the seconds left).
// who is the program, for the log. Wipes password
static int auth_check(const char *who, const char *name, char *password, long *wait)
{
    if (getpwnam(name) == NULL || strchr(name, '/') != NULL)
    {
        memset(password, 0, strlen(password));
        auth_log(who, name, "no such user");
        return 0;
    }
    long left = auth_wait(name);
    if (left > 0)
    {
        memset(password, 0, strlen(password));
        auth_log(who, name, "refused: too many wrong passwords");
        *wait = left;
        return -1;
    }
    int ok = password_ok(name, password);
    auth_count(name, ok);
    auth_log(who, name, ok ? "accepted" : "wrong password");
    return ok;
}

