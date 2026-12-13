// Package store (M28g): the packages of the last index `vpkg update` fetched (/var/cache/vpkg/index), with
// the installed ones marked. Install, Remove and Update Index run `sudo vpkg ...` in a terminal window (vpkg
// needs root; sudo asks for the password there). The list refreshes every 2 seconds, so a finished install
// shows; an app a package puts in /usr/share/apps then appears in the panel.
// `store --run ARGS...` is that terminal's program: it runs `sudo vpkg ARGS` and waits for Enter.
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

// M36c: what the panel's `vupdate check` found (/tmp/vupdate-<uid>/result): "update available: N" or "up to date: N"
static const char *system_line(char *buf, size_t size)
{
    char path[64], line[64] = "";
    snprintf(path, sizeof(path), "/tmp/vupdate-%d/result", (int)getuid());
    FILE *f = fopen(path, "r");
    if (f == NULL || fgets(line, sizeof(line), f) == NULL)
        snprintf(buf, size, "System: not checked yet");
    else
    {
        line[strcspn(line, "\n")] = '\0';
        snprintf(buf, size, "System: %s", line);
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
    vui_label_set_text(status, n ? "[x] installed" : "No index yet: Update Index fetches it.");
    char sys[80];
    vui_label_set_text(system_status, system_line(sys, sizeof(sys)));
}

static void run_vpkg(const char *verb, const char *name)
{
    char cmd[200];
    snprintf(cmd, sizeof(cmd), "term /bin/store --run %s %s", verb, name ? name : "");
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

// the terminal's program
static int run_in_terminal(char **args)
{
    char *argv[8] = { "/bin/sudo", "/bin/vpkg" };
    if (strcmp(args[0], "system-update") == 0) // M36c: the kernel update, not a package
    {
        argv[1] = "/bin/vupdate";
        args[0] = "fetch";
    }
    int n = 2;
    for (; args[n - 2] && n < 6; n++)
        argv[n] = args[n - 2];
    argv[n] = NULL;
    pid_t pid = fork();
    if (pid == 0)
    {
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    printf("\n%s. Press Enter to close.\n", WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "Done" : "Failed");
    getchar();
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "--run") == 0)
        return run_in_terminal(argv + 2);
    vui_window *win = vui_window_new("Store", 480, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    list = vui_list(root, 14, NULL, NULL);
    vui_widget *bar = vui_hbox(root);
    vui_button(bar, "Install", on_install, NULL);
    vui_button(bar, "Remove", on_install, (void *)1);
    vui_button(bar, "Update Index", on_update, NULL);
    vui_button(bar, "System Update", on_system_update, NULL);
    status = vui_label(root, "");
    system_status = vui_label(root, "");
    refresh(win, NULL);
    vui_timer(win, 2000, true, refresh, NULL);
    return vui_run(win);
}
