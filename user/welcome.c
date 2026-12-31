// The Welcome assistant (M61b). As root, on the first boot of a system installed without an account (/etc/welcome is
// there): init runs `wm welcome FD` in place of the greeter; it makes the first account, an admin, and writes the name to
// FD, which logs them in. As a user, at the first login of an account made with `passwd -a`: the personal steps only.
// The choices are written with <velos/settings.h>, as Settings does: as root into init's HOME, whose file then becomes the
// new user's. Everything here can be changed in Settings later, and every step but the account can be passed over.
#include <pwd.h>
#include <signal.h>
#include <velos/settings.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "crypt.h"
#include "account.h"

#define MARKER "/etc/welcome"

static vui_window *win;
static vui_widget *content, *back, *next, *message;
static vui_widget *full_box, *user_box, *pass_box, *again_box, *strength;
static int result_fd = -1, page;
static bool first_boot;
static char full[65], user[33], pass[128], again[128]; // kept while the pages change
static bool user_typed; // the user name is the user's own, no longer made from the full name

static void keep(const char *key, const char *value) { vel_setting_set(key, value); wm_reload(); }

// ---- the pages ----
static vui_widget *row(const char *label)
{
    vui_widget *r = vui_hbox(content);
    vui_box_set(r, 5, 8);
    vui_expand(vui_label(r, _(label)));
    return r;
}

static void on_language(vui_widget *w, void *code)
{
    (void)w;
    static const char *const langs[][3] = { { "en", "C.UTF-8", "" }, { "cs", "cs_CZ.UTF-8", "CET-1CEST,M3.5.0,M10.5.0/3" } };
    char zone[64];
    for (int i = 0; i < 2; i++)
        if (strcmp(langs[i][0], code) == 0)
        {
            keep("language", code);
            if (!vel_setting("timezone", zone, sizeof(zone), "") && langs[i][2][0])
                keep("timezone", langs[i][2]); // a suggestion: a later page shows it
            if (strcmp(code, "cs") == 0)
                keep("layout", "cz"), wm_layout("cz");
            setenv("LANG", langs[i][1], 1);
        }
    // the texts are read once: this program again, in the same window
    char fd[16];
    snprintf(fd, sizeof(fd), "%d", result_fd);
    execl("/bin/welcome", "welcome", result_fd >= 0 ? fd : (char *)NULL, (char *)NULL);
}

static void on_check(vui_widget *w, void *key) { keep(key, vui_checkbox_checked(w) ? "1" : "0"); }
static void on_contrast(vui_widget *w, void *ctx) { (void)ctx; vui_theme_set(vui_checkbox_checked(w) ? "contrast" : "dark"); }
static void on_larger(vui_widget *w, void *ctx) { (void)ctx; vui_scale_set(vui_checkbox_checked(w) ? 150 : 100); }
static void on_theme(vui_widget *w, void *name) { (void)w; vui_theme_set(name); }
static void on_picture(vui_widget *w, void *path) { (void)w; keep("wallpaper-image", path); }
static void on_colour(vui_widget *w, void *hex) { (void)w; vel_setting_set("wallpaper-image", ""); keep("wallpaper", hex); }
static void on_layout(vui_widget *w, void *name) { (void)w; keep("layout", name); wm_layout(name); }
static void on_zone(vui_widget *w, void *tz) { (void)w; keep("timezone", tz); }

static void page_language(void)
{
    char theme[16];
    vel_setting("theme", theme, sizeof(theme), "dark");
    vui_widget *r = row(N_("Language"));
    vui_button(r, "English", on_language, "en");
    vui_button(r, "Čeština", on_language, "cs");
    vui_checkbox(row(N_("Screen reader (Ctrl+Alt+S)")), "", vel_setting_int("reader", 0) == 1, on_check, "reader");
    vui_checkbox(row(N_("Larger text")), "", vel_setting_int("scale", 100) == 150, on_larger, NULL);
    vui_checkbox(row(N_("High contrast")), "", strcmp(theme, "contrast") == 0, on_contrast, NULL);
}

static void page_keyboard(void)
{
    vui_widget *r = row(N_("Keyboard layout"));
    vui_button(r, "us", on_layout, "us");
    vui_button(r, "cz", on_layout, "cz");
    vui_textbox(row(N_("Try it here")), 24);
    r = row(N_("Time zone"));
    vui_button(r, "UTC", on_zone, "UTC0");
    vui_button(r, _("Prague"), on_zone, "CET-1CEST,M3.5.0,M10.5.0/3");
    vui_button(r, _("London"), on_zone, "GMT0BST,M3.5.0/1,M10.5.0");
    vui_button(r, _("New York"), on_zone, "EST5EDT,M3.2.0,M11.1.0");
}

