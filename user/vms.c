// Virtual machines (M52a): makes, starts and stops QEMU's (the qemu port). Each is a folder ~/VMs/NAME with `config` (lines of
// key=value), disk.qcow2, `monitor` (QEMU's command socket while it runs) and `log` (what QEMU said the last time).
//   vms                 the window
//   vms --run NAME      becomes QEMU, in the window wm gave it (WM_REQ_SPAWN)
//   vms --selftest      checks the configuration, QEMU's arguments and the windows, in /tmp
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include <velos/wm.h>

#define FIRMWARE "/usr/share/qemu/"

struct vm { char name[40], disc[PATH_MAX]; int memory, cpus, uefi; }; // memory in MB; disc: an ISO file, or ""

static char base[PATH_MAX]; // ~/VMs
static vui_window *win, *form;
static vui_widget *list, *picture, *details, *status, *start_button, *start_word, *shut_button, *off_button, *disc_button, *delete_button, *name_box, *memory_choice, *cpu_choice, *size_choice, *uefi_box, *disc_label;
static char new_disc[PATH_MAX];
static char starting[40]; // the machine that Start was pressed for, until it runs or QEMU says why not
static int start_ticks;

static const char *const memories[] = { "512 MB", "1 GB", "2 GB", "4 GB" };
static const char *const cpus[] = { "1", "2", "4" };
static const char *const sizes[] = { "8 GB", "16 GB", "32 GB", "64 GB" };

static bool name_ok(const char *s) // one word on wm's command line, and a folder's name
{
    size_t n = strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-");
    return n > 0 && s[n] == '\0' && n < sizeof(((struct vm *)0)->name) && s[0] != '.' && s[0] != '-';
}

static bool enter(const char *name) // into its folder: a socket's path must be short, a relative one is
{
    return name_ok(name) && chdir(base) == 0 && chdir(name) == 0;
}

static bool load(const char *name, struct vm *v)
{
    *v = (struct vm){ .memory = 1024, .cpus = 1 };
    FILE *f = enter(name) ? fopen("config", "r") : NULL;
    if (f == NULL)
        return false;
    snprintf(v->name, sizeof(v->name), "%s", name);
    char line[PATH_MAX + 16];
    while (fgets(line, sizeof(line), f) != NULL)
    {
        line[strcspn(line, "\n")] = '\0';
        sscanf(line, "memory=%d", &v->memory);
        sscanf(line, "cpus=%d", &v->cpus);
        sscanf(line, "uefi=%d", &v->uefi);
        if (strncmp(line, "disc=", 5) == 0)
            snprintf(v->disc, sizeof(v->disc), "%s", line + 5);
    }
    fclose(f);
    if (v->memory < 16 || v->memory > 1 << 20)
        v->memory = 1024;
    if (v->cpus < 1 || v->cpus > 64)
        v->cpus = 1;
    return true;
}

static bool save(const struct vm *v)
{
    FILE *f = enter(v->name) ? fopen("config.new", "w") : NULL;
    if (f == NULL)
        return false;
    fprintf(f, "memory=%d\ncpus=%d\nuefi=%d\ndisc=%s\n", v->memory, v->cpus, v->uefi, v->disc);
    return fclose(f) == 0 && rename("config.new", "config") == 0;
}

