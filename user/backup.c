// backup (M53d): Time Machine-style snapshots of $HOME on another disk.
//   backup DEST                     a snapshot DEST/YYYY-MM-DD-HHMMSS (UTC) where a file with the size and time it
//                                   had in the last one is a hard link to it (rsync --link-dest's way); then older
//                                   ones are thinned to the newest of each hour for a day, of each day for a month, then of each week
//   backup restore DEST PATH [SNAP] puts PATH (under $HOME) back from SNAP, or from the newest snapshot that has it
// Run by a user vsvc timer: ~/.config/vsvc/backup with command=/bin/backup /mnt/disk and every=1h.
// BACKUP_NOW=seconds stands in for the clock (make test).
// The file manager shows the snapshots and puts things back (Actions). shortcut: no setup window for the disk and timer yet
#define _DEFAULT_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_SNAPS 1024

static char names[MAX_SNAPS][20];
static int nnames;

// copies one file, keeping its mode, owner (when root) and times; 0 or -1
static int copy_file(const char *from, const char *to, const struct stat *st)
{
    int in = open(from, O_RDONLY), out = in >= 0 ? open(to, O_WRONLY | O_CREAT | O_TRUNC, st->st_mode & 07777) : -1;
    char buf[65536];
    ssize_t n = 0;
    while (out >= 0 && (n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n)
        {
            n = -1;
            break;
        }
    if (out >= 0)
    {
        struct timespec times[2] = { st->st_atim, st->st_mtim };
        fchown(out, st->st_uid, st->st_gid); // refused unless root: then the file is the caller's anyway
        futimens(out, times);
        if (close(out) < 0)
            n = -1;
    }
    if (in >= 0)
        close(in);
    return in < 0 || out < 0 || n < 0 ? -1 : 0;
}

// from into to (a new directory); prev, if not NULL, is the last snapshot's copy of from; returns the failures
static int copy_tree(const char *from, const char *to, const char *prev, int top)
{
    struct stat st;
    if (lstat(from, &st) < 0 || mkdir(to, st.st_mode & 07777) < 0)
        return 1;
    int failed = 0;
    DIR *d = opendir(from);
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
    {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || (top && !strcmp(e->d_name, ".cache")))
            continue;
        char f[PATH_MAX], t[PATH_MAX], p[PATH_MAX], target[PATH_MAX];
        struct stat fs, ps;
        snprintf(f, sizeof(f), "%s/%s", from, e->d_name);
        snprintf(t, sizeof(t), "%s/%s", to, e->d_name);
        snprintf(p, sizeof(p), "%s/%s", prev ? prev : "", e->d_name);
        if (lstat(f, &fs) < 0)
            continue; // gone since readdir
        if (S_ISDIR(fs.st_mode))
            failed += copy_tree(f, t, prev ? p : NULL, 0);
        else if (S_ISLNK(fs.st_mode))
        {
            ssize_t n = readlink(f, target, sizeof(target) - 1);
            failed += n < 0 || (target[n] = '\0', symlink(target, t) < 0);
        }
        else if (S_ISREG(fs.st_mode))
        {
            int same = prev && lstat(p, &ps) == 0 && S_ISREG(ps.st_mode) && ps.st_size == fs.st_size
                    && ps.st_mtim.tv_sec == fs.st_mtim.tv_sec && ps.st_mtim.tv_nsec == fs.st_mtim.tv_nsec;
            failed += !(same && link(p, t) == 0) && copy_file(f, t, &fs) < 0;
        }
    }
    if (d != NULL)
        closedir(d);
    chown(to, st.st_uid, st.st_gid);
    return failed;
}

static time_t parse(const char *name) // YYYY-MM-DD-HHMMSS, or -1
{
    static const char shape[] = "dddd-dd-dd-dddddd";
    for (int i = 0; i < 18; i++)
        if (shape[i] == 'd' ? name[i] < '0' || name[i] > '9' : name[i] != shape[i])
            return -1;
    int v[6], at[6] = { 0, 5, 8, 11, 13, 15 }, len[6] = { 4, 2, 2, 2, 2, 2 };
    for (int k = 0; k < 6; k++)
    {
        v[k] = 0;
        for (int i = 0; i < len[k]; i++)
            v[k] = v[k] * 10 + name[at[k] + i] - '0';
    }
    struct tm tm = { .tm_year = v[0] - 1900, .tm_mon = v[1] - 1, .tm_mday = v[2], .tm_hour = v[3], .tm_min = v[4], .tm_sec = v[5] };
    return timegm(&tm);
}

