// passwd (M37d): changes the caller's password, or with -f NAME their full name (the GECOS field of /etc/passwd).
// Setuid root, like sudo, to rewrite /etc/shadow and /etc/passwd. The current password comes first (root may give
// another user's name and skips it), then the new one twice, a line each on stdin (echo off on a terminal), so
// Settings can drive it through a pipe.
// shortcut: no lock file: two passwd runs at once can lose one's change; rare on a desktop of one user
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <pwd.h>
#include "auth.h"
#include "account.h"
#include "keyring.h"

// rewrites `path` with field `field` (0 = the name) of `name`'s line set to `value`, through a temporary file and a rename
static int set_field(const char *path, const char *name, int field, const char *value, mode_t mode)
{
    char tmp[64], line[512];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *in = fopen(path, "r");
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    FILE *out = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (in == NULL || out == NULL)
        return -1;
    int found = 0;
    size_t len = strlen(name);
    while (fgets(line, sizeof(line), in))
    {
        if (strncmp(line, name, len) != 0 || line[len] != ':')
        {
            fputs(line, out);
            continue;
        }
        found = 1;
        line[strcspn(line, "\n")] = '\0';
        char *p = line;
        for (int f = 0; f < field && p; f++) // the start of the field
            p = strchr(p, ':') ? strchr(p, ':') + 1 : NULL;
        if (p == NULL)
            return fclose(in), fclose(out), unlink(tmp), -1;
        char *end = strchr(p, ':');
        fprintf(out, "%.*s%s%s\n", (int)(p - line), line, value, end ? end : "");
    }
    fclose(in);
    if (fclose(out) != 0 || !found)
        return unlink(tmp), -1;
    return rename(tmp, path);
}

int main(int argc, char **argv)
{
    struct passwd *me = getpwuid(getuid());
    if (me == NULL)
        return fprintf(stderr, "passwd: who are you?\n"), 1;
    char name[64];
    snprintf(name, sizeof(name), "%s", me->pw_name);
    if (argc == 3 && strcmp(argv[1], "-f") == 0) // the full name: no ':' or newline, which would break the file
    {
        if (strpbrk(argv[2], ":\n") || strlen(argv[2]) > 64)
            return fprintf(stderr, "passwd: that name can't be stored\n"), 1;
        if (set_field("/etc/passwd", name, 4, argv[2], 0644) < 0)
            return fprintf(stderr, "passwd: cannot write /etc/passwd\n"), 1;
        return 0;
    }
    bool add = argc == 3 && strcmp(argv[1], "-a") == 0 && getuid() == 0; // sudo passwd -a NAME: a new user, not an admin
    if (add)
        snprintf(name, sizeof(name), "%s", argv[2]);
    else if (argc == 2 && getuid() == 0)
        snprintf(name, sizeof(name), "%s", argv[1]);
    else if (argc != 1)
        return fprintf(stderr, "usage: passwd [USER] | passwd -f FULL-NAME | sudo passwd -a NEW-USER\n"), 2;

    char old[128], was[128] = "", new1[128], new2[128];
    if (getuid() != 0)
    {
        ask("current password: ", old, sizeof(old), 0);
        memcpy(was, old, sizeof(was)); // for the keyring (M53c)
        if (!password_ok(name, old))
        {
            sleep(1);
            return fprintf(stderr, "passwd: wrong password\n"), 1;
        }
    }
    ask("new password: ", new1, sizeof(new1), 0);
    ask("again: ", new2, sizeof(new2), 0);
    if (strcmp(new1, new2) != 0 || new1[0] == '\0')
        return fprintf(stderr, new1[0] ? "passwd: the two differ\n" : "passwd: empty\n"), 1;

    if (add)
    {
        umask(022);
        int uid = account_add("", name, "", new1, false);
        if (uid < 0)
            return fprintf(stderr, "passwd: cannot add %s: the name is taken or not allowed, or /etc can't be written\n", name), 1;
        return account_settings("", name, uid, "welcome=1\nwallpaper-image=" FIRST_PICTURE "\n") ? 0 : 1; // M61b: the personal steps at the first login
    }
    char hash[SHA512_CRYPT_MAX];
    if (!account_hash(new1, hash))
        return fprintf(stderr, "passwd: hashing failed\n"), 1;
    int e = set_field("/etc/shadow", name, 1, hash, 0600);
    if (e < 0)
        fprintf(stderr, "passwd: cannot write /etc/shadow\n");
    else if (getuid() == 0)
        fprintf(stderr, "passwd: %s's keyring still has the old password: `secret change` as that user\n", name);
    else if (keyring_tell("change", getuid(), was, new1) < 0)
        fprintf(stderr, "passwd: the keyring still has another password: see `secret change`\n");
    explicit_bzero(was, sizeof(was));
    explicit_bzero(new1, sizeof(new1));
    explicit_bzero(new2, sizeof(new2));
    return e < 0;
}
