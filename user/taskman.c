// Task manager (M28f): the processes from /proc, refreshed every second; End sends SIGTERM to the selected one. On a machine in a
// cluster (M57a) also its nodes, as `vcluster nodes` finds them.
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <velos/vui.h>

static vui_widget *list, *memory, *cluster; // cluster NULL: this machine is in none
static int pids[256];

static void cluster_tick(void) // each second: takes what vcluster said so far. It may take 20 s when a node is off, so nothing waits for it
{
    static FILE *run;
    static char said[8192];
    static size_t len;
    static int rest;
    if (run == NULL)
    {
        if (rest-- > 0 || (run = popen("vcluster nodes", "r")) == NULL)
            return;
        fcntl(fileno(run), F_SETFL, O_NONBLOCK);
        len = 0;
    }
    ssize_t n;
    while (len < sizeof(said) - 1 && (n = read(fileno(run), said + len, sizeof(said) - 1 - len)) > 0)
        len += (size_t)n;
    if (len < sizeof(said) - 1 && n < 0)
        return; // more comes
    pclose(run);
    run = NULL, rest = 5, said[len] = '\0';
    int keep = vui_list_selected(cluster);
    vui_list_clear(cluster);
    char *next = said;
    strsep(&next, "\n"); // the headings
    for (char *line; (line = strsep(&next, "\n")) != NULL && *line;)
    {
        char name[64], row[160];
        int cpus, load, jobs;
        long mem;
        if (sscanf(line, "%63s %*s %d %d %d %ld", name, &cpus, &load, &jobs, &mem) == 5)
            snprintf(row, sizeof(row), _("%s: %d of %d processors busy, %ld MiB free"), name, load < cpus ? load : cpus, cpus, mem);
        else if (sscanf(line, "%63s", name) == 1)
            snprintf(row, sizeof(row), _("%s: does not answer"), name);
        else
            continue;
        vui_list_add(cluster, row);
    }
    if (keep >= 0 && keep < vui_list_count(cluster))
        vui_list_select(cluster, keep);
}

static void refresh(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    int keep = vui_list_selected(list) >= 0 ? pids[vui_list_selected(list)] : -1, n = 0, sel = -1;
    vui_list_clear(list);
    DIR *proc = opendir("/proc");
    for (struct dirent *d; proc && (d = readdir(proc)) != NULL && n < 256;)
    {
        if (!isdigit((unsigned char)d->d_name[0]))
            continue;
        char path[300], line[128], name[64] = "?", state = '?', row[128];
        snprintf(path, sizeof(path), "/proc/%s/status", d->d_name);
        FILE *f = fopen(path, "r");
        if (f == NULL)
            continue; // it exited since readdir
        while (fgets(line, sizeof(line), f))
        {
            sscanf(line, "Name:\t%63[^\n]", name);
            sscanf(line, "State:\t%c", &state);
        }
        fclose(f);
        pids[n] = atoi(d->d_name);
        snprintf(row, sizeof(row), "%5d  %c  %s", pids[n], state, name);
        vui_list_add(list, row);
        if (pids[n] == keep)
            sel = n;
        n++;
    }
    if (proc)
        closedir(proc);
    if (sel >= 0)
        vui_list_select(list, sel);

    long total = 0, avail = 0, stotal = 0, sfree = 0; // kB
    char line[96], text[96];
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f))
    {
        sscanf(line, "MemTotal: %ld", &total);
        sscanf(line, "MemFree: %ld", &avail);
        sscanf(line, "SwapTotal: %ld", &stotal);
        sscanf(line, "SwapFree: %ld", &sfree);
    }
    if (f)
        fclose(f);
    int len = snprintf(text, sizeof(text), _("Memory used %ld MiB of %ld MiB"), (total - avail) / 1024, total / 1024);
    if (stotal > 0) // M65
        snprintf(text + len, sizeof(text) - (size_t)len, _(", swap %ld of %ld MiB"), (stotal - sfree) / 1024, stotal / 1024);
    vui_label_set_text(memory, text);
    if (cluster)
        cluster_tick();
}

static void on_end(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    int i = vui_list_selected(list);
    if (i >= 0 && pids[i] > 1)
        kill(pids[i], SIGTERM);
}

int main(void)
{
    vui_window *win = vui_window_new(_("Tasks"), 360, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    list = vui_list(root, 14, NULL, NULL);
    memory = vui_label(root, "");
    vui_widget *bar = vui_hbox(root);
    vui_button(bar, _("End task"), on_end, NULL);
    if (access("/var/lib/vcluster/client/key", R_OK) == 0) // only who may give out work may ask the nodes
    {
        vui_label(root, _("Cluster"));
        cluster = vui_list(root, 5, NULL, NULL);
    }
    refresh(win, NULL);
    vui_timer(win, 1000, true, refresh, NULL);
    return vui_run(win);
}
