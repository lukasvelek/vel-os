// The Installer (M61a): a window in front of vinstall, which does everything: it lists the disks, and gets the answers as
// `vinstall --answers -` does from a file. On the live system and the recovery system it starts with the desktop.
// installer --selftest: every page laid out with no text cut off, and the answers it would give.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <velos/settings.h>
#include "admin.h"
#include "crypt.h"
#include "account.h"

struct way { char dev[64], mode[12]; bool encrypted; unsigned long long bytes; char text[200]; };

static struct way ways[48];
static int nways, chosen = -1, page;
static bool looked, running, finished_ok;
static vui_window *win;
static vui_widget *title, *content, *message, *back, *next, *list, *full_box, *user_box, *pass_box, *again_box, *meter, *doing;
static char full[65], user[33], pass[128], again[128], secret[128], secret2[128];
static bool oem;
static int recovery = 1, percent;
static bool net, incomplete; // the network installation disk; not every package came
static const char *packages = "desktop";

enum { LANGUAGE, WHERE, SOFTWARE, OPTIONS, ACCOUNT, SUMMARY, INSTALLING };

static void show(void);

static void human(unsigned long long n, char *out, size_t size)
{
    double gb = (double)n / (1ull << 30);
    snprintf(out, size, gb < 10 ? "%.1f GB" : "%.0f GB", gb);
    vui_decimal(out);
}

// "disk DEVICE BYTES FREE flags" from vinstall --list: each disk's ways to install
static void parse(const char *text)
{
    nways = 0;
    for (const char *s = text; *s; s += strcspn(s, "\n"), s += *s == '\n')
    {
        char line[256], dev[64], size[32], free_size[32];
        unsigned long long bytes, room;
        snprintf(line, sizeof(line), "%.*s", (int)strcspn(s, "\n"), s);
        if (sscanf(line, "disk %63s %llu %llu", dev, &bytes, &room) != 3 || nways + 3 > 48)
            continue;
        human(bytes, size, sizeof(size));
        human(room, free_size, sizeof(free_size));
        struct way w = { .encrypted = strstr(line, " encrypted") != NULL };
        snprintf(w.dev, sizeof(w.dev), "%s", dev);
        if (strstr(line, " system"))
        {
            strcpy(w.mode, "reinstall");
            snprintf(w.text, sizeof(w.text), _("Repair VEL OS on %s (%s): users and their files stay"), dev + 5, size);
            ways[nways++] = w;
        }
        w.encrypted = false;
        if (strstr(line, " others") && room >= 2ull << 30)
        {
            strcpy(w.mode, "beside");
            w.bytes = room;
            snprintf(w.text, sizeof(w.text), _("Next to the other system on %s: %s are free"), dev + 5, free_size);
            ways[nways++] = w;
        }
        if (!strstr(line, " in-use") && bytes >= 2ull << 30)
        {
            strcpy(w.mode, "erase");
            w.bytes = bytes;
            snprintf(w.text, sizeof(w.text), _("All of %s (%s): everything on it is erased"), dev + 5, size);
            ways[nways++] = w;
        }
    }
}

static void listed(int code, const char *out, void *ctx)
{
    (void)ctx;
    looked = true;
    if (code == 0)
        parse(out);
    if (page == WHERE)
        show();
    if (code != 0)
        vui_label_set_text(message, _("The disks can't be read"));
}

// ---- the pages ----

static vui_widget *row(const char *label)
{
    vui_widget *r = vui_hbox(content);
    vui_box_set(r, 5, 8);
    vui_expand(vui_label(r, label));
    return r;
}

static vui_widget *secret_box(vui_widget *r, const char *text)
{
    vui_widget *b = vui_textbox(r, 24);
    vui_textbox_set_password(b, true);
    vui_textbox_set_text(b, text);
    return b;
}

static void on_language(vui_widget *w, void *code)
{
    (void)w;
    vel_setting_set("language", code);
    setenv("LANG", strcmp(code, "cs") == 0 ? "cs_CZ.UTF-8" : strcmp(code, "he") == 0 ? "he_IL.UTF-8" : "C.UTF-8", 1);
    if (strcmp(code, "cs") == 0)
        vel_setting_set("layout", "cz"), wm_layout("cz");
    wm_reload();
    execl("/bin/installer", "installer", (char *)NULL); // the texts are read once: again, in the same window
}