// QEMU's arguments, from the machine's folder: how many
static int arguments(const struct vm *v, char **argv, int max)
{
    static char memory[16], count[16], disc[2 * PATH_MAX + 32];
    int n = 0;
#define ADD(...) do { const char *more[] = { __VA_ARGS__ }; \
        for (size_t i = 0; i < sizeof(more) / sizeof(*more) && n < max - 1; i++) argv[n++] = (char *)more[i]; } while (0)
    snprintf(memory, sizeof(memory), "%d", v->memory);
    snprintf(count, sizeof(count), "%d", v->cpus);
    ADD("/usr/bin/qemu-system-x86_64", "-name", v->name, "-M", "q35", "-accel", "kvm", "-accel", "tcg", "-cpu", "max", "-m", memory, "-smp", count, "-display", "sdl",
        "-vga", "none", "-device", "VGA,xres=1280,yres=720", // fits under the panel and the title on a 1280x800 screen
        "-drive", "file=disk.qcow2,if=none,id=disk,format=qcow2", "-device", "virtio-blk-pci,drive=disk,disable-legacy=on", // VEL OS as a guest wants
        "-netdev", "user,id=net", "-device", "virtio-net-pci,netdev=net,disable-legacy=on", "-device",                     // virtio 1.0
        "virtio-rng-pci,disable-legacy=on", "-device", "qemu-xhci", "-device", "usb-tablet",
        "-monitor", "unix:monitor,server=on,wait=off");
    if (v->uefi)
        ADD("-drive", "if=pflash,format=raw,unit=0,readonly=on,file=" FIRMWARE "edk2-x86_64-code.fd", "-drive", "if=pflash,format=raw,unit=1,file=uefi-vars.fd");
    if (v->disc[0] != '\0')
    {
        char *o = disc + sprintf(disc, "media=cdrom,readonly=on,file="); // QEMU wants a comma in a file's name twice
        for (const char *s = v->disc; *s; s++)
        {
            if (*s == ',')
                *o++ = ',';
            *o++ = *s;
        }
        *o = '\0';
        ADD("-drive", disc, "-boot", "order=dc");
    }
#undef ADD
    argv[n] = NULL;
    return n;
}

static int run(const char *name)
{
    struct vm v;
    char *argv[64];
    if (!load(name, &v))
        return 1;
    int log = open("log", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (log >= 0)
    {
        dup2(log, 1);
        dup2(log, 2);
        if (log > 2)
            close(log);
    }
    arguments(&v, argv, 64);
    execv(argv[0], argv);
    perror(argv[0]);
    return 1;
}

static int monitor(const char *name) // a connection to its QEMU, or -1: it is not running
{
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "monitor" };
    int s = enter(name) ? socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0) : -1;
    if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) < 0)
    {
        close(s);
        s = -1;
    }
    return s;
}

static bool running(const char *name)
{
    int s = monitor(name);
    if (s >= 0)
        close(s);
    return s >= 0;
}

static void tell(const char *name, const char *command)
{
    int s = monitor(name);
    if (s < 0)
        return;
    char hello[256];
    read(s, hello, sizeof(hello)); // QEMU takes commands after its greeting
    write(s, command, strlen(command));
    usleep(100000); // or it drops what it has not read when the socket closes
    close(s);
}

static const char *selected(void)
{
    int i = vui_list_selected(list);
    return i >= 0 ? vui_list_item(list, i) : NULL;
}

static void show(void)
{
    struct vm v;
    char text[PATH_MAX + 200];
    const char *name = selected();
    bool there = name != NULL && load(name, &v), on = there && running(name);
    vui_enable(start_button, there && !on);
    start_word->flags = there && !on ? start_word->flags & ~VUI_HIDDEN : start_word->flags | VUI_HIDDEN;
    vui_changed(start_word);
    vui_enable(shut_button, on);
    vui_enable(off_button, on);
    vui_enable(disc_button, there);
    vui_enable(delete_button, name != NULL && !on);
    if (!there)
    {
        vui_wrap(text, sizeof(text), name == NULL ? _("New makes a virtual machine: a computer in a window, with a disk of its own.") : _("Its configuration is gone."), VUI_NORMAL, 300);
        vui_label_set_text(details, text);
        vui_label_set_text(status, " ");
        return;
    }
    const char *slash = strrchr(v.disc, '/');
    snprintf(text, sizeof(text), _("%d MB of memory, processors: %d, %s"), v.memory, v.cpus, v.uefi ? "UEFI" : "BIOS");
    vui_label_set_text(details, text);
    snprintf(text, sizeof(text), "%s  %s%s", on ? _("Running") : _("Turned off"), v.disc[0] ? _("Disc: ") : "", slash ? slash + 1 : v.disc);
    vui_label_set_text(status, text);
}

