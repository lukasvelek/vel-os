// Archives (M37f): archive FILE. The entries of a tar archive, plain or compressed with gzip, xz or zstd (tar picks the
// decompressor by the suffix), and Extract, which unpacks it into a folder beside it named after it. The file manager
// opens .tar, .tgz, .gz, .xz and .zst files here (/usr/share/associations).
// archive --selftest FILE lists and extracts FILE and prints what it found (make test).
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/vui.h>

static char path[PATH_MAX], dest[PATH_MAX];
static vui_widget *list, *status;

// runs tar with args, its output line by line to each(line); tar's exit status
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
        execv("/usr/bin/tar", args);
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
    snprintf(text, sizeof(text), rc == 0 ? vui_trn("%d entry", "%d entries", entries) : _("Not an archive tar can read"), entries);
    vui_label_set_text(status, text);
}

static void say(const char *line) { printf("archive: %s\n", line); }

static int extract(bool verbose) // into dest, made first; tar's status (its messages printed if verbose)
{
    if (mkdir(dest, 0755) < 0 && errno != EEXIST)
        return -1;
    char *args[] = { "tar", "-xf", path, "-C", dest, NULL };
    return run_tar(args, verbose ? say : NULL);
}

static void on_extract(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char text[PATH_MAX + 32];
    snprintf(text, sizeof(text), extract(false) == 0 ? _("Extracted into %s") : _("Could not extract into %s"), dest);
    vui_label_set_text(status, text);
}

int main(int argc, char **argv)
{
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    if (argc < 2 + test)
    {
        fprintf(stderr, "usage: archive FILE\n");
        return 2;
    }
    snprintf(path, sizeof(path), "%s", argv[1 + test]);
    // the folder: the name without .tar.* or .tgz, beside it
    snprintf(dest, sizeof(dest), "%s", path);
    char *base = strrchr(dest, '/') ? strrchr(dest, '/') + 1 : dest, *cut = strstr(base, ".tar");
    if (cut == NULL)
        cut = strstr(base, ".tgz");
    if (cut && cut != base)
        *cut = '\0';
    else
        strncat(dest, ".d", sizeof(dest) - strlen(dest) - 1);

    vui_window *win = vui_window_new(_("Archive"), 520, 0);
    if (win == NULL)
        return 1;
    char title[PATH_MAX + 16];
    snprintf(title, sizeof(title), "%s - %s", base, _("Archive"));
    vui_window_set_title(win, title);
    vui_widget *bar = vui_hbox(vui_root(win));
    vui_button_set_default(vui_button(bar, _("Extract"), on_extract, NULL));
    status = vui_label(bar, "");
    list = vui_list(vui_root(win), 16, NULL, NULL);
    vui_expand(list);
    list_entries();
    if (test)
    {
        int rc = extract(true);
        printf("archive-selftest: %d entries, extract %d, into %s\n", entries, rc, dest);
        return 0;
    }
    return vui_run(win);
}
