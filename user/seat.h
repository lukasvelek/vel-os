#pragma once
// M55a: starting and ending a user's desktop session, for init (at the screen) and vncd (over the network), both root.
// A session is a login id (SYS_LOGIN) every process of it inherits. The user's sessions share /run/user/UID; who still
// uses it is the files /run/sessions/UID.LOGIN, so the last one out removes it.
#include <dirent.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/settings.h>
#include "raw_syscall.h"
#include "keyring.h"

static inline int session_others(uid_t uid, long login) // how many other sessions the user has
{
    char mine[48], start[24];
    snprintf(mine, sizeof(mine), "%u.%ld", (unsigned)uid, login);
    snprintf(start, sizeof(start), "%u.", (unsigned)uid);
    int n = 0;
    DIR *d = opendir("/run/sessions");
    for (struct dirent *e; d && (e = readdir(d)) != NULL;)
        n += strncmp(e->d_name, start, strlen(start)) == 0 && strcmp(e->d_name, mine) != 0;
    if (d)
        closedir(d);
    return n;
}

static inline void session_path_of(char *buf, size_t size, uid_t uid, long login)
{
    snprintf(buf, size, "/run/sessions/%u.%ld", (unsigned)uid, login);
}

// a new session of pw's; its login id, or -1
static inline long session_open(const struct passwd *pw)
{
    long login = RAW3(SYS_LOGIN, SYS_LOGIN_NEW, 0, 0);
    if (login <= 0)
        return -1;
    char path[64];
    mkdir("/run/sessions", 0700);
    session_path_of(path, sizeof(path), pw->pw_uid, login);
    FILE *f = fopen(path, "w");
    if (f)
        fclose(f);
    snprintf(path, sizeof(path), "/run/user/%u", (unsigned)pw->pw_uid);
    mkdir("/run/user", 0755);
    mkdir(path, 0700);
    chown(path, pw->pw_uid, pw->pw_gid);
    return login;
}

// in a child: become the user, in that session, with their environment and home
static inline void session_become(const struct passwd *pw, long login)
{
    RAW3(SYS_LOGIN, SYS_LOGIN_JOIN, login, 0);
    // group first: after setuid we are no longer root and may not change it
    if (initgroups(pw->pw_name, pw->pw_gid) < 0 || setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0)
        _exit(126);
    setenv("HOME", pw->pw_dir, 1);
    setenv("USER", pw->pw_name, 1);
    setenv("SHELL", pw->pw_shell, 1);
    char run[64];
    snprintf(run, sizeof(run), "/run/user/%u", (unsigned)pw->pw_uid);
    setenv("XDG_RUNTIME_DIR", run, 1);
    vel_zone_apply();
    chdir(pw->pw_dir);
}

// M53b: the user's services (~/.config/vsvc), for as long as the session; its pid, or -1.
// shortcut: they belong to the user's first session and stop with it, even if another one goes on
static inline pid_t session_services(const struct passwd *pw, long login)
{
    if (session_others(pw->pw_uid, login) > 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0)
    {
        session_become(pw, login);
        execl("/bin/vsvc", "vsvc", "--user", (char *)NULL);
        _exit(127);
    }
    return pid;
}

static inline void session_signal(long login, int sig)
{
    if (login > 0)
        RAW3(SYS_LOGIN, SYS_LOGIN_KILL, login, sig);
}

// after its processes are gone
static inline void session_close(uid_t uid, long login)
{
    char path[64];
    session_path_of(path, sizeof(path), uid, login);
    unlink(path);
    if (session_others(uid, login) > 0)
        return;
    keyring_call(KEYRING_LOCK, uid, NULL, 0, NULL, 0); // M53c
    snprintf(path, sizeof(path), "/run/user/%u", (unsigned)uid);
    pid_t pid = fork();
    if (pid == 0)
    {
        execl("/bin/dash", "sh", "-c", "rm -rf \"$1\"", "sh", path, (char *)NULL);
        _exit(127);
    }
}