static void refresh(const char *select)
{
    char keep[40] = "";
    if (select == NULL && selected() != NULL)
        snprintf(keep, sizeof(keep), "%s", selected());
    if (select == NULL)
        select = keep;
    vui_list_clear(list);
    DIR *d = opendir(base);
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
    {
        struct vm v;
        if (!load(e->d_name, &v))
            continue;
        int i = vui_list_add(list, e->d_name);
        vui_list_icon(list, i, "vms");
        if (strcmp(e->d_name, select) == 0)
            vui_list_select(list, i);
    }
    if (d != NULL)
        closedir(d);
    if (vui_list_selected(list) < 0 && vui_list_count(list) > 0)
        vui_list_select(list, 0);
    show();
}

static void on_list(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    show();
}

static bool complaint(const char *name, char *text, size_t max) // what QEMU said the last time
{
    int fd = enter(name) ? open("log", O_RDONLY) : -1;
    ssize_t n = fd >= 0 ? read(fd, text, max - 1) : -1;
    if (fd >= 0)
        close(fd);
    text[n > 0 ? n : 0] = '\0';
    return n > 0;
}

static void on_tick(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    char text[400];
    show();
    if (starting[0] == '\0')
        return;
    if (!running(starting) && ++start_ticks < 5)
    {
        if (!complaint(starting, text, sizeof(text)))
            return; // still loading, or nothing to tell
        vui_message_box(_("It did not start"), text);
    }
    starting[0] = '\0';
}

static void on_start(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char command[80];
    const char *name = selected();
    if (name == NULL)
        return;
    if (running(name))
    {
        vui_message_box(_("Virtual machines"), _("It is running already."));
        return;
    }
    if (enter(name))
        unlink("log");
    snprintf(starting, sizeof(starting), "%s", name);
    start_ticks = 0;
    snprintf(command, sizeof(command), "vms --run %s", name);
    wm_spawn(command);
}

static void on_shutdown(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (selected() != NULL)
        tell(selected(), "system_powerdown\n");
}

static void yes_off(void *ctx)
{
    (void)ctx;
    if (selected() != NULL)
        tell(selected(), "quit\n");
}

static void on_off(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (selected() != NULL && running(selected()))
        vui_confirm(_("Turn off"), _("Turn it off as if the plug was pulled? What it has not saved is lost."), _("Turn off"), yes_off, NULL);
}

static void yes_delete(void *ctx)
{
    (void)ctx;
    static const char *const files[] = { "config", "config.new", "disk.qcow2", "uefi-vars.fd", "monitor", "log" };
    const char *name = selected();
    if (name == NULL || running(name) || !enter(name))
        return;
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); i++)
        unlink(files[i]);
    if (chdir(base) == 0)
        rmdir(name); // stays if the user put something else there
    refresh("");
}

static void on_delete(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char text[200];
    if (selected() == NULL)
        return;
    if (running(selected()))
    {
        vui_message_box(_("Virtual machines"), _("Turn it off first."));
        return;
    }
    snprintf(text, sizeof(text), _("Delete %s and everything on its disk?"), selected());
    vui_confirm(_("Delete"), text, _("Delete"), yes_delete, NULL);
}

static void disc_chosen(const char *path, void *ctx)
{
    (void)ctx;
    struct vm v;
    if (selected() == NULL || !load(selected(), &v))
        return;
    snprintf(v.disc, sizeof(v.disc), "%s", path);
    save(&v);
    show();
}

static const char *home(void)
{
    return getenv("HOME") ? getenv("HOME") : "/";
}

static void on_disc(vui_widget *w, void *ctx) // puts one in, or takes out the one that is there
{
    (void)w, (void)ctx;
    struct vm v;
    if (selected() == NULL || !load(selected(), &v))
        return;
    if (v.disc[0] != '\0')
        disc_chosen("", NULL);
    else
        vui_file_dialog(_("Choose a disc image"), false, home(), ".iso .img", disc_chosen, NULL);
}

// ---- a new one ----

static void form_close(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    if (form != NULL)
        vui_window_close(form);
    form = NULL;
}

static bool copy(const char *from, const char *to)
{
    char buf[65536];
    int in = open(from, O_RDONLY), out = in >= 0 ? open(to, O_WRONLY | O_CREAT | O_TRUNC, 0600) : -1;
    ssize_t n = -1;
    while (out >= 0 && (n = read(in, buf, sizeof(buf))) > 0 && write(out, buf, (size_t)n) == n)
        ;
    if (in >= 0)
        close(in);
    return out >= 0 && close(out) == 0 && n == 0;
}

