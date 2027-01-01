// Package store (M28g): the packages of the last index `vpkg update` fetched (/var/cache/vpkg/index), with
// the installed ones marked. Install, Remove and Update Index run `vpkg ...` through vauth (M53c), which asks for
// the administrator password in a window. The list refreshes every 2 seconds, so a finished install shows; an app
// a package puts in /usr/share/apps then appears in the panel.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>

#define MAX_PKGS 256

static vui_widget *list, *status, *system_status;
static char names[MAX_PKGS][64];

static bool installed(const char *name)
{
    char path[128];
    struct stat st;
    snprintf(path, sizeof(path), "/var/lib/vpkg/%s", name);
    return stat(path, &st) == 0;
}

// M36c: what the vupdate-check service found (/var/cache/vupdate-check/result): "update available: N" or "up to date: N"
static const char *system_line(char *buf, size_t size)
{
    char line[64] = "";
    FILE *f = fopen("/var/cache/vupdate-check/result", "r");
    if (f == NULL || fgets(line, sizeof(line), f) == NULL)
        snprintf(buf, size, "%s", _("System: not checked yet"));
    else
    {
        line[strcspn(line, "\n")] = '\0';
        int version = 0;
        if (sscanf(line, "update available: %d", &version) == 1)
            snprintf(buf, size, _("System: version %d is available"), version);
        else
            snprintf(buf, size, "%s", strncmp(line, "up to date", 10) == 0 ? _("System: up to date") : line);
    }
    if (f)
        fclose(f);
    return buf;
}

// reads the index: blocks of `key = value` lines, a blank line after each package
static void refresh(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    int keep = vui_list_selected(list), n = 0;
    FILE *f = fopen("/var/cache/vpkg/index", "r");
    vui_list_clear(list);
    char line[300], name[64] = "", version[64] = "", desc[160] = "";
    while (f && n < MAX_PKGS)
    {
        bool got = fgets(line, sizeof(line), f) != NULL;
        line[strcspn(line, "\n")] = '\0';
        if (got && line[0] != '\0')
        {
            sscanf(line, "name = %63s", name);
            sscanf(line, "version = %63s", version);
            if (strncmp(line, "desc = ", 7) == 0)
                snprintf(desc, sizeof(desc), "%s", line + 7);
            continue;
        }
        if (name[0])
        {
            char row[320];
            snprintf(names[n++], 64, "%s", name);
            snprintf(row, sizeof(row), "%s %s  %s  %s", installed(name) ? "[x]" : "[ ]", name, version, desc);
            vui_list_add(list, row);
        }
        name[0] = version[0] = desc[0] = '\0';
        if (!got)
            break;
    }
    if (f)
        fclose(f);
    if (keep >= 0 && keep < n)
        vui_list_select(list, keep);
    vui_label_set_text(status, n ? _("[x] installed") : _("No index yet: Update Index fetches it."));
    char sys[80];
    vui_label_set_text(system_status, system_line(sys, sizeof(sys)));
}

static void run_vpkg(const char *verb, const char *name)
{
    char cmd[200];
    if (strcmp(verb, "system-update") == 0) // M36c: the kernel update, not a package
        snprintf(cmd, sizeof(cmd), "vauth /bin/vupdate fetch");
    else
        snprintf(cmd, sizeof(cmd), "vauth /bin/vpkg %s %s", verb, name ? name : "");
    wm_spawn(cmd);
}

static void on_update(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    run_vpkg("update", NULL);
}

static void on_system_update(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    run_vpkg("system-update", NULL);
}

static void on_install(vui_widget *w, void *remove)
{
    (void)w;
    int i = vui_list_selected(list);
    if (i >= 0)
        run_vpkg(remove ? "remove" : "install", names[i]);
}

int main(void)
{
    vui_window *win = vui_window_new(_("Store"), 480, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    list = vui_list(root, 14, NULL, NULL);
    vui_expand(list);
    vui_widget *bar = vui_hbox(root);
    vui_button(bar, _("Install"), on_install, NULL);
    vui_button(bar, _("Remove"), on_install, (void *)1);
    vui_button(bar, _("Update Index"), on_update, NULL);
    vui_button(bar, _("System Update"), on_system_update, NULL);
    status = vui_label(root, "");
    system_status = vui_label(root, "");
    refresh(win, NULL);
    vui_timer(win, 2000, true, refresh, NULL);
    return vui_run(win);
}
