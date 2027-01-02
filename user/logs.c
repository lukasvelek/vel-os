// Logs (M37f): the kernel log (/dev/kmsg) and the files of /var/log, picked on the left, their last lines on the right;
// the filter keeps the lines that contain its text. Reload reads the log again.
// logs --selftest reads the kernel log and filters it (make test).
// shortcut: the last 2000 lines of a log, read whole each time; no following as it grows (Reload)
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <velos/vui.h>

#define MAX_LINES 2000
#define MAX_LOGS 64

static char *logs[MAX_LOGS]; // paths; [0] is /dev/kmsg
static int nlogs;
static char *lines[MAX_LINES];
static int nlines;
static vui_widget *sources, *view, *filter;

static void find_logs(void)
{
    logs[nlogs++] = strdup("/dev/kmsg");
    DIR *d = opendir("/var/log");
    for (struct dirent *e; d && (e = readdir(d)) && nlogs < MAX_LOGS;)
        if (e->d_name[0] != '.')
        {
            char *p = malloc(strlen(e->d_name) + 10);
            sprintf(p, "/var/log/%s", e->d_name);
            logs[nlogs++] = p;
        }
    if (d)
        closedir(d);
}

static void load(const char *path) // the last MAX_LINES lines
{
    while (nlines)
        free(lines[--nlines]);
    FILE *f = fopen(path, "r");
    char buf[512];
    int first = 0; // a ring until the end
    while (f && fgets(buf, sizeof(buf), f))
    {
        buf[strcspn(buf, "\n")] = '\0';
        if (nlines < MAX_LINES)
            lines[nlines++] = strdup(buf);
        else
        {
            free(lines[first]);
            lines[first] = strdup(buf);
            first = (first + 1) % MAX_LINES;
        }
    }
    if (f)
        fclose(f);
    if (first) // oldest first
    {
        char *tmp[MAX_LINES];
        for (int i = 0; i < MAX_LINES; i++)
            tmp[i] = lines[(first + i) % MAX_LINES];
        memcpy(lines, tmp, sizeof(tmp));
    }
}

static int show(void) // the lines that pass the filter, into the view; how many
{
    const char *want = vui_textbox_text(filter);
    vui_list_clear(view);
    int n = 0;
    for (int i = 0; i < nlines; i++)
        if (want[0] == '\0' || strstr(lines[i], want))
            vui_list_add(view, lines[i]), n++;
    if (n)
        vui_list_select(view, n - 1); // the newest in sight
    return n;
}

static void pick(int i)
{
    if (i < 0 || i >= nlogs)
        return;
    load(logs[i]);
    show();
}

static void on_source(vui_widget *w, void *ctx) { (void)ctx; pick(vui_list_selected(w)); }
static void on_filter(vui_widget *w, void *ctx) { (void)w, (void)ctx; show(); }
static void on_reload(vui_widget *w, void *ctx) { (void)w, (void)ctx; pick(vui_list_selected(sources)); }

int main(int argc, char **argv)
{
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    vui_window *win = vui_window_new(_("Logs"), 720, 440);
    if (win == NULL)
        return 1;
    vui_widget *bar = vui_toolbar(win);
    vui_toolbar_title(bar);
    filter = vui_textbox(bar, 24);
    vui_textbox_placeholder(filter, _("Filter"), true);
    vui_name(filter, _("Filter"));
    vui_textbox_on_change(filter, on_filter, NULL);
    vui_tool(bar, _("Reload"), "reload", on_reload, NULL);
    vui_widget *row = vui_hbox(vui_root(win));
    vui_box_set(vui_root(win), 0, 0);
    vui_box_set(row, 0, 0);
    vui_expand(row);
    sources = vui_list(row, 16, on_source, NULL);
    vui_list_sidebar(sources);
    vui_name(sources, _("Logs"));
    row = vui_hbox(row);
    vui_expand(row);
    view = vui_list(row, 18, NULL, NULL);
    vui_expand(view);
    find_logs();
    for (int i = 0; i < nlogs; i++)
        vui_list_add(sources, i == 0 ? "Kernel" : logs[i] + 9);
    vui_list_select(sources, 0);
    vui_focus(sources);
    pick(0);
    if (test)
    {
        int all = vui_list_count(view);
        vui_textbox_set_text(filter, "vel");
        int some = show();
        vui_textbox_set_text(filter, "no line has this 7f3a");
        int none = show();
        bool ok = all > 5 && some > 0 && some <= all && none == 0;
        printf(ok ? "logs-selftest: ok\n" : "logs-selftest: %d lines, %d with vel, %d with nonsense\n", all, some, none);
        return !ok;
    }
    return vui_run(win);
}