static bool create(const struct vm *v, const char *size) // size: as qemu-img takes it, "16G"
{
    if (!name_ok(v->name) || (mkdir(base, 0700) < 0 && errno != EEXIST) || chdir(base) < 0 || mkdir(v->name, 0700) < 0 || !enter(v->name))
        return false;
    int st = -1;
    pid_t pid = fork();
    if (pid == 0)
    {
        execl("/usr/bin/qemu-img", "qemu-img", "create", "-q", "-f", "qcow2", "disk.qcow2", size, (char *)NULL);
        _exit(127);
    }
    while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return st == 0 && (!v->uefi || copy(FIRMWARE "edk2-i386-vars.fd", "uefi-vars.fd")) && save(v);
}

static void on_create(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    static const int mb[] = { 512, 1024, 2048, 4096 }, count[] = { 1, 2, 4 };
    static const char *const gb[] = { "8G", "16G", "32G", "64G" };
    struct vm v = { .memory = mb[vui_choice_selected(memory_choice)], .cpus = count[vui_choice_selected(cpu_choice)], .uefi = vui_checkbox_checked(uefi_box) };
    const char *name = vui_textbox_text(name_box);
    if (!name_ok(name))
    {
        vui_message_box(_("New virtual machine"), _("A name has letters, digits, dots and dashes, and no spaces."));
        return;
    }
    snprintf(v.name, sizeof(v.name), "%s", name);
    snprintf(v.disc, sizeof(v.disc), "%s", new_disc);
    if (!create(&v, gb[vui_choice_selected(size_choice)]))
    {
        vui_message_box(_("New virtual machine"), _("It could not be made: is there one with this name, or is the disk full?"));
        return;
    }
    form_close(NULL, NULL);
    refresh(v.name);
}

static void new_disc_chosen(const char *path, void *ctx)
{
    (void)ctx;
    snprintf(new_disc, sizeof(new_disc), "%s", path);
    vui_label_set_text(disc_label, strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
}

static void on_new_disc(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_file_dialog(_("Choose a disc image"), false, home(), ".iso .img", new_disc_chosen, NULL);
}

static void on_cancel(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    form_close(NULL, NULL);
}

static vui_widget *row(vui_widget *root, const char *label)
{
    vui_widget *r = vui_hbox(root);
    vui_box_set(r, 0, 6);
    vui_expand(vui_label(r, label));
    return r;
}

static void on_new(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (form != NULL || (form = vui_window_new(_("New virtual machine"), 380, 0)) == NULL)
        return;
    vui_on_close(form, form_close, NULL);
    new_disc[0] = '\0';
    vui_widget *root = vui_root(form);
    name_box = vui_textbox(row(root, _("Name")), 20);
    vui_textbox_on_enter(name_box, on_create, NULL);
    memory_choice = vui_choice(row(root, _("Memory")), memories, 4, 1, NULL, NULL);
    cpu_choice = vui_choice(row(root, _("Processors")), cpus, 3, 1, NULL, NULL);
    size_choice = vui_choice(row(root, _("Disk, at most")), sizes, 4, 1, NULL, NULL);
    uefi_box = vui_checkbox(root, _("UEFI instead of BIOS"), false, NULL, NULL);
    vui_widget *r = row(root, _("Disc to install from"));
    vui_button(r, _("Choose…"), on_new_disc, NULL);
    disc_label = vui_label(root, _("None"));
    r = vui_hbox(root);
    vui_box_set(r, 0, 6);
    vui_expand(vui_label(r, " "));
    vui_button(r, _("Cancel"), on_cancel, NULL);
    vui_button_set_default(vui_button(r, _("Create"), on_create, NULL));
    vui_focus(name_box);
}

static void picture_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = *ph = 64; }
static void picture_draw(vui_widget *w) { vui_app_icon(w->win, "vms", w->x + (w->w - 64) / 2, w->y, 64); }

