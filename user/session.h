// M53b: login items and background items, for Settings, the panel and make test.
// Login items are ~/.config/autostart, one command line each (wm starts them with the session). Background items
// are the user's services, the files in ~/.config/vsvc that the user's vsvc runs; one switched off is renamed
// NAME.off, which vsvc sees (inotify) and stops. ~/.local/state/vsvc/seen lists the items the user was told about.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SESSION_MAX 32

// "$HOME/rest" into buf; NULL without $HOME
static inline const char *session_path(char *buf, size_t size, const char *rest)
{
    const char *home = getenv("HOME");
    if (home == NULL || snprintf(buf, size, "%s/%s", home, rest) >= (int)size)
        return NULL;
    return buf;
}

// the login items' command lines (up to max of 64 bytes); how many
static inline int login_items(char lines[][64], int max)
{
    char path[256], line[64];
    int n = 0;
    FILE *f = session_path(path, sizeof(path), ".config/autostart") ? fopen(path, "r") : NULL;
    while (f && n < max && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        if (line[0] && line[0] != '#')
            snprintf(lines[n++], 64, "%s", line);
    }
    if (f)
        fclose(f);
    return n;
}

static inline int login_items_write(char lines[][64], int n)
{
    char path[256], tmp[264];
    if (session_path(path, sizeof(path), ".config") == NULL)
        return -1;
    mkdir(path, 0755);
    session_path(path, sizeof(path), ".config/autostart");
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "w");
    if (f == NULL)
        return -1;
    for (int i = 0; i < n; i++)
        fprintf(f, "%s\n", lines[i]);
    if (fclose(f) != 0)
        return -1;
    return rename(tmp, path);
}

// adds a command line (if it is not there yet), or removes the one with that text
static inline int login_item_set(const char *command, int on)
{
    char lines[SESSION_MAX][64];
    int n = login_items(lines, SESSION_MAX), at = -1;
    for (int i = 0; i < n && at < 0; i++)
        if (strcmp(lines[i], command) == 0)
            at = i;
    if (on && at < 0 && n < SESSION_MAX && command[0])
        snprintf(lines[n++], 64, "%s", command);
    else if (!on && at >= 0)
        memmove(lines[at], lines[at + 1], (size_t)(--n - at) * 64);
    else
        return 0;
    return login_items_write(lines, n);
}

// the background items' names and whether each is on; how many
static inline int background_items(char names[][64], int *on, int max)
{
    char path[256];
    int n = 0;
    DIR *d = session_path(path, sizeof(path), ".config/vsvc") ? opendir(path) : NULL;
    for (struct dirent *e; d && n < max && (e = readdir(d)) != NULL;)
    {
        if (e->d_name[0] == '.')
            continue;
        size_t len = strlen(e->d_name);
        int off = len > 4 && strcmp(e->d_name + len - 4, ".off") == 0;
        snprintf(names[n], 64, "%.*s", (int)(off ? len - 4 : len), e->d_name);
        on[n++] = !off;
    }
    if (d)
        closedir(d);
    return n;
}

static inline int background_item_set(const char *name, int on)
{
    char a[256], b[256], rest[96];
    if (strchr(name, '/') != NULL || name[0] == '.')
        return -1;
    snprintf(rest, sizeof(rest), ".config/vsvc/%s", name);
    if (session_path(a, sizeof(a), rest) == NULL)
        return -1;
    snprintf(b, sizeof(b), "%s.off", a);
    return on ? rename(b, a) : rename(a, b);
}

// 1 the first time name is asked about (it is recorded), 0 after
static inline int background_item_is_new(const char *name)
{
    char path[256], line[64];
    if (session_path(path, sizeof(path), ".local/state/vsvc/seen") == NULL)
        return 0;
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        if (strcmp(line, name) == 0)
        {
            fclose(f);
            return 0;
        }
    }
    if (f)
        fclose(f);
    char dir[256];
    static const char *const parts[] = { ".local", ".local/state", ".local/state/vsvc" };
    for (int i = 0; i < 3; i++)
        if (session_path(dir, sizeof(dir), parts[i]))
            mkdir(dir, 0755);
    f = fopen(path, "a");
    if (f)
        fprintf(f, "%s\n", name), fclose(f);
    return 1;
}

// M54c: the apps whose use of the network the user took back: ~/.config/vel/no-network, an id a line, read by velrun.
// shortcut: an app may write files in the home folder, this one too, until bundles have file permissions
static inline int app_network(const char *id, int set) // set: 1 allow, 0 take back, -1 only ask; -> whether it is allowed
{
    char path[256], tmp[264], line[80];
    if (session_path(path, sizeof(path), ".config/vel/no-network") == NULL)
        return 1;
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    int denied = 0;
    FILE *in = fopen(path, "r"), *out = set >= 0 ? fopen(tmp, "w") : NULL;
    while (in && fgets(line, sizeof(line), in))
    {
        line[strcspn(line, "\n")] = '\0';
        if (strcmp(line, id) == 0)
            denied = 1;
        else if (out)
            fprintf(out, "%s\n", line);
    }
    if (in)
        fclose(in);
    if (out)
    {
        if (set == 0)
            fprintf(out, "%s\n", id);
        if (fclose(out) == 0 && rename(tmp, path) == 0)
            denied = set == 0;
    }
    return !denied;
}