static void on_layout(vui_widget *w, void *name) { (void)w; vel_setting_set("layout", name); wm_layout(name); }
static void on_way(vui_widget *w, void *ctx) { (void)ctx; chosen = vui_list_selected(w); }
static void on_oem(vui_widget *w, void *ctx) { (void)ctx; oem = vui_checkbox_checked(w); }
static void on_recovery(vui_widget *w, void *ctx) { (void)ctx; recovery = vui_checkbox_checked(w); }
static void on_software(vui_widget *w, void *ctx)
{
    static const char *const sets[] = { "minimal", "desktop", "all" }; // as in the list
    (void)ctx;
    int i = vui_list_selected(w);
    if (i >= 0)
        packages = sets[i];
}
static bool repair(void) { return chosen >= 0 && strcmp(ways[chosen].mode, "reinstall") == 0; }

static void meter_measure(vui_widget *w, int *width, int *height) { (void)w; *width = 300, *height = 14; }
static void meter_draw(vui_widget *w)
{
    vui_fill_round(w->win, w->x, w->y, w->w, w->h, 7, vui_theme.field);
    if (percent > 0)
        vui_fill_round(w->win, w->x, w->y, w->w * percent / 100 > 14 ? w->w * percent / 100 : 14, w->h, 7, vui_theme.accent);
}
static const struct vui_ops meter_ops = { .measure = meter_measure, .draw = meter_draw };

static void page_content(void)
{
    char text[400];
    switch (page)
    {
        case LANGUAGE:
        {
            vui_widget *r = row(_("Language"));
            vui_button(r, "English", on_language, "en");
            vui_button(r, "Čeština", on_language, "cs");
            vui_button(r, "עברית", on_language, "he");
            r = row(_("Keyboard layout"));
            vui_button(r, "us", on_layout, "us");
            vui_button(r, "cz", on_layout, "cz");
            vui_textbox(row(_("Try it here")), 24);
            vui_label(content, _("You can also close this window and try VEL OS first: nothing is changed\nuntil the last page. The Installer is in the menu."));
            break;
        }
        case WHERE:
            list = vui_list(content, 9, on_way, NULL);
            vui_name(list, _("Where to install"));
            for (int i = 0; i < nways; i++)
                vui_list_add(list, ways[i].text);
            if (chosen >= 0)
                vui_list_select(list, chosen);
            vui_label(content, !looked ? _("Looking at the disks…") : nways == 0 ? _("There is no disk of 2 GB or more to install on.") : _("Disk utility, in the menu, can delete partitions to make room."));
            break;
        case SOFTWARE:
            list = vui_list(content, 3, on_software, NULL);
            vui_name(list, _("Software"));
            vui_list_add(list, _("Minimal: the desktop and its own programs, no download"));
            vui_list_add(list, _("Desktop: also a browser, documents, media and tools"));
            vui_list_add(list, _("Everything: also compilers, servers and virtual machines"));
            vui_list_select(list, packages[0] == 'm' ? 0 : packages[0] == 'd' ? 1 : 2);
            vui_label(content, _("It is downloaded from the internet, about 100 or 250 MB. More can be\ninstalled later from the Store."));
            break;
        case OPTIONS:
            if (repair())
            {
                pass_box = secret_box(row(_("The disk's passphrase")), secret);
                again_box = NULL;
                break;
            }
            pass_box = secret_box(row(_("Passphrase to encrypt the disk")), secret);
            vui_textbox_placeholder(pass_box, _("not encrypted"), false);
            again_box = secret_box(row(_("The passphrase again")), secret2);
            vui_label(content, _("It is asked for at every start. Without it nobody can read the disk, and\nnobody can help you if you forget it."));
            vui_checkbox(row(_("A recovery system, to repair this one with")), "", recovery != 0, on_recovery, NULL);
            vui_checkbox(row(_("For somebody else: they make their account on the first start")), "", oem, on_oem, NULL);
            break;
        case ACCOUNT:
            vui_textbox_set_text(full_box = vui_textbox(row(_("Full name")), 24), full);
            vui_textbox_set_text(user_box = vui_textbox(row(_("User name")), 24), user);
            pass_box = secret_box(row(_("Password")), pass);
            again_box = secret_box(row(_("Password again")), again);
            break;
        case SUMMARY:
            vui_label(content, chosen >= 0 ? ways[chosen].text : "");
            if (secret[0] && !repair())
                vui_label(content, _("The disk is encrypted."));
            snprintf(text, sizeof(text), repair() ? _("Programs and system settings are replaced.") : oem ? _("Whoever starts it first makes the account.") : _("The account is %s, an administrator."), user);
            vui_label(content, text);
            vui_label(content, _("It takes a few minutes. Don't turn the computer off meanwhile."));
            break;
        case INSTALLING:
            doing = vui_label(content, _("Starting…"));
            meter = calloc(1, sizeof(*meter));
            vui_widget_init(meter, content, &meter_ops);
            break;
    }
}

