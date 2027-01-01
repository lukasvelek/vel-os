// Task manager (M28f): the processes from /proc, refreshed every second; End sends SIGTERM to the selected one. On a machine in a
// cluster (M57a) also its nodes, as `vcluster nodes` finds them.
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <velos/vui.h>

static vui_widget *list, *memory, *end, *cluster; // cluster NULL: this machine is in none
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

static void can_end(void) // what is selected is a program, and not the first one
{
    int i = vui_list_selected(list);
    vui_enable(end, i >= 0 && pids[i] > 1);
}

static void refresh(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    static struct { int pid; long cpu; } before[256]; // each process's processor time at the last refresh, in ms
    static int nbefore;
    static long long then;
    long cpus[256];
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000, all = (now - then) * sysconf(_SC_NPROCESSORS_ONLN);
    int keep = vui_list_selected(list) >= 0 ? pids[vui_list_selected(list)] : -1, n = 0, sel = -1;
    vui_list_clear(list);
    DIR *proc = opendir("/proc");
    for (struct dirent *d; proc && (d = readdir(proc)) != NULL && n < 256;)
    {
        if (!isdigit((unsigned char)d->d_name[0]))
            continue;
        char path[300], line[128], name[64] = "?", state = '?', row[256], share[16] = "";
        long rss = 0;
        cpus[n] = 0;
        snprintf(path, sizeof(path), "/proc/%s/status", d->d_name);
        FILE *f = fopen(path, "r");
        if (f == NULL)
            continue; // it exited since readdir
        while (fgets(line, sizeof(line), f))
        {
            sscanf(line, "Name:\t%63[^\n]", name);
            sscanf(line, "State:\t%c", &state);
            sscanf(line, "VmRSS:\t%ld", &rss);
            sscanf(line, "CpuTime:\t%ld", &cpus[n]);
        }
        fclose(f);
        pids[n] = atoi(d->d_name);
        for (int i = 0; i < nbefore && all > 0; i++) // of all the processors; none yet for a new process
            if (before[i].pid == pids[n])
                snprintf(share, sizeof(share), "%lld %%", (cpus[n] - before[i].cpu) * 100 / all);
        snprintf(row, sizeof(row), "%s\t%d\t%s\t%ld.%ld MiB\t%s", name, pids[n], state == 'T' ? _("Stopped") : state == 'Z' ? _("Zombie") : _("Running"),
                 rss / 1024, rss % 1024 * 10 / 1024, share);
        vui_list_add(list, row);
        if (pids[n] == keep)
            sel = n;
        n++;
    }
    if (proc)
        closedir(proc);
    for (int i = 0; i < n; i++)
        before[i].pid = pids[i], before[i].cpu = cpus[i];
    nbefore = n, then = now;
    if (sel >= 0)
        vui_list_select(list, sel);
    can_end();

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

static void on_select(vui_widget *w, void *ctx) { (void)w, (void)ctx; can_end(); }

static void on_end(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    int i = vui_list_selected(list);
    if (i >= 0 && pids[i] > 1)
        kill(pids[i], SIGTERM);
}

int main(void)
{
    vui_window *win = vui_window_new(_("Tasks"), 460, 0);
    if (win == NULL)
        return 1;
    vui_widget *bar = vui_toolbar(win), *root = vui_root(win);
    vui_toolbar_title(bar);
    end = vui_tool(bar, _("End task"), "stop", on_end, NULL);
    static const struct vui_column columns[] = { { N_("Name"), 0, false }, { N_("PID"), 60, true }, { N_("State"), 90, false },
                                                { N_("Memory"), 90, true }, { N_("CPU"), 70, true } };
    list = vui_list(root, 14, on_select, NULL);
    vui_expand(list);
    vui_list_columns(list, columns, 5);
    memory = vui_label(root, "");
    if (access("/var/lib/vcluster/client/key", R_OK) == 0) // only who may give out work may ask the nodes
    {
        vui_label(root, _("Cluster"));
        cluster = vui_list(root, 5, NULL, NULL);
    }
    refresh(win, NULL);
    vui_timer(win, 1000, true, refresh, NULL);
    return vui_run(win);
}
