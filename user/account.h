// Making an account (M61): the installer (into the new system's files), the Welcome assistant and `passwd -a` share this.
// Include after crypt.h or auth.h. The caller is root and its umask is 022.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static inline bool account_name_ok(const char *s) // what every tool takes as a user name
{
    return s[0] >= 'a' && s[0] <= 'z' && strlen(s) <= 32 && strcmp(s, "root") != 0 && strcmp(s, "wheel") != 0
        && s[strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789-_")] == '\0';
}

// out, SHA512_CRYPT_MAX bytes: the password's hash for /etc/shadow, with a new salt
static inline bool account_hash(const char *password, char *out)
{
    static const char set[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    char salt[24] = "$6$";
    uint8_t random[16];
    if (getentropy(random, sizeof(random)) != 0)
        return false;
    for (int i = 0; i < 16; i++)
        salt[3 + i] = set[random[i] % 64];
    return sha512_crypt(password, salt, out) != NULL;
}

// root/file with `line` added and, for /etc/group, `name` added to the wheel line; through a new file and a rename
static inline bool account_line(const char *root, const char *file, mode_t mode, const char *line, const char *wheel)
{
    char path[256], tmp[264], old[512];
    snprintf(path, sizeof(path), "%s%s", root, file);
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *in = fopen(path, "re");
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    FILE *out = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (in == NULL || out == NULL)
        return false;
    fchmod(fd, mode);
    while (fgets(old, sizeof(old), in))
    {
        old[strcspn(old, "\n")] = '\0';
        bool add = wheel && strncmp(old, "wheel:", 6) == 0;
        fprintf(out, "%s%s%s\n", old, add && old[strlen(old) - 1] != ':' ? "," : "", add ? wheel : "");
    }
    fputs(line, out);
    fclose(in);
    bool ok = !ferror(out) && fflush(out) == 0 && fsync(fd) == 0;
    ok = fclose(out) == 0 && ok;
    if (!ok || rename(tmp, path) < 0)
        return unlink(tmp), false;
    return true;
}

// Adds the user under `root` ("" for this system), with a home directory of their own; an admin is in wheel and may use
// sudo. Returns the uid, or -1: a name that is taken or not allowed, or a file that can't be written.
static inline int account_add(const char *root, const char *name, const char *full, const char *password, bool admin)
{
    char line[512], path[256], hash[SHA512_CRYPT_MAX];
    int uid = 1000, id;
    size_t len = strlen(name);
    if (!account_name_ok(name) || strpbrk(full, ":,\n") || strlen(full) > 64 || password[0] == '\0' || !account_hash(password, hash))
        return -1;
    static const char *const files[] = { "/etc/passwd", "/etc/group" }; // a group's name and number are taken too
    for (int i = 0; i < 2; i++)
    {
        snprintf(path, sizeof(path), "%s%s", root, files[i]);
        FILE *f = fopen(path, "re");
        if (f == NULL)
            return -1;
        while (fgets(line, sizeof(line), f))
        {
            if (strncmp(line, name, len) == 0 && line[len] == ':')
                return fclose(f), errno = EEXIST, -1;
            if (sscanf(line, "%*[^:]:%*[^:]:%d", &id) == 1 && id >= uid && id < 60000)
                uid = id + 1;
        }
        fclose(f);
    }
    // the home first and /etc/passwd last: an account that shows up is complete
    snprintf(path, sizeof(path), "%s/home", root);
    if (mkdir(path, 0755) < 0 && errno != EEXIST)
        return -1;
    snprintf(path, sizeof(path), "%s/home/%s", root, name);
    if (mkdir(path, 0700) < 0 || chown(path, uid, uid) < 0) // one that is there already is somebody's
        return -1;
    snprintf(line, sizeof(line), "%s:%s:20000:0:99999:7:::\n", name, hash);
    bool ok = account_line(root, "/etc/shadow", 0600, line, NULL);
    snprintf(line, sizeof(line), "%s:x:%d:\n", name, uid);
    ok = ok && account_line(root, "/etc/group", 0644, line, admin ? name : NULL);
    snprintf(line, sizeof(line), "%s:x:%d:%d:%s:/home/%s:/bin/sh\n", name, uid, uid, full[0] ? full : name, name);
    ok = ok && account_line(root, "/etc/passwd", 0644, line, NULL);
    memset(hash, 0, sizeof(hash));
    return ok ? uid : -1;
}

#define FIRST_PICTURE "/usr/share/images/ridges.jpg" // a new user's desktop (root/home/user has it too)

// gives the new user (under `root`, as in account_add) their first settings (~/.config/vel/settings), owned by them
static inline bool account_settings(const char *root, const char *name, int uid, const char *text)
{
    char path[256];
    static const char *const dirs[] = { "/.config", "/.config/vel" };
    for (int i = 0; i < 2; i++)
    {
        snprintf(path, sizeof(path), "%s/home/%s%s", root, name, dirs[i]);
        if (mkdir(path, 0700) < 0 || chown(path, uid, uid) < 0)
            return false;
    }
    snprintf(path, sizeof(path), "%s/home/%s/.config/vel/settings", root, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && fchown(fd, uid, uid) == 0;
    if (fd >= 0)
        close(fd);
    return ok;
}
