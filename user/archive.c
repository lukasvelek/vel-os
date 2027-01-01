// Archives (M37f): archive FILE. The entries of a tar archive, plain or compressed with gzip, xz or zstd (tar picks the
// decompressor by the suffix), or of a ZIP archive (libarchive's bsdtar), and Extract, which unpacks it into a new folder
// beside it named after it. The file manager opens .tar, .tgz, .gz, .xz, .zst and .zip files here (/usr/share/associations).
// archive --extract FILE does the same without a window, for the file manager.
// archive --selftest FILE lists and extracts FILE and prints what it found (make test).
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/vui.h>
#include "trash.h"

static char path[PATH_MAX], folder[PATH_MAX], dest[PATH_MAX]; // folder: the name for dest, which has a number if that is taken
static vui_widget *list, *status, *out;

static bool is_zip(void)
{
    const char *dot = strrchr(path, '.');
    return dot && strcasecmp(dot, ".zip") == 0;
}

// runs tar, or bsdtar for a ZIP archive, with args, its output line by line to each(line); its exit status
static int run_tar(char *const *args, void (*each)(const char *line))
{
    int fds[2];
    if (pipe(fds) < 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        close(fds[0]);
        close(fds[1]);
        setenv("LC_ALL", "C.UTF-8", 1); // bsdtar takes the names' encoding from here
        execv(is_zip() ? "/usr/bin/bsdtar" : "/usr/bin/tar", args);
        _exit(127);
    }
    close(fds[1]);
    FILE *f = fdopen(fds[0], "r");
    char line[PATH_MAX];
    while (f && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        if (each)
            each(line);
    }
    if (f)
        fclose(f);
    int st;
    return pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int entries;
static void add_entry(const char *line) { vui_list_add(list, line); entries++; }

static void list_entries(void)
{
    vui_list_clear(list);
    entries = 0;
    char *args[] = { "tar", "-tf", path, NULL };
    int rc = run_tar(args, add_entry);
    char text[64];
    snprintf(text, sizeof(text), rc == 0 ? vui_trn("%d entry", "%d entries", entries) : _("Not an archive that can be read"), entries);
    vui_label_set_text(status, text);
    vui_enable(out, rc == 0);
}

static bool locked;
static void on_said(const char *line)
{
    locked |= strstr(line, "assphrase") != NULL;
    fprintf(stderr, "archive: %s\n", line);
}

static bool extract(char *text, size_t size) // into a new folder, dest; what to say about it goes into text
{
    int rc = -1, n = 1;
    snprintf(dest, sizeof(dest), "%s", folder);
    while ((rc = mkdir(dest, 0755)) < 0 && errno == EEXIST && n < 9999 && snprintf(dest, sizeof(dest), "%s (%d)", folder, ++n) < (int)sizeof(dest))
        ;
    locked = false;
    if (rc == 0)
    {
        // a password, if only a wrong one: without it bsdtar asks for one, again and again
        char *args[] = { "tar", "-xf", path, "-C", dest, is_zip() ? "--passphrase" : NULL, "none", NULL };
        rc = run_tar(args, on_said);
        if (rc != 0)
            trash_remove_tree(dest); // no half folders
    }
    snprintf(text, size, rc == 0 ? _("Extracted into %s") : locked ? _("%s has a password. Such archives can't be extracted yet.") : _("Could not extract into %s"),
             rc != 0 && locked ? path : dest);
    return rc == 0;
}

static void on_extract(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char text[PATH_MAX + 80];
    extract(text, sizeof(text));
    vui_label_set_text(status, text);
}

int main(int argc, char **argv)
{
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0, alone = argc > 1 && strcmp(argv[1], "--extract") == 0;
    if (argc < 2 + (test || alone))
    {
        fprintf(stderr, "usage: archive [--extract] FILE\n");
        return 2;
    }
    snprintf(path, sizeof(path), "%s", argv[argc - 1]);
    // the folder: the name without .tar.*, .tgz or .zip, beside it
    snprintf(folder, sizeof(folder), "%s", path);
    char *base = strrchr(folder, '/') ? strrchr(folder, '/') + 1 : folder, *cut = strstr(base, ".tar"), *dot = strrchr(base, '.');
    if (cut == NULL && dot && (strcasecmp(dot, ".tgz") == 0 || strcasecmp(dot, ".zip") == 0))
        cut = dot;
    if (cut && cut != base)
        *cut = '\0';
    else
        strncat(folder, ".d", sizeof(folder) - strlen(folder) - 1);
    char said[PATH_MAX + 80];
    if (alone)
    {
        bool ok = extract(said, sizeof(said));
        if (!ok)
            fprintf(stderr, "%s\n", said);
        return !ok;
    }

    vui_window *win = vui_window_new(_("Archive"), 520, 0);
    if (win == NULL)
        return 1;
    char title[PATH_MAX + 16];
    snprintf(title, sizeof(title), "%s - %s", base, _("Archive"));
    vui_window_set_title(win, title);
    vui_widget *bar = vui_toolbar(win);
    vui_toolbar_title(bar);
    out = vui_tool(bar, _("Extract"), "installer", on_extract, NULL);
    vui_button_set_default(out);
    status = vui_label(vui_root(win), "");
    list = vui_list(vui_root(win), 16, NULL, NULL);
    vui_expand(list);
    list_entries();
    if (test)
    {
        bool ok = extract(said, sizeof(said));
        printf("archive-selftest: %d entries, extract %d, into %s\n", entries, !ok, dest);
        return 0;
    }
    return vui_run(win);
}