// a user name from the full name's first word: "Šárka Nová" is "sarka"
static void suggest(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    static const char *const plain[] = { "áÁäÄ", "a", "čČ", "c", "ďĎ", "d", "éÉěĚ", "e", "íÍ", "i", "ňŇ", "n", "óÓöÖ", "o", "řŘ", "r", "šŠ", "s", "ťŤ", "t", "úÚůŮüÜ", "u", "ýÝ", "y", "žŽ", "z" };
    if (user_typed)
        return;
    char out[33] = "";
    size_t n = 0;
    for (const char *s = vui_textbox_text(full_box); *s && *s != ' ' && n < 32; s++)
    {
        if ((unsigned char)*s >= 0xC2 && (unsigned char)*s < 0xE0 && s[1])
        {
            char two[3] = { s[0], s[1], '\0' };
            for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i += 2)
                if (strstr(plain[i], two))
                    out[n++] = plain[i + 1][0];
            s++;
        }
        else if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (n && *s >= '0' && *s <= '9'))
            out[n++] = *s | 0x20;
    }
    out[n] = '\0';
    vui_textbox_set_text(user_box, out);
}

static void on_user(vui_widget *w, void *ctx) { (void)ctx; user_typed = vui_textbox_text(w)[0] != '\0'; }

static void on_pass(vui_widget *w, void *ctx)
{
    (void)ctx;
    size_t n = strlen(vui_textbox_text(w));
    vui_label_set_text(strength, n == 0 ? " " : n < 8 ? _("Short: 8 characters or more are safer") : n < 12 ? _("Good") : _("Strong"));
}

static void page_account(void)
{
    full_box = vui_textbox(row(N_("Full name")), 24);
    vui_textbox_set_text(full_box, full);
    vui_textbox_on_change(full_box, suggest, NULL);
    user_box = vui_textbox(row(N_("User name")), 24);
    vui_textbox_set_text(user_box, user);
    vui_textbox_on_change(user_box, on_user, NULL);
    pass_box = vui_textbox(row(N_("Password")), 24);
    vui_textbox_set_password(pass_box, true);
    vui_textbox_set_text(pass_box, pass);
    vui_textbox_on_change(pass_box, on_pass, NULL);
    again_box = vui_textbox(row(N_("Password again")), 24);
    vui_textbox_set_password(again_box, true);
    vui_textbox_set_text(again_box, again);
    strength = vui_label(content, " ");
}

static void page_look(void)
{
    vui_widget *r = row(N_("Theme"));
    vui_button(r, _("Dark"), on_theme, "dark");
    vui_button(r, _("Light"), on_theme, "light");
    r = row(N_("Desktop"));
    vui_button(r, _("Picture"), on_picture, FIRST_PICTURE);
    vui_button(r, _("Slate"), on_colour, "2B3038");
    vui_button(r, _("Blue"), on_colour, "204060");
    vui_button(r, _("Green"), on_colour, "205040");
    vui_label(content, _("All of this can be changed in Settings later."));
}

static const struct { const char *title; void (*make)(void); bool system; } pages[] = {
    { N_("Welcome to VEL OS"), page_language, false }, { N_("Keyboard and time"), page_keyboard, true },
    { N_("Your account"), page_account, true }, { N_("Appearance"), page_look, false } };
#define NPAGES (int)(sizeof(pages) / sizeof(pages[0]))

static vui_widget *title;

static void show(void)
{
    while (content->first)
        vui_destroy(content->first);
    pages[page].make();
    vui_focus(content->first->first->next); // the first row's control
    vui_label_set_text(title, _(pages[page].title));
    vui_label_set_text(message, " ");
    int last = page;
    for (int i = page + 1; i < NPAGES; i++)
        if (first_boot || !pages[i].system)
            last = i;
    vui_button_set_text(next, last == page ? _("Done") : _("Next"));
    vui_changed(content);
}

static bool leave_account(void) // true when what was typed will do
{
    snprintf(full, sizeof(full), "%s", vui_textbox_text(full_box));
    snprintf(user, sizeof(user), "%s", vui_textbox_text(user_box));
    snprintf(pass, sizeof(pass), "%s", vui_textbox_text(pass_box));
    snprintf(again, sizeof(again), "%s", vui_textbox_text(again_box));
    const char *wrong = strpbrk(full, ":,") ? _("The full name can't have : or ,")
        : getpwnam(user) ? _("That user name is taken")
        : !account_name_ok(user) ? _("The user name: a small letter, then small letters, digits, - or _")
        : pass[0] == '\0' ? _("The account needs a password") : strcmp(pass, again) != 0 ? _("The passwords differ") : NULL;
    if (wrong)
        vui_label_set_text(message, wrong);
    return wrong == NULL;
}