static void show(void)
{
    static const char *const titles[] = { N_("Install VEL OS"), N_("Where to install"), N_("Software"), N_("Encryption and recovery"), N_("Your account"), N_("Ready to install"), N_("Installing") };
    while (content->first)
        vui_destroy(content->first);
    page_content();
    vui_label_set_text(title, _(titles[page]));
    vui_label_set_text(message, " ");
    vui_button_set_text(next, page == SUMMARY ? _("Install") : page == INSTALLING ? _("Restart") : _("Next"));
    vui_changed(content);
}

// ---- installing ----

static void add_answer(char *out, size_t size, const char *key, const char *value)
{
    if (value[0])
        snprintf(out + strlen(out), size - strlen(out), "%s=%s\n", key, value);
}

static void answers(char *out, size_t size)
{
    char word[32];
    out[0] = '\0';
    add_answer(out, size, "disk", ways[chosen].dev);
    add_answer(out, size, "mode", ways[chosen].mode);
    add_answer(out, size, "encrypt", secret);
    if (repair())
        return;
    if (net)
        add_answer(out, size, "packages", packages);
    if (recovery == 0 || ways[chosen].bytes >= 8ull << 30) // on a small disk vinstall says whether there is room
        add_answer(out, size, "recovery", recovery ? "yes" : "no");
    if (vel_setting("language", word, sizeof(word), ""))
        add_answer(out, size, "locale", word);
    if (vel_setting("layout", word, sizeof(word), ""))
        add_answer(out, size, "keymap", word);
    if (oem)
        return add_answer(out, size, "oem", "yes");
    add_answer(out, size, "user", user);
    add_answer(out, size, "name", full);
    add_answer(out, size, "password", pass);
}

static void on_line(const char *line)
{
    if (page != INSTALLING)
        return;
    const char *colon = strrchr(line, ':');
    int n;
    if (colon != NULL && sscanf(colon, ": %d %%", &n) == 1)
    {
        percent = n;
        vui_invalidate(meter);
        vui_label_set_text(doing, strncmp(line, "Copying", 7) == 0 ? _("Copying the system…") : strncmp(line, "Downloading", 11) == 0 ? _("Downloading software…") : _("Checking what was copied…"));
    }
    else if (strncmp(line, "Partitioning", 12) == 0 || strncmp(line, "Formatting", 10) == 0)
        vui_label_set_text(doing, _("Preparing the disk…"));
    else if (strncmp(line, "The download stopped", 20) == 0)
        vui_label_set_text(doing, _("The connection was lost. Trying again…"));
    else if (strncmp(line, "Not all packages", 16) == 0)
        incomplete = true;
    else if (strncmp(line, "Installing the boot", 19) == 0)
        vui_label_set_text(doing, _("Installing the boot loader…"));
}

static void installed(int code, const char *out, void *ctx)
{
    (void)ctx;
    running = false;
    finished_ok = code == 0;
    if (finished_ok)
    {
        percent = 100;
        vui_invalidate(meter);
        vui_label_set_text(doing, incomplete ? _("VEL OS is installed, but not all software could be downloaded.\nInstall it later from the Store. Take the installation disk out and restart.")
                                             : _("VEL OS is installed. Take the installation disk out and restart."));
        return;
    }
    const char *why = strstr(out, "vinstall: ");
    char text[400];
    snprintf(text, sizeof(text), "%s\n%.*s", _("VEL OS was not installed."), why ? (int)strcspn(why, "\n") : 0, why ? why : "");
    vui_label_set_text(doing, text);
}

static void start(void)
{
    char text[1200];
    answers(text, sizeof(text));
    char *q = admin_quote(text);
    running = true;
    incomplete = false;
    percent = 0;
    admin_run(installed, NULL, "printf %%s %s | vinstall --answers -", q);
    memset(text, 0, sizeof(text)), memset(q, 0, strlen(q));
    free(q);
}

// ---- going on ----