static void build(void)
{
    vui_widget *bar = vui_toolbar(win), *root = vui_root(win);
    vui_toolbar_title(bar);
    start_button = vui_tool(bar, _("Start"), "play", on_start, NULL);
    shut_button = vui_tool(bar, _("Shut down"), "power", on_shutdown, NULL);
    off_button = vui_tool(bar, _("Turn off…"), "stop", on_off, NULL);
    disc_button = vui_tool(bar, _("Disc…"), "disc", on_disc, NULL);
    vui_tooltip(disc_button, _("Puts a disc image in, or takes it out; it counts from the next start"));
    delete_button = vui_tool(bar, _("Delete…"), "trash", on_delete, NULL);
    vui_tool(bar, _("New…"), "plus", on_new, NULL);
    vui_box_set(root, 0, 0);
    vui_widget *both = vui_hbox(root);
    vui_box_set(both, 0, 0);
    vui_expand(both);
    list = vui_list(both, 8, on_list, NULL);
    vui_list_sidebar(list);
    vui_name(list, _("Virtual machines"));
    vui_list_on_activate(list, on_start, NULL);
    vui_widget *middle = vui_vbox(both); // the chosen one, in the middle
    vui_box_set(middle, 20, 10);
    vui_expand(middle);
    vui_expand(vui_gap(middle, 0));
    static const struct vui_ops ops = { .measure = picture_measure, .draw = picture_draw };
    picture = calloc(1, sizeof(*picture));
    vui_widget_init(picture, middle, &ops);
    details = vui_label(middle, " ");
    vui_label_centre(details);
    status = vui_label(middle, " ");
    vui_label_look(status, VUI_NORMAL, VUI_COLOUR(text_secondary));
    vui_label_centre(status);
    vui_widget *row = vui_hbox(middle);
    vui_expand(vui_gap(row, 0));
    start_word = vui_button(row, _("Start"), on_start, NULL);
    vui_button_set_default(start_word);
    vui_expand(vui_gap(row, 0));
    vui_expand(vui_gap(middle, 0));
}

static int selftest(void)
{
    int bad = 0;
    strcpy(base, "/tmp/VMs");
    struct vm v = { .name = "one", .memory = 2048, .cpus = 2, .uefi = 1, .disc = "/tmp/a, b.iso" }, back;
    if (!create(&v, "8G") || create(&v, "8G") || access("one/disk.qcow2", R_OK) < 0) // the second create went to the folder above
        printf("vms-selftest: making one\n"), bad++;
    char *argv[64], all[4096] = "";
    if (!load("one", &back) || back.memory != 2048 || back.cpus != 2 || !back.uefi || strcmp(back.disc, v.disc) != 0 || load("../one", &back) || name_ok("a b"))
        printf("vms-selftest: configuration\n"), bad++;
    load("one", &back);
    for (int i = 0, n = arguments(&back, argv, 64); i < n; i++)
        strcat(strcat(all, argv[i]), " ");
    if (!strstr(all, "-m 2048 -smp 2") || !strstr(all, "file=/tmp/a,, b.iso") || !strstr(all, "unit=1,file=uefi-vars.fd"))
        printf("vms-selftest: %s\n", all), bad++;
    build();
    refresh("one");
    vui_update(win);
    on_new(NULL, NULL);
    vui_update(form);
    if (selected() == NULL || strcmp(selected(), "one") != 0 || vui_cut_off(vui_root(win)) || vui_cut_off(vui_root(form)))
        printf("vms-selftest: the windows\n"), bad++;
    form_close(NULL, NULL);
    yes_delete(NULL);
    if (vui_list_count(list) != 0 || access(base, F_OK) < 0 || rmdir(base) < 0)
        printf("vms-selftest: deleting\n"), bad++;
    printf(bad ? "vms-selftest: FAILED\n" : "vms-selftest: ok\n");
    return bad != 0;
}

int main(int argc, char **argv)
{
    snprintf(base, sizeof(base), "%s/VMs", home());
    if (argc == 3 && strcmp(argv[1], "--run") == 0)
        return run(argv[2]);
    win = vui_window_new(_("Virtual machines"), 560, 330);
    if (win == NULL)
        return fprintf(stderr, "vms: run me from wm\n"), 1;
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    build();
    refresh("");
    vui_timer(win, 2000, true, on_tick, NULL);
    return vui_run(win) < 0;
}