static int by_name(const void *a, const void *b)
{
    return strcmp(a, b);
}

static void list(const char *dest) // the snapshots, oldest first
{
    nnames = 0;
    DIR *d = opendir(dest);
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL && nnames < MAX_SNAPS;)
        if (parse(e->d_name) >= 0)
            snprintf(names[nnames++], sizeof(names[0]), "%s", e->d_name);
    if (d != NULL)
        closedir(d);
    qsort(names, nnames, sizeof(names[0]), by_name);
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode))
    {
        DIR *d = opendir(path);
        for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            {
                char sub[PATH_MAX];
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                remove_tree(sub);
            }
        if (d != NULL)
            closedir(d);
        rmdir(path);
    }
    else
        unlink(path);
}

// newest first: a snapshot in the same bucket as a newer kept one goes
static void thin(const char *dest, time_t now)
{
    long kept[MAX_SNAPS];
    int nkept = 0;
    for (int i = nnames - 1; i >= 0; i--)
    {
        time_t t = parse(names[i]), age = now - t;
        long bucket = age < 86400 ? (long)(t / 3600) * 4               // a day: one an hour
                      : age < 30 * 86400L ? (long)(t / 86400) * 4 + 1 // a month: one a day
                                          : (long)(t / 604800) * 4 + 2; // then one a week
        int dup = 0;
        for (int k = 0; k < nkept && !dup; k++)
            dup = kept[k] == bucket;
        if (!dup)
        {
            kept[nkept++] = bucket;
            continue;
        }
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dest, names[i]);
        remove_tree(path);
    }
}

static int snapshot(const char *dest, const char *home, time_t now)
{
    list(dest);
    char name[20], part[PATH_MAX], final[PATH_MAX], prev[PATH_MAX];
    strftime(name, sizeof(name), "%Y-%m-%d-%H%M%S", gmtime(&now));
    snprintf(part, sizeof(part), "%s/%s.part", dest, name);
    snprintf(final, sizeof(final), "%s/%s", dest, name);
    snprintf(prev, sizeof(prev), "%s/%s", dest, nnames > 0 ? names[nnames - 1] : "");
    remove_tree(part); // what a run that was cut short left
    int failed = copy_tree(home, part, nnames > 0 ? prev : NULL, 1);
    if (failed)
        fprintf(stderr, "backup: %d file(s) could not be copied\n", failed);
    if (rename(part, final) < 0) // a snapshot is there whole or not at all
    {
        perror("backup: rename");
        return 1;
    }
    list(dest);
    thin(dest, now);
    printf("backup: %s\n", final);
    return 0;
}

static int restore(const char *dest, const char *home, const char *path, const char *snap)
{
    size_t hl = strlen(home);
    const char *rel = strncmp(path, home, hl) == 0 && path[hl] == '/' ? path + hl + 1 : path;
    if (rel[0] == '/' || strstr(rel, ".."))
    {
        fprintf(stderr, "backup: %s is not under %s\n", path, home);
        return 2;
    }
    list(dest);
    char from[PATH_MAX], to[PATH_MAX];
    struct stat st;
    int found = 0;
    for (int i = nnames - 1; i >= 0 && !found; i--)
    {
        if (snap != NULL && strcmp(names[i], snap) != 0)
            continue;
        snprintf(from, sizeof(from), "%s/%s/%s", dest, names[i], rel);
        found = lstat(from, &st) == 0;
    }
    if (!found)
    {
        fprintf(stderr, "backup: no snapshot has %s\n", rel);
        return 1;
    }
    snprintf(to, sizeof(to), "%s/%s", home, rel);
    if (S_ISDIR(st.st_mode))
    {
        struct stat there;
        if (lstat(to, &there) == 0)
        {
            fprintf(stderr, "backup: %s is there; move it away first\n", to);
            return 1;
        }
        return copy_tree(from, to, NULL, 0) ? 1 : 0;
    }
    return copy_file(from, to, &st) < 0 ? 1 : 0;
}

int main(int argc, char **argv)
{
    const char *home = getenv("HOME");
    time_t now = getenv("BACKUP_NOW") ? (time_t)atoll(getenv("BACKUP_NOW")) : time(NULL);
    if (home != NULL && argc == 2)
        return snapshot(argv[1], home, now);
    if (home != NULL && (argc == 4 || argc == 5) && strcmp(argv[1], "restore") == 0)
        return restore(argv[2], home, argv[3], argc == 5 ? argv[4] : NULL);
    fprintf(stderr, "usage: backup DEST | backup restore DEST PATH [SNAPSHOT]\n");
    return 2;
}