static const char *leave(void) // keeps what was typed; what is wrong with it, or NULL
{
    if (page == WHERE)
        return chosen < 0 ? _("Choose one of them") : NULL;
    if (page == OPTIONS)
    {
        snprintf(secret, sizeof(secret), "%s", vui_textbox_text(pass_box));
        snprintf(secret2, sizeof(secret2), "%s", again_box ? vui_textbox_text(again_box) : secret);
        return repair() && !secret[0] ? _("It is needed to open the disk") : strcmp(secret, secret2) != 0 ? _("The passphrases differ") : NULL;
    }
    if (page != ACCOUNT)
        return NULL;
    snprintf(full, sizeof(full), "%s", vui_textbox_text(full_box));
    snprintf(user, sizeof(user), "%s", vui_textbox_text(user_box));
    snprintf(pass, sizeof(pass), "%s", vui_textbox_text(pass_box));
    snprintf(again, sizeof(again), "%s", vui_textbox_text(again_box));
    return strpbrk(full, ":,") ? _("The full name can't have : or ,")
        : !account_name_ok(user) ? _("The user name: a small letter, then small letters, digits, - or _")
        : pass[0] == '\0' ? _("The account needs a password") : strcmp(pass, again) != 0 ? _("The passwords differ") : NULL;
}

static bool passed_over(int p) // a repair keeps the accounts; and asks only for the passphrase of an encrypted disk
{
    return (p == SOFTWARE && (!net || repair())) || (p == OPTIONS && repair() && !ways[chosen].encrypted) || (p == ACCOUNT && (repair() || oem));
}

static void on_next(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (page == INSTALLING)
    {
        if (finished_ok)
            admin_run(NULL, NULL, "reboot");
        return;
    }
    const char *wrong = leave();
    if (wrong)
        return vui_label_set_text(message, wrong);
    if (page == WHERE && repair())
        oem = false;
    do
        page++;
    while (passed_over(page));
    show();
    if (page == WHERE && !looked)
        admin_run(listed, NULL, "vinstall --list");
    if (page == INSTALLING)
        start();
}

static void on_back(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (page == LANGUAGE || running)
        return;
    leave();
    do
        page--;
    while (passed_over(page));
    show();
}

static void on_close(vui_window *w, void *ctx)
{
    (void)ctx;
    if (running)
        vui_message_box(_("Installing"), _("The installation is still going on."));
    else
        vui_quit(w);
}

static int selftest(void)
{
    int bad = 0;
    char text[1200];
    looked = true;
    parse("disk /dev/vda 34359738368 10737418240 others system encrypted\ndisk /dev/sda 1048576000 0\ndisk /dev/sdb 34359738368 34359738368 in-use\n");
    bad += nways != 3 || strcmp(ways[0].mode, "reinstall") != 0 || strcmp(ways[1].mode, "beside") != 0 || strcmp(ways[2].mode, "erase") != 0;
    strcpy(secret, "a b"), strcpy(user, "anna"), strcpy(full, "Anna"), strcpy(pass, "p=1");
    for (chosen = 0; chosen < 3; chosen++)
        for (page = 0; page <= INSTALLING; page++)
        {
            show();
            vui_update(win);
            if (vui_cut_off(vui_root(win)))
                printf("installer-selftest: cut off on page %d\n", page), bad++;
        }
    chosen = 1;
    net = false;
    vel_setting_set("language", ""), vel_setting_set("layout", "");
    answers(text, sizeof(text));
    if (strcmp(text, "disk=/dev/vda\nmode=beside\nencrypt=a b\nrecovery=yes\nuser=anna\nname=Anna\npassword=p=1\n") != 0)
        printf("installer-selftest: answers: %s\n", text), bad++;
    net = true;
    answers(text, sizeof(text));
    bad += strstr(text, "\npackages=desktop\n") == NULL;
    chosen = 0;
    answers(text, sizeof(text));
    bad += strcmp(text, "disk=/dev/vda\nmode=reinstall\nencrypt=a b\n") != 0;
    printf(bad ? "installer-selftest: FAILED\n" : "installer-selftest: ok\n");
    return bad != 0;
}

int main(int argc, char **argv)
{
    admin_helper(argc, argv);
    net = access("/usr/lib/vel-boot/net", F_OK) == 0;
    win = vui_window_new(_("Install VEL OS"), 620, 400);
    if (win == NULL)
        return fprintf(stderr, "installer: run me from wm\n"), 1;
    admin.win = win;
    admin.program = "/bin/installer";
    admin.progress = on_line;
    vui_on_close(win, on_close, NULL);
    vui_widget *root = vui_root(win);
    title = vui_label(root, "");
    vui_label_look(title, VUI_STRONG, -1);
    content = vui_vbox(root);
    vui_expand(content);
    message = vui_label(root, " ");
    vui_widget *nav = vui_hbox(root);
    vui_expand(vui_label(nav, ""));
    back = vui_button(nav, _("Back"), on_back, NULL);
    next = vui_button(nav, _("Next"), on_next, NULL);
    vui_button_set_default(next);
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    show();
    return vui_run(win) < 0;
}