static bool write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "we");
    return f && fputs(text, f) >= 0 && fclose(f) == 0;
}

static void finish(void)
{
    if (!first_boot)
    {
        vel_setting_set("welcome", "0");
        vui_quit(win);
        return;
    }
    char word[32], line[40], path[512], text[4096] = "";
    int uid = account_add("", user, full, pass, true);
    if (uid < 0)
    {
        vui_label_set_text(message, _("The account could not be made"));
        return;
    }
    memset(pass, 0, sizeof(pass));
    memset(again, 0, sizeof(again));
    if (vel_setting("language", word, sizeof(word), "")) // the login screen's too
        snprintf(line, sizeof(line), "%s\n", word), write_file("/etc/locale", line);
    if (vel_setting("layout", word, sizeof(word), ""))
        snprintf(line, sizeof(line), "%s\n", word), write_file("/etc/keymap", line);
    FILE *f = vel_settings_path(path, sizeof(path), "vel/settings") ? fopen(path, "re") : NULL;
    if (f)
    {
        text[fread(text, 1, sizeof(text) - 1, f)] = '\0';
        fclose(f);
    }
    if (!account_settings("", user, uid, text))
        fprintf(stderr, "welcome: the settings were not kept\n"); // the account works without them
    unlink(MARKER);
    sync();
    dprintf(result_fd, "%s\n", user);
    vui_quit(win);
}

static void step(int dir)
{
    if (pages[page].make == page_account && !leave_account() && dir > 0)
        return;
    int to = page + dir;
    while (to >= 0 && to < NPAGES && pages[to].system && !first_boot)
        to += dir;
    if (to >= NPAGES)
        finish();
    else if (to >= 0)
        page = to, show();
}

static void on_back(vui_widget *w, void *ctx) { (void)w, (void)ctx; step(-1); }
static void on_next(vui_widget *w, void *ctx) { (void)w, (void)ctx; step(1); }
static void on_close(vui_window *w, void *ctx) // the first boot has nothing behind it to go to; a user may pass it all over
{
    (void)w, (void)ctx;
    if (!first_boot)
        finish();
}

// welcome --selftest: every page laid out with no text cut off, and the account page's checks
static int selftest(void)
{
    int bad = 0;
    first_boot = true;
    for (page = 0; page < NPAGES; page++)
    {
        show();
        vui_update(win);
        if (vui_cut_off(vui_root(win)))
            printf("welcome-selftest: cut off on page %d\n", page), bad++;
        if (pages[page].make != page_account)
            continue;
        vui_textbox_set_text(full_box, "Šárka Nová");
        suggest(NULL, NULL);
        bad += strcmp(vui_textbox_text(user_box), "sarka") != 0;
        bad += leave_account(); // no password
        vui_textbox_set_text(pass_box, "one");
        vui_textbox_set_text(again_box, "two");
        bad += leave_account();
        vui_textbox_set_text(again_box, "one");
        bad += !leave_account();
        vui_textbox_set_text(user_box, "root");
        bad += leave_account();
    }
    printf(bad ? "welcome-selftest: FAILED\n" : "welcome-selftest: ok\n");
    return bad != 0;
}

int main(int argc, char **argv)
{
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    if (argc > 1 && !test)
        result_fd = atoi(argv[1]);
    first_boot = result_fd >= 0 && getuid() == 0;
    umask(022);
    win = vui_window_new(_("Welcome"), 600, 380);
    if (win == NULL)
        return fprintf(stderr, "welcome: run me from wm\n"), 1;
    vui_on_close(win, on_close, NULL);
    vui_widget *root = vui_root(win);
    title = vui_label(root, "");
    content = vui_vbox(root);
    vui_expand(content);
    message = vui_label(root, " ");
    vui_widget *nav = vui_hbox(root);
    vui_expand(vui_label(nav, ""));
    back = vui_button(nav, _("Back"), on_back, NULL);
    next = vui_button(nav, _("Next"), on_next, NULL);
    vui_button_set_default(next);
    if (test)
        return selftest();
    char now[128];
    if (first_boot && !vel_setting("wallpaper-image", now, sizeof(now), ""))
        keep("wallpaper-image", FIRST_PICTURE);
    show();
    return vui_run(win) < 0;
}
