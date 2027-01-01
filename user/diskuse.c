// Disk usage (M37f): diskuse [FOLDER]. The folder's entries by the space they take (folders counted with everything in
// them), largest first, each with a bar; Enter or a double click goes into a folder, Up out of it.
// diskuse --selftest DIR checks the sums on a folder make test filled.
// shortcut: counts st_blocks (512-byte units) of each file once per link it is seen by; hard links count twice
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <velos/vui.h>

struct entry { char name[NAME_MAX + 2]; long long bytes; };

static struct entry *entries;
static int nentries;
static long long total;
static char cwd[PATH_MAX];
static vui_widget *list, *path_label, *up;

static long long size_of(const char *path) // with everything under it; symbolic links are not followed
{
    struct stat st;
    if (lstat(path, &st) < 0)
        return 0;
    long long n = (long long)st.st_blocks * 512;
    if (!S_ISDIR(st.st_mode))
        return n;
    DIR *d = opendir(path);
    char sub[PATH_MAX];
    for (struct dirent *e; d && (e = readdir(d));)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name) < (int)sizeof(sub))
            n += size_of(sub);
    if (d)
        closedir(d);
    return n;
}

static int by_size(const void *a, const void *b)
{
    long long x = ((const struct entry *)a)->bytes, y = ((const struct entry *)b)->bytes;
    return x < y ? 1 : x > y ? -1 : strcmp(((const struct entry *)a)->name, ((const struct entry *)b)->name);
}

static void human(long long n, char *out, size_t size)
{
    const char *unit = "B";
    double v = (double)n;
    for (const char *const *u = (const char *const[]){ "KB", "MB", "GB", "TB", NULL }; v >= 1024 && *u; u++)
        v /= 1024, unit = *u;
    snprintf(out, size, unit[0] == 'B' ? "%.0f %s" : "%.1f %s", v, unit);
    vui_decimal(out);
}

static void scan(void)
{
    if (getcwd(cwd, sizeof(cwd)) == NULL)
        strcpy(cwd, "/");
    free(entries);
    entries = NULL;
    nentries = 0;
    total = 0;
    DIR *d = opendir(".");
    for (struct dirent *e; d && (e = readdir(d));)
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        entries = realloc(entries, (nentries + 1) * sizeof(*entries));
        struct entry *en = &entries[nentries++];
        struct stat st;
        bool dir = lstat(e->d_name, &st) == 0 && S_ISDIR(st.st_mode);
        snprintf(en->name, sizeof(en->name), "%s%s", e->d_name, dir ? "/" : "");
        en->bytes = size_of(e->d_name);
        total += en->bytes;
    }
    if (d)
        closedir(d);
    qsort(entries, nentries, sizeof(*entries), by_size);
}

static void show(void)
{
    char t[32], line[PATH_MAX + 64];
    human(total, t, sizeof(t));
    snprintf(line, sizeof(line), "%s: %s", cwd, t);
    vui_label_set_text(path_label, line);
    vui_list_clear(list);
    for (int i = 0; i < nentries; i++)
    {
        char bar[16 * sizeof("█")] = "";
        int n = total ? (int)((entries[i].bytes * 16 + total - 1) / total) : 0;
        for (int k = 0; k < n; k++)
            strcat(bar, "█"); // shortcut: a text bar, 16 steps
        human(entries[i].bytes, t, sizeof(t));
        size_t len = strlen(entries[i].name);
        bool dir = len && entries[i].name[len - 1] == '/';
        snprintf(line, sizeof(line), "%.*s\t%s\t%s", (int)(len - dir), entries[i].name, t, bar);
        vui_list_icon(list, vui_list_add(list, line), dir ? "folder" : "logs");
    }
    vui_enable(up, strcmp(cwd, "/") != 0);
}

static void go(const char *dir)
{
    if (chdir(dir) == 0)
        scan(), show();
}

static void on_open(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    size_t n = i >= 0 ? strlen(entries[i].name) : 0;
    if (n && entries[i].name[n - 1] == '/')
    {
        char name[NAME_MAX + 2];
        snprintf(name, sizeof(name), "%.*s", (int)n - 1, entries[i].name);
        go(name);
    }
}

static void on_up(vui_widget *w, void *ctx) { (void)w, (void)ctx; go(".."); }

int main(int argc, char **argv)
{
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    const char *start = argc > 1 + test ? argv[1 + test] : getenv("HOME") ? getenv("HOME") : "/";
    if (chdir(start) != 0)
        chdir("/");
    scan();
    if (test) // make test: big (8 KiB at least) above small, and the folder's sum is theirs
    {
        bool ok = nentries == 2 && strcmp(entries[0].name, "big") == 0 && strcmp(entries[1].name, "sub/") == 0
                  && entries[0].bytes >= 8192 && total == entries[0].bytes + entries[1].bytes && entries[1].bytes > 0;
        printf(ok ? "diskuse-selftest: ok\n" : "diskuse-selftest: %d entries, first %s\n", nentries, nentries ? entries[0].name : "-");
        return !ok;
    }
    vui_window *win = vui_window_new(_("Disk usage"), 520, 0);
    if (win == NULL)
        return 1;
    vui_widget *bar = vui_toolbar(win);
    up = vui_tool(bar, _("Up"), "up", on_up, NULL);
    vui_toolbar_title(bar);
    path_label = vui_label(vui_root(win), "");
    list = vui_list(vui_root(win), 18, NULL, NULL);
    vui_expand(list);
    static const struct vui_column columns[] = { { N_("Name"), 0, false }, { N_("Size"), 90, true }, { N_("Share"), 150, false } };
    vui_list_columns(list, columns, 3);
    vui_name(list, _("Disk usage"));
    vui_list_on_activate(list, on_open, NULL);
    show();
    return vui_run(win);
}
