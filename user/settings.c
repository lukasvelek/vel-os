// Settings (M37d): UI.md's layout, a sidebar with a search field and eight sections (Display, Appearance, Keyboard,
// Mouse, Sound, Network, Users, About) whose rows apply a change at once. What is kept goes to the one settings file
// (<velos/settings.h>) and wm is told (WM_REQ_RELOAD), which tells every window; the resolution and keyboard layout
// are wm requests, the volume goes to the sound server, the network to netconf, the password and full name to passwd.
// The window's title is the section's name; rows a search finds flash.
// shortcut: the content is rebuilt on every change of section
#define _DEFAULT_SOURCE
#include "session.h"
#include "face.h"
#include "notify_rules.h"
#include "sound.h"
#ifdef __x86_64__
#include <cpuid.h>
#endif
#include <ctype.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/settings.h>
#include <velos/theme.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "vui/round.h"

static void keep(const char *key, const char *value) // stored, and everyone reads it again
{
    vel_setting_set(key, value);
    wm_reload();
}

static void keep_int(const char *key, int value)
{
    char text[16];
    snprintf(text, sizeof(text), "%d", value);
    keep(key, text);
}

// ---- the controls of the rows ----

#define COUNT(a) (int)(sizeof(a) / sizeof((a)[0]))

// a choice of one value of `key` in the settings: what the menu shows and what is kept
struct option { const char *text, *value; };
static void on_option(vui_widget *w, void *key);

static struct { const char *key; const struct option *options; int n; const char *unset; } option_keys[] = {
#define OPTIONS(key, unset, ...) { key, (const struct option[]){ __VA_ARGS__ }, sizeof((const struct option[]){ __VA_ARGS__ }) / sizeof(struct option), unset }
    OPTIONS("accent", "blue", { N_("Blue"), "blue" }, { N_("Purple"), "purple" }, { N_("Pink"), "pink" }, { N_("Red"), "red" }, { N_("Orange"), "orange" },
            { N_("Green"), "green" }, { N_("Slate"), "slate" }), // theme.h's vel_accents
    OPTIONS("lock-idle", "0", { N_("Never"), "0" }, { N_("1 min"), "60" }, { N_("5 min"), "300" }, { N_("15 min"), "900" }),
    OPTIONS("language", "en", { "English", "en" }, { "Čeština", "cs" }), // M63: what /usr/share/locale has
    OPTIONS("layout", "us", { N_("English (US)"), "us" }, { N_("Czech"), "cz" }),
    OPTIONS("timezone", "UTC0", { "UTC", "UTC0" }, { N_("Prague"), "CET-1CEST,M3.5.0,M10.5.0/3" }, { N_("London"), "GMT0BST,M3.5.0/1,M10.5.0" },
            { N_("New York"), "EST5EDT,M3.2.0,M11.1.0" }),
};

static void option_row(vui_widget *r, const char *key)
{
    long k = 0;
    while (strcmp(option_keys[k].key, key) != 0)
        k++;
    char now[64];
    const char *texts[8];
    int at = -1;
    vel_setting(key, now, sizeof(now), "");
    for (int i = 0; i < option_keys[k].n; i++)
    {
        texts[i] = option_keys[k].options[i].text;
        if (strcmp(option_keys[k].options[i].value, now[0] ? now : option_keys[k].unset) == 0)
            at = i;
    }
    vui_choice(r, texts, option_keys[k].n, at, on_option, (void *)k);
}

static void on_option(vui_widget *w, void *ctx)
{
    long k = (long)ctx;
    keep(option_keys[k].key, option_keys[k].options[vui_choice_selected(w)].value);
}

static void on_autohide(vui_widget *w, void *ctx) { (void)ctx; keep_int("dock-autohide", vui_checkbox_checked(w)); }
static void on_natural(vui_widget *w, void *ctx) { (void)ctx; keep_int("natural-scroll", vui_checkbox_checked(w)); }
static void on_slider(vui_widget *w, void *key) { keep_int(key, vui_slider_value(w)); }
static void on_volume(vui_widget *w, void *ctx) { (void)ctx; sound_set_master(vui_slider_value(w)); }

// the network (M32c): the cards and their addresses from /proc/net/status; a fixed address or DHCP through the setuid
// helper netconf (the kernel's /proc/net/config is root's), which keeps it for the next boot
static vui_widget *net_status, *net_card, *net_addr, *net_gw, *net_dns;

static void net_refresh(void)
{
    char text[256] = "", line[96];
    FILE *f = fopen("/proc/net/status", "r");
    while (f && fgets(line, sizeof(line), f) && strlen(text) + strlen(line) < sizeof(text))
        strcat(text, line);
    if (f)
        fclose(f);
    if (text[0])
        text[strlen(text) - 1] = '\0'; // a line for each card, without the last line's end
    vui_label_set_text(net_status, text[0] ? text : _("no network card"));
}

// the boxes start with what the first card has now, so that only what differs is typed
static void net_fill(void)
{
    char line[128], card[8] = "en1", addr[24] = "", gw[20] = "", dns[48] = "";
    FILE *f = fopen("/proc/net/status", "r");
    if (f && fgets(line, sizeof(line), f) && sscanf(line, "%7s %23s %19s", card, addr, gw) != 3)
        addr[0] = gw[0] = '\0'; // "en1 none"
    if (f)
        fclose(f);
    f = fopen("/etc/resolv.conf", "r");
    if (f && fgets(line, sizeof(line), f))
        sscanf(line, "nameserver %47s", dns);
    if (f)
        fclose(f);
    vui_textbox_set_text(net_card, card);
    vui_textbox_set_text(net_addr, addr);
    vui_textbox_set_text(net_gw, gw);
    vui_textbox_set_text(net_dns, dns);
}

// runs a program with `input` on its stdin; its exit status, or -1
static int run(char *const argv[], const char *input)
{
    int p[2];
    if (pipe(p) < 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(p[0], STDIN_FILENO);
        close(p[0]);
        close(p[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(p[0]);
    if (input)
        write(p[1], input, strlen(input));
    close(p[1]);
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void on_net_apply(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    const char *dns = vui_textbox_text(net_dns);
    char *argv[] = { "/bin/netconf", (char *)vui_textbox_text(net_card), (char *)vui_textbox_text(net_addr),
                     (char *)vui_textbox_text(net_gw), dns[0] ? (char *)dns : NULL, NULL };
    int status = run(argv, NULL);
    if (status == 3)
        vui_message_box(_("Network"), _("The address is set, but it could not be kept for the next start."));
    else if (status != 0)
        vui_message_box(_("Network"), _("That address was not accepted (card name, ADDRESS/PREFIX, gateway)."));
    net_refresh();
}

static void on_net_dhcp(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char *argv[] = { "/bin/netconf", (char *)vui_textbox_text(net_card), "dhcp", NULL };
    if (run(argv, NULL) != 0)
        vui_message_box(_("Network"), _("No such card."));
    net_refresh();
}

// Users: passwd changes the full name and the password (setuid root)
static vui_widget *full_name, *pw_old, *pw_new, *pw_again;
static vui_window *pw_win;

static void on_full_name(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char *argv[] = { "/bin/passwd", "-f", (char *)vui_textbox_text(full_name), NULL };
    if (run(argv, NULL) != 0)
        vui_message_box(_("Full name"), _("That name can't be stored (no colons)."));
}

static void on_pw_change(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char input[400];
    snprintf(input, sizeof(input), "%s\n%s\n%s\n", vui_textbox_text(pw_old), vui_textbox_text(pw_new), vui_textbox_text(pw_again));
    char *argv[] = { "/bin/passwd", NULL };
    int status = run(argv, input);
    memset(input, 0, sizeof(input));
    if (status == 0)
    {
        vui_message_box(_("Password"), _("The password is changed."));
        vui_window_close(pw_win);
        pw_win = NULL;
    }
    else
        vui_message_box(_("Password"), _("The current password is wrong, or the new ones differ."));
}

static void pw_closed(vui_window *win, void *ctx) // its close box
{
    (void)ctx;
    vui_window_close(win);
    pw_win = NULL;
}

static void on_password(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    if (pw_win)
        return;
    pw_win = vui_window_new(_("Change password"), 0, 0);
    if (pw_win == NULL)
        return;
    vui_on_close(pw_win, pw_closed, NULL);
    vui_widget *root = vui_root(pw_win);
    vui_label(root, _("Current password"));
    pw_old = vui_textbox(root, 24);
    vui_label(root, _("New password, twice"));
    pw_new = vui_textbox(root, 24);
    pw_again = vui_textbox(root, 24);
    vui_textbox_set_password(pw_old, true);
    vui_textbox_set_password(pw_new, true);
    vui_textbox_set_password(pw_again, true);
    vui_button_set_default(vui_button(root, _("Change"), on_pw_change, NULL));
}

// Sharing (M55d, M56): remote login is the service "ssh", whose port the firewall opens while it runs
static vui_widget *sharing_login, *sharing_desktop, *sharing_key, *sharing_firewall, *sharing_ports, *sharing_rdp, *sharing_cert; // NULL: not on the page

static void first_line(const char *path, const char *start, char *out, size_t size) // the lines beginning with start, joined; a long list goes on in the next line
{
    char line[256];
    FILE *f = fopen(path, "r");
    out[0] = '\0';
    while (f && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\n")] = '\0';
        size_t len = strlen(out);
        if (strncmp(line, start, strlen(start)) == 0)
        {
            const char *last = strrchr(out, '\n');
            snprintf(out + len, size - len, "%s%s", len == 0 ? "" : strlen(last ? last : out) > 30 ? ",\n" : ", ", line + strlen(start));
        }
    }
    if (f)
        fclose(f);
}

// once a second: what is so now, since the administrator prompt answers later, or is cancelled
static void sharing_refresh(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    char ports[256], more[128], text[400];
    if (sharing_login)
        vui_checkbox_set(sharing_login, access("/etc/vsvc/ssh", F_OK) == 0);
    if (sharing_desktop)
        vui_checkbox_set(sharing_desktop, access("/etc/vsvc/vnc", F_OK) == 0);
    if (sharing_rdp)
        vui_checkbox_set(sharing_rdp, access("/etc/vsvc/rdp", F_OK) == 0);
    if (sharing_cert)
    {
        first_line("/run/rdp-fingerprint", "", text, sizeof(text));
        if (strlen(text) == 40) // two lines
        {
            memmove(text + 21, text + 20, 21);
            text[20] = '\n';
        }
        vui_label_set_text(sharing_cert, text[0] ? text : _("made when remote desktop is first turned on"));
    }
    if (sharing_key)
    {
        first_line("/run/ssh-fingerprint", "Fingerprint: ", text, sizeof(text));
        size_t len = strlen(text);
        if (len > 28 && len + 1 < sizeof(text)) // "SHA256:" and 43 characters: two lines
        {
            memmove(text + 29, text + 28, len - 28 + 1);
            text[28] = '\n';
        }
        vui_label_set_text(sharing_key, text[0] ? text : _("made when remote login is first turned on"));
    }
    if (sharing_firewall)
    {
        first_line("/proc/net/firewall", "inbound ", text, sizeof(text));
        vui_checkbox_set(sharing_firewall, strcmp(text, "on") == 0);
    }
    if (sharing_ports)
    {
        first_line("/proc/net/firewall", "service ", ports, sizeof(ports));
        first_line("/proc/net/firewall", "allow ", more, sizeof(more));
        snprintf(text, sizeof(text), "%s%s%s", ports, ports[0] && more[0] ? ",\n" : "", more);
        vui_label_set_text(sharing_ports, text[0] ? text : _("none"));
    }
}

static void on_remote_login(vui_widget *w, void *ctx)
{
    (void)ctx;
    wm_spawn(vui_checkbox_checked(w) ? "vauth /usr/bin/mv /etc/vsvc/ssh.off /etc/vsvc/ssh" : "vauth /usr/bin/mv /etc/vsvc/ssh /etc/vsvc/ssh.off");
}

static void on_remote_desktop(vui_widget *w, void *ctx) // M55b
{
    (void)ctx;
    wm_spawn(vui_checkbox_checked(w) ? "vauth /usr/bin/mv /etc/vsvc/vnc.off /etc/vsvc/vnc" : "vauth /usr/bin/mv /etc/vsvc/vnc /etc/vsvc/vnc.off");
}

static void on_rdp(vui_widget *w, void *ctx) // M55c
{
    (void)ctx;
    wm_spawn(vui_checkbox_checked(w) ? "vauth /usr/bin/mv /etc/vsvc/rdp.off /etc/vsvc/rdp" : "vauth /usr/bin/mv /etc/vsvc/rdp /etc/vsvc/rdp.off");
}

static void on_firewall(vui_widget *w, void *ctx)
{
    (void)ctx;
    wm_spawn(vui_checkbox_checked(w) ? "vauth /bin/vfw on" : "vauth /bin/vfw off");
}

// ---- rows and sections ----

enum { DISPLAY, APPEARANCE, LANGUAGE, KEYBOARD, MOUSE, SOUND, NOTIFICATIONS, NETWORK, SHARING, USERS, LOGIN, ABOUT, NSECTIONS };
static const char *const section_names[NSECTIONS] = { N_("Display"), N_("Appearance"), N_("Language"), N_("Keyboard"),
                                                      N_("Mouse"), N_("Sound"), N_("Notifications"), N_("Network"), N_("Sharing"), N_("Users"),
                                                      N_("Login items"), N_("About") };

static unsigned screen_w, screen_h, boot_w, boot_h;
static vui_window *settings_win;
static void show(void);
static void reshow(vui_window *win, void *ctx) { (void)win, (void)ctx; show(); }

static const char *shown_modes[6];
static void on_mode(vui_widget *w, void *ctx)
{
    (void)ctx;
    const char *mode = shown_modes[vui_choice_selected(w)];
    wm_resolution(mode);
    sscanf(mode, "%ux%u", &screen_w, &screen_h);
    vui_timer(settings_win, 1, false, reshow, NULL); // the Screen row says it too
}


static void row_resolution(vui_widget *r)
{
    static const char *const modes[] = { "800x600", "1024x768", "1280x720", "1280x800", "1920x1080" };
    static char now[24];
    int n = 0, at = -1;
    snprintf(now, sizeof(now), "%ux%u", screen_w, screen_h);
    for (int i = 0; i < COUNT(modes); i++)
    {
        unsigned mw, mh;
        if (sscanf(modes[i], "%ux%u", &mw, &mh) != 2 || mw > boot_w || mh > boot_h)
            continue;
        at = strcmp(modes[i], now) == 0 ? n : at;
        shown_modes[n++] = modes[i];
    }
    if (at < 0)
        shown_modes[at = n++] = now;
    vui_choice(r, shown_modes, n, at, on_mode, NULL);
}

// M37e: text and everything else, drawn at that size; applied once the slider rests, since it moves under the pointer
static const int scales[] = { 100, 125, 150, 200 };
static vui_widget *scale_label;
static int scale_at, scale_timer;

static void scale_apply(vui_window *w, void *ctx)
{
    (void)w, (void)ctx;
    scale_timer = 0;
    vui_scale_set(scales[scale_at]);
}

static void show_scale(void)
{
    char text[16];
    snprintf(text, sizeof(text), "%d %%", scales[scale_at]);
    vui_label_set_text(scale_label, text);
}

static void on_scale(vui_widget *w, void *ctx)
{
    (void)ctx;
    scale_at = vui_slider_value(w);
    show_scale();
    if (scale_timer > 0)
        vui_timer_cancel(settings_win, scale_timer);
    scale_timer = vui_timer(settings_win, 600, false, scale_apply, NULL);
}

static void row_scale(vui_widget *r)
{
    for (int i = 0; i < COUNT(scales); i++)
        scale_at = vui_scale() >= scales[i] ? i : scale_at;
    scale_label = vui_label(r, "100 %");
    show_scale();
    vui_slider(r, 0, COUNT(scales) - 1, scale_at, on_scale, NULL);
}

// ---- the wallpaper picker: four colours; under them VEL OS's pictures, the user's own if there is one, and a tile that chooses another ----
#define THUMB_W 64
#define THUMB_H 40
#define THUMB_GAP 8
static const char *const wallpapers[] = { "", "204060", "205040", "000000" }; // "": the theme's
static const char *const pictures[] = { "/usr/share/images/glow.jpg", "/usr/share/images/ridges.jpg", "/usr/share/images/waves.jpg", "/usr/share/images/dunes.jpg" };
static uint32_t *shipped[COUNT(pictures)]; // their tiles, or NULL
static uint32_t *thumb;      // the own picture's, or NULL
static char thumb_of[PATH_MAX];

static int picture_at(const char *path) // which of ours it is, or -1
{
    for (int i = 0; i < COUNT(pictures); i++)
        if (strcmp(path, pictures[i]) == 0)
            return i;
    return -1;
}

static uint32_t *tile_of(const char *path) // scaled to cover the tile
{
    int w, h;
    uint32_t *img = vui_thumbnail(path, 4 * THUMB_W, &w, &h), *thumb = NULL;
    if (img && (thumb = malloc(THUMB_W * THUMB_H * 4)))
    {
        long cw = (long)w * THUMB_H > (long)h * THUMB_W ? (long)h * THUMB_W / THUMB_H : w, ch = cw * THUMB_H / THUMB_W; // the part used
        for (long y = 0; y < THUMB_H; y++)
            for (long x = 0; x < THUMB_W; x++)
                thumb[y * THUMB_W + x] = img[((h - ch) / 2 + y * ch / THUMB_H) * w + (w - cw) / 2 + x * cw / THUMB_W] & 0xFFFFFF;
    }
    free(img);
    return thumb;
}

static void load_thumb(void)
{
    char path[PATH_MAX];
    for (int i = 0; i < COUNT(pictures); i++)
        if (shipped[i] == NULL)
            shipped[i] = tile_of(pictures[i]);
    vel_setting("wallpaper-image", path, sizeof(path), "");
    if (strcmp(path, thumb_of) == 0)
        return;
    snprintf(thumb_of, sizeof(thumb_of), "%s", path);
    free(thumb);
    thumb = path[0] && picture_at(path) < 0 ? tile_of(path) : NULL;
}

#define OWN (COUNT(wallpapers) + COUNT(pictures)) // the own picture's tile
static int thumbs(void) { return OWN + (thumb ? 1 : 0) + 1; } // the last one adds

static int thumb_selected(void)
{
    char hex[16];
    if (thumb || picture_at(thumb_of) >= 0)
        return thumb ? OWN : COUNT(wallpapers) + picture_at(thumb_of);
    vel_setting("wallpaper", hex, sizeof(hex), "");
    for (int i = 0; i < COUNT(wallpapers); i++)
        if (strcmp(hex, wallpapers[i]) == 0)
            return i;
    return 0;
}

static void picker_measure(vui_widget *w, int *pw, int *ph)
{
    (void)w;
    *pw = (COUNT(pictures) + 2) * (THUMB_W + THUMB_GAP) - THUMB_GAP + 6;
    *ph = 2 * THUMB_H + THUMB_GAP + 6; // room for the outline
}

static int thumb_x(vui_widget *w, int i) // the tiles end at the row's right end
{
    int first = i < COUNT(wallpapers) ? 0 : COUNT(wallpapers), last = (first ? thumbs() : COUNT(wallpapers)) - 1;
    return vui_rtl() ? w->x + 3 + (i - first) * (THUMB_W + THUMB_GAP) : w->x + w->w - 3 - THUMB_W - (last - i) * (THUMB_W + THUMB_GAP);
}

static int thumb_y(vui_widget *w, int i) { return w->y + 3 + (i < COUNT(wallpapers) ? 0 : THUMB_H + THUMB_GAP); }

static void picker_draw(vui_widget *w)
{
    const struct vel_theme *t = vui_palette();
    int selected = thumb_selected();
    for (int i = 0; i < thumbs(); i++)
    {
        int x = thumb_x(w, i), y = thumb_y(w, i);
        if (i == selected) // 2 px, 1 px outside the tile
        {
            vui_fill_round(w->win, x - 3, y - 3, THUMB_W + 6, THUMB_H + 6, 8, t->accent);
            vui_fill_round(w->win, x - 1, y - 1, THUMB_W + 2, THUMB_H + 2, 6, t->window);
        }
        if (i < COUNT(wallpapers))
            vui_fill_round(w->win, x, y, THUMB_W, THUMB_H, 5, wallpapers[i][0] ? (uint32_t)strtoul(wallpapers[i], NULL, 16) : t->desktop);
        else if (i < thumbs() - 1)
        {
            static uint32_t px[THUMB_W * THUMB_H];
            const uint32_t *from = i < OWN ? shipped[i - COUNT(wallpapers)] : thumb;
            if (from == NULL)
                continue;
            memcpy(px, from, sizeof(px));
            const unsigned char *m = corner_mask(5);
            for (int k = 0; k < 25; k++)
                for (int c = 0; c < 4; c++) // its corners, blended with the window
                {
                    uint32_t *p = &px[(c & 2 ? THUMB_H - 1 - k / 5 : k / 5) * THUMB_W + (c & 1 ? THUMB_W - 1 - k % 5 : k % 5)];
                    *p = mix(t->window, *p, m[k]);
                }
            vui_blit(w->win, x, y, px, THUMB_W, THUMB_H);
        }
        else
        {
            for (int k = 0; k < THUMB_W; k += 6) // dashes
                vui_fill(w->win, x + k, y, 4, 1, t->control_off), vui_fill(w->win, x + k, y + THUMB_H - 1, 4, 1, t->control_off);
            for (int k = 0; k < THUMB_H; k += 6)
                vui_fill(w->win, x, y + k, 1, 4, t->control_off), vui_fill(w->win, x + THUMB_W - 1, y + k, 1, 4, t->control_off);
            vui_icon(w->win, "plus", x + THUMB_W / 2 - 7, y + THUMB_H / 2 - 7, 14, t->icon);
        }
    }
    if (vui_has_focus(w))
        vui_frame(w->win, thumb_x(w, selected) - 3, thumb_y(w, selected) - 3, THUMB_W + 6, THUMB_H + 6, t->text_strong);
}

static void picture_chosen(const char *path, void *ctx)
{
    (void)ctx;
    keep("wallpaper-image", path);
    vui_timer(settings_win, 1, false, reshow, NULL);
}

static const char *pictures_dir(void) // where the dialogs for a picture start
{
    static char dir[PATH_MAX];
    const char *home = getenv("HOME") ? getenv("HOME") : "/";
    snprintf(dir, sizeof(dir), "%s/Pictures", home);
    return access(dir, R_OK | X_OK) == 0 ? dir : home;
}

static void pick_wallpaper(vui_widget *w, int i)
{
    if (i == thumbs() - 1)
        vui_file_dialog(_("Desktop picture"), false, pictures_dir(), ".png .jpg .jpeg .bmp .gif", picture_chosen, NULL);
    else if (i < OWN)
    {
        if (i < COUNT(wallpapers))
            vel_setting_set("wallpaper-image", ""), keep("wallpaper", wallpapers[i]);
        else
            keep("wallpaper-image", pictures[i - COUNT(wallpapers)]);
        load_thumb();
    }
    if (w)
        vui_invalidate(w);
}

static int picker_event(vui_widget *w, const struct vui_event *e)
{
    if (e->type == VUI_POINTER_DOWN && e->button == 0)
    {
        for (int i = 0; i < thumbs(); i++)
            if (e->x >= thumb_x(w, i) && e->x < thumb_x(w, i) + THUMB_W && e->y >= thumb_y(w, i) && e->y < thumb_y(w, i) + THUMB_H)
                return pick_wallpaper(w, i), 1;
        return 1;
    }
    if (e->type != VUI_KEY)
        return 0;
    int step = e->key == VUI_KEY_RIGHT ? 1 : e->key == VUI_KEY_LEFT ? -1 : 0, to = thumb_selected() + step;
    if (step && to >= 0 && to < thumbs() - 1)
        pick_wallpaper(w, to);
    else if (e->key == VUI_KEY_ENTER || e->key == VUI_KEY_SPACE)
        pick_wallpaper(w, thumbs() - 1);
    else
        return step != 0;
    return 1;
}

static const struct vui_ops picker_ops = { picker_measure, NULL, picker_draw, picker_event, NULL };

static void row_wallpaper(vui_widget *r)
{
    load_thumb();
    vui_widget *w = calloc(1, sizeof(*w));
    vui_widget_init(w, r, &picker_ops);
    w->flags |= VUI_FOCUSABLE;
    vui_name(w, _("Wallpaper"));
}

static bool theme_is(const char *name)
{
    char now[16];
    vel_setting("theme", now, sizeof(now), "dark");
    return strcmp(now, name) == 0;
}

static void on_dark(vui_widget *w, void *ctx)
{
    (void)ctx;
    vui_theme_set(vui_checkbox_checked(w) ? "dark" : "light");
    vui_timer(settings_win, 1, false, reshow, NULL); // High contrast is off then
}

static void on_contrast(vui_widget *w, void *ctx) // M37e
{
    (void)ctx;
    vui_theme_set(vui_checkbox_checked(w) ? "contrast" : "dark");
    vui_timer(settings_win, 1, false, reshow, NULL);
}

static void row_dark(vui_widget *r) { vui_checkbox(r, "", !theme_is("light"), on_dark, NULL); }
static void row_contrast(vui_widget *r) { vui_checkbox(r, "", theme_is("contrast"), on_contrast, NULL); }
static void on_date(vui_widget *w, void *ctx) { (void)ctx; keep_int("panel-date", vui_checkbox_checked(w)); }
static void row_date(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("panel-date", 1) != 0, on_date, NULL); }
static void on_reader(vui_widget *w, void *ctx) { (void)ctx; keep_int("reader", vui_checkbox_checked(w)); }
static void row_reader(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("reader", 0) == 1, on_reader, NULL); } // M64
static void on_animations(vui_widget *w, void *ctx) { (void)ctx; keep_int("animations", vui_checkbox_checked(w)); }
static void row_animations(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("animations", 1) != 0, on_animations, NULL); }
static void row_autohide(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("dock-autohide", 0) == 1, on_autohide, NULL); }

static void row_accent(vui_widget *r) { option_row(r, "accent"); }
static void row_lock(vui_widget *r) { option_row(r, "lock-idle"); }
static void on_language_login(vui_widget *w, void *ctx) // /etc/locale is the greeter's, and of users who chose none
{
    (void)w, (void)ctx;
    char code[4], path[PATH_MAX], cmd[PATH_MAX + 40];
    vel_setting("language", code, sizeof(code), "en");
    if (code[0] == '\0')
        strcpy(code, "en");
    FILE *f = vel_settings_path(path, sizeof(path), "vel/locale") ? fopen(path, "w") : NULL;
    if (f == NULL)
        return;
    fprintf(f, "%s\n", code);
    if (fclose(f) == 0 && snprintf(cmd, sizeof(cmd), "vauth /usr/bin/cp %s /etc/locale", path) < (int)sizeof(cmd))
        wm_spawn(cmd);
}

static void row_language(vui_widget *r) { option_row(r, "language"); }
static void row_language_login(vui_widget *r) { vui_button(r, _("Use my language there too"), on_language_login, NULL); }

static void row_layout(vui_widget *r) { option_row(r, "layout"); }

static void row_delay(vui_widget *r) { vui_slider(r, 150, 1000, (int)vel_setting_int("key-delay", 400), on_slider, "key-delay"); }
static void row_rate(vui_widget *r) { vui_slider(r, 10, 200, (int)vel_setting_int("key-rate", 35), on_slider, "key-rate"); }
static void row_speed(vui_widget *r) { vui_slider(r, 1, 4, (int)vel_setting_int("pointer-speed", 2), on_slider, "pointer-speed"); }
static void row_double(vui_widget *r) { vui_slider(r, 200, 900, (int)vel_setting_int("double-click", 400), on_slider, "double-click"); }
static void row_natural(vui_widget *r) { vui_checkbox(r, "", vel_setting_int("natural-scroll", 0) == 1, on_natural, NULL); }

static void row_volume(vui_widget *r)
{
    int v = sound_master();
    if (v < 0)
        vui_label(r, _("no sound server"));
    else
        vui_slider(r, 0, 100, v, on_volume, NULL);
}

static void row_device(vui_widget *r) // shortcut: soundd plays to the one card the kernel drives; list them when it has more
{
    static const char *const card[] = { N_("Sound card") };
    if (access("/dev/dsp", F_OK) == 0)
        vui_choice(r, card, 1, 0, NULL, NULL);
    else
        vui_label(r, _("None"));
}

static void row_net_status(vui_widget *r)
{
    net_status = vui_label(r, "");
    net_refresh();
}

static void row_remote_desktop(vui_widget *r) { sharing_desktop = vui_checkbox(r, "", access("/etc/vsvc/vnc", F_OK) == 0, on_remote_desktop, NULL); }
static void row_rdp(vui_widget *r) { sharing_rdp = vui_checkbox(r, "", access("/etc/vsvc/rdp", F_OK) == 0, on_rdp, NULL); }
static void row_certificate(vui_widget *r) { sharing_cert = vui_label(r, ""); }
static void row_remote_login(vui_widget *r) { sharing_login = vui_checkbox(r, "", access("/etc/vsvc/ssh", F_OK) == 0, on_remote_login, NULL); }
static void row_fingerprint(vui_widget *r) { sharing_key = vui_label(r, ""); }
static void row_firewall(vui_widget *r) { sharing_firewall = vui_checkbox(r, "", true, on_firewall, NULL); }
static void row_ports(vui_widget *r) { sharing_ports = vui_label(r, ""); }

static void row_net_address(vui_widget *r)
{
    net_card = vui_textbox(r, 5);
    net_addr = vui_textbox(r, 16);
}

static void row_net_gateway(vui_widget *r)
{
    net_gw = vui_textbox(r, 14);
    net_dns = vui_textbox(r, 14);
    net_fill();
}

static void row_net_buttons(vui_widget *r)
{
    vui_button(r, _("Use this address"), on_net_apply, NULL);
    vui_button(r, _("Use DHCP"), on_net_dhcp, NULL);
}

static void row_full_name(vui_widget *r)
{
    struct passwd *pw = getpwuid(getuid());
    full_name = vui_textbox(r, 20);
    if (pw && pw->pw_gecos)
        vui_textbox_set_text(full_name, pw->pw_gecos);
    vui_button(r, _("Save"), on_full_name, NULL);
}

static uint32_t *face; // the user's picture, or NULL
static int face_size;  // on the screen

static void face_measure(vui_widget *w, int *pw, int *ph) { (void)w; *pw = *ph = 32; }
static void face_draw(vui_widget *w)
{
    if (face)
        vui_blit_alpha(w->win, w->x, w->y + (w->h - 32) / 2, face, face_size, face_size);
    else
        vui_icon(w->win, "users", w->x + 6, w->y + (w->h - 20) / 2, 20, vui_palette()->icon);
}

static void face_chosen(const char *path, void *ctx)
{
    (void)ctx;
    vel_setting_set("picture", path);
    vui_timer(settings_win, 1, false, reshow, NULL);
}

static void on_face(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_file_dialog(_("Your picture"), false, pictures_dir(), ".png .jpg .jpeg .bmp .gif", face_chosen, NULL);
}

static void on_no_face(vui_widget *w, void *ctx) { (void)w; face_chosen("", ctx); }

static void row_face(vui_widget *r)
{
    static const struct vui_ops ops = { .measure = face_measure, .draw = face_draw };
    char file[PATH_MAX];
    free(face);
    face = vel_setting("picture", file, sizeof(file), "") && file[0] ? face_read(file, face_size = face_px(32)) : NULL;
    vui_widget *w = calloc(1, sizeof(*w));
    vui_widget_init(w, r, &ops);
    vui_button(r, _("Choose…"), on_face, NULL);
    if (face)
        vui_button(r, _("Remove"), on_no_face, NULL);
}

static void row_password(vui_widget *r) { vui_button(r, _("Change password…"), on_password, NULL); }

static void row_system(vui_widget *r)
{
    char text[128] = "vel-os", line[128];
    FILE *f = fopen("/etc/os-release", "r");
    while (f && fgets(line, sizeof(line), f))
        if (strncmp(line, "PRETTY_NAME=", 12) == 0)
        {
            line[strcspn(line, "\n")] = '\0';
            snprintf(text, sizeof(text), "%s", line + 12 + (line[12] == '"'));
            text[strcspn(text, "\"")] = '\0';
        }
    if (f)
        fclose(f);
    vui_label(r, text);
}

static void row_kernel(vui_widget *r)
{
    struct utsname u;
    char text[160] = "?";
    if (uname(&u) == 0)
        snprintf(text, sizeof(text), "%s %s", u.sysname, u.release);
    vui_label(r, text);
}

static void row_memory(vui_widget *r)
{
    char line[96], text[48] = "?";
    long kb;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "MemTotal: %ld kB", &kb) == 1)
            snprintf(text, sizeof(text), "%ld MiB", kb / 1024);
    if (f)
        fclose(f);
    vui_label(r, text);
}

static void row_screen(vui_widget *r)
{
    char text[64];
    snprintf(text, sizeof(text), _("%ux%u (the largest is %ux%u)"), screen_w, screen_h, boot_w, boot_h);
    vui_label(r, text);
}

static void row_zone(vui_widget *r) { option_row(r, "timezone"); }

static void row_cpu(vui_widget *r)
{
#ifdef __x86_64__
    unsigned regs[12] = { 0 };
    char text[49];
    for (unsigned i = 0; i < 3; i++)
        __get_cpuid(0x80000002 + i, &regs[4 * i], &regs[4 * i + 1], &regs[4 * i + 2], &regs[4 * i + 3]);
    snprintf(text, sizeof(text), "%.48s", (char *)regs);
    char *name = text + strspn(text, " ");
    vui_label(r, name[0] ? name : "?");
#else
    vui_label(r, "64-bit ARM"); // no program may read its name
#endif
}

static void row_disk(vui_widget *r)
{
    struct statvfs v;
    char text[64] = "?";
    if (statvfs("/", &v) == 0)
        snprintf(text, sizeof(text), _("%ld MiB, %ld MiB free"), (long)(v.f_blocks * v.f_frsize >> 20), (long)(v.f_bavail * v.f_frsize >> 20));
    vui_label(r, text);
}

// ---- login items and background items (M53b, session.h) ----

static char login_lines[SESSION_MAX][64], bg_names[SESSION_MAX][64];
static int bg_on[SESSION_MAX];
static vui_widget *login_new;

// changes are shown after the click's event: the button that was clicked goes with the rows
static void on_login_remove(vui_widget *w, void *ctx)
{
    login_item_set(login_lines[(long)ctx], 0);
    vui_timer(w->win, 1, false, reshow, NULL);
}

static void on_login_add(vui_widget *w, void *ctx)
{
    (void)ctx;
    login_item_set(vui_textbox_text(login_new), 1);
    vui_timer(w->win, 1, false, reshow, NULL);
}

static void on_background_switch(vui_widget *w, void *ctx)
{
    long i = (long)ctx;
    background_item_set(bg_names[i], !bg_on[i]);
    vui_timer(w->win, 1, false, reshow, NULL);
}

static void row_login_items(vui_widget *r)
{
    vui_widget *list = vui_vbox(r);
    int n = login_items(login_lines, SESSION_MAX);
    for (long i = 0; i < n; i++)
    {
        vui_widget *item = vui_hbox(list);
        vui_expand(vui_label(item, login_lines[i]));
        vui_button(item, _("Remove"), on_login_remove, (void *)i);
    }
    if (n == 0)
        vui_label(list, _("None"));
}

static void row_login_add(vui_widget *r)
{
    login_new = vui_textbox(r, 16);
    vui_button(r, _("Add"), on_login_add, NULL);
}

static void row_background(vui_widget *r)
{
    vui_widget *list = vui_vbox(r);
    int n = background_items(bg_names, bg_on, SESSION_MAX);
    for (long i = 0; i < n; i++)
    {
        vui_widget *item = vui_hbox(list);
        vui_expand(vui_label(item, bg_names[i]));
        vui_name(vui_checkbox(item, "", bg_on[i], on_background_switch, (void *)i), bg_names[i]);
    }
    if (n == 0)
        vui_label(list, _("None"));
}

// M54c: the installed apps that declare a permission; velrun starts them without it from their next start on
static struct vui_bundle apps[32];
static const char *const permissions[] = { "network", "files" };

static void on_app_permission(vui_widget *w, void *ctx) // ctx: the app * 2 + the permission
{
    const char *id = apps[(long)ctx / 2].id, *what = permissions[(long)ctx % 2];
    app_allowed(what, id, !app_allowed(what, id, -1));
    vui_timer(w->win, 1, false, reshow, NULL);
}

static void app_permission(vui_widget *r, long what)
{
    vui_widget *list = vui_vbox(r);
    int n = vui_bundles(apps, 32), shown = 0;
    for (long i = 0; i < n; i++)
    {
        char words[132], word[16];
        snprintf(words, sizeof(words), " %s ", apps[i].permissions);
        snprintf(word, sizeof(word), " %s ", permissions[what]);
        if (strstr(words, word) == NULL)
            continue;
        vui_widget *item = vui_hbox(list);
        vui_expand(vui_label(item, apps[i].name));
        vui_name(vui_checkbox(item, "", app_allowed(permissions[what], apps[i].id, -1), on_app_permission, (void *)(i * 2 + what)), apps[i].name);
        shown++;
    }
    if (shown == 0)
        vui_label(list, _("None"));
}

static void row_app_network(vui_widget *r) { app_permission(r, 0); }
static void row_app_files(vui_widget *r)   { app_permission(r, 1); }

// ---- notifications (notify_rules.h) ----

static void on_silent(vui_widget *w, void *ctx)
{
    (void)ctx;
    silent_set(vui_checkbox_checked(w));
    wm_reload();
}

static vui_widget *silent_box; // NULL: that row is not shown
static void row_silent(vui_widget *r) { silent_box = vui_checkbox(r, "", silent_now(), on_silent, NULL); }

static void on_event(vui_window *win, const struct wm_event *e, void *ctx)
{
    (void)win, (void)ctx;
    if (e->type == WM_RELOAD && silent_box && vui_checkbox_checked(silent_box) != silent_now()) // the hours, or the panel's center
        vui_checkbox_set(silent_box, silent_now());
}

static vui_widget *silent_on, *silent_from, *silent_to;

static void on_silent_hours(vui_widget *w, void *ctx) // kept once both are times
{
    (void)w, (void)ctx;
    const char *from = vui_textbox_text(silent_from), *to = vui_textbox_text(silent_to);
    char v[32];
    if (silent_minutes(from) < 0 || silent_minutes(to) < 0)
        return;
    snprintf(v, sizeof(v), "%d %s %s", vui_checkbox_checked(silent_on), from, to);
    keep("silent-hours", v);
}

static void row_silent_hours(vui_widget *r)
{
    struct silent_hours s = silent_hours();
    silent_from = vui_textbox(r, 5);
    vui_textbox_set_text(silent_from, s.from);
    vui_name(silent_from, _("From"));
    vui_label(r, "\u2013");
    silent_to = vui_textbox(r, 5);
    vui_textbox_set_text(silent_to, s.to);
    vui_name(silent_to, _("To"));
    silent_on = vui_checkbox(r, "", s.on, on_silent_hours, NULL);
    vui_textbox_on_change(silent_from, on_silent_hours, NULL);
    vui_textbox_on_change(silent_to, on_silent_hours, NULL);
}

static struct notifier senders[NOTIFIERS];
static void on_notifier(vui_widget *w, void *ctx) { app_allowed("notifications", senders[(long)ctx].id, vui_checkbox_checked(w)); }

static void row_notifiers(vui_widget *r)
{
    vui_widget *list = vui_vbox(r);
    long n = notifiers(senders, NOTIFIERS);
    for (long i = 0; i < n; i++)
    {
        const char *name = strcmp(senders[i].id, NOTIFY_SYSTEM) == 0 ? _("System") : _(senders[i].name);
        vui_widget *item = vui_hbox(list);
        vui_expand(vui_label(item, name));
        vui_name(vui_checkbox(item, "", app_allowed("notifications", senders[i].id, -1), on_notifier, (void *)i), name);
    }
    if (n == 0)
        vui_label(list, _("No app has sent any yet"));
}

static const struct row {
    int section;
    const char *label;
    void (*make)(vui_widget *row);
} rows[] = {
    { DISPLAY, N_("Screen"), row_screen }, { DISPLAY, N_("Resolution"), row_resolution },
    { APPEARANCE, N_("Wallpaper"), row_wallpaper }, { APPEARANCE, N_("Dark mode"), row_dark }, { APPEARANCE, N_("High contrast"), row_contrast },
    { APPEARANCE, N_("Accent color"), row_accent },
    { APPEARANCE, N_("Show the date in the panel"), row_date }, { APPEARANCE, N_("Hide the dock automatically"), row_autohide },
    { APPEARANCE, N_("Animations"), row_animations },
    { APPEARANCE, N_("Interface size"), row_scale }, { APPEARANCE, N_("Screen reader (Ctrl+Alt+S)"), row_reader },
    { APPEARANCE, N_("Lock the screen after"), row_lock },
    { LANGUAGE, N_("Language, from the next login"), row_language }, { LANGUAGE, N_("Login screen"), row_language_login },
    { KEYBOARD, N_("Layout"), row_layout }, { KEYBOARD, N_("Key repeat delay"), row_delay }, { KEYBOARD, N_("Key repeat interval"), row_rate },
    { MOUSE, N_("Pointer speed"), row_speed }, { MOUSE, N_("Double-click speed"), row_double }, { MOUSE, N_("Natural scrolling"), row_natural },
    { SOUND, N_("Volume"), row_volume }, { SOUND, N_("Output device"), row_device },
    { NOTIFICATIONS, N_("Silent mode"), row_silent }, { NOTIFICATIONS, N_("Silent every day"), row_silent_hours },
    { NOTIFICATIONS, N_("Notifications from"), row_notifiers },
    { NETWORK, N_("Status"), row_net_status }, { NETWORK, N_("Card and address/prefix"), row_net_address },
    { NETWORK, N_("Gateway and DNS"), row_net_gateway }, { NETWORK, N_("Apply"), row_net_buttons },
    { SHARING, N_("Remote login (SSH, keys only)"), row_remote_login }, { SHARING, N_("Remote desktop (VNC, through SSH)"), row_remote_desktop },
    { SHARING, N_("Host key"), row_fingerprint },
    { SHARING, N_("Remote desktop (Windows, RDP)"), row_rdp }, { SHARING, N_("Certificate of remote desktop"), row_certificate },
    { SHARING, N_("Firewall"), row_firewall }, { SHARING, N_("Ports open to others"), row_ports },
    { USERS, N_("Picture on the login screen"), row_face }, { USERS, N_("Full name"), row_full_name }, { USERS, N_("Password"), row_password },
    { LOGIN, N_("Open at login"), row_login_items }, { LOGIN, N_("Add a program"), row_login_add },
    { LOGIN, N_("Allow in background"), row_background }, { LOGIN, N_("Apps that may use the network"), row_app_network },
    { LOGIN, N_("Apps that may use your files"), row_app_files },
    { ABOUT, N_("System"), row_system }, { ABOUT, N_("Kernel"), row_kernel }, { ABOUT, N_("Processor"), row_cpu },
    { ABOUT, N_("Memory"), row_memory }, { ABOUT, N_("Disk"), row_disk },
    { ABOUT, N_("Time zone"), row_zone },
};
#define NROWS (int)(sizeof(rows) / sizeof(rows[0]))

static vui_widget *sidebar, *search, *content;
static int current, listed[NSECTIONS], nlisted;

static bool matches(const char *text, const char *filter) // case-insensitive substring
{
    for (size_t n = strlen(filter); *text; text++)
    {
        size_t i = 0;
        while (i < n && tolower((unsigned char)text[i]) == tolower((unsigned char)filter[i]))
            i++;
        if (i == n)
            return true;
    }
    return filter[0] == '\0';
}

static bool row_shown(const struct row *r, const char *filter)
{
    if (filter[0] && r->section == NETWORK) // all or none: its buttons read the boxes of the other rows
    {
        bool any = false;
        for (int i = 0; i < NROWS; i++)
            any |= rows[i].section == NETWORK && (matches(_(rows[i].label), filter) || matches(_(section_names[NETWORK]), filter));
        return any;
    }
    return filter[0] ? matches(_(r->label), filter) || matches(_(section_names[r->section]), filter) : r->section == current;
}

static int flash_timer; // rows the search found have HOVER behind them until it fires

static void flash_end(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    flash_timer = 0;
    for (vui_widget *w = content->first; w; w = w->next)
        if (w->first) // a row
            vui_box_colour(w, VUI_COLOUR(window)), vui_invalidate(w);
}

static void show(void)
{
    const char *filter = vui_textbox_text(search);
    while (content->first)
        vui_destroy(content->first);
    sharing_login = sharing_desktop = sharing_key = sharing_firewall = sharing_ports = sharing_rdp = sharing_cert = silent_box = NULL;
    int section = -1;
    bool flash = false;
    for (int i = 0; i < NROWS; i++)
        if (row_shown(&rows[i], filter))
        {
            if (rows[i].section != section) // the group's label
            {
                if (section >= 0)
                    vui_gap(content, 12);
                vui_label_look(vui_label(content, _(section_names[rows[i].section])), VUI_NORMAL, VUI_COLOUR(text_secondary));
                vui_gap(content, 4);
            }
            else
                vui_line(content, VUI_COLOUR(row_line));
            section = rows[i].section;
            vui_widget *r = vui_hbox(content); // UI.md's settings row: 36 px, the label left, the control right
            if (filter[0] && matches(_(rows[i].label), filter))
                vui_box_colour(r, VUI_COLOUR(hover)), flash = true;
            vui_box_set(r, 5, 8);
            vui_box_least(r, 36);
            vui_expand(vui_label(r, _(rows[i].label)));
            rows[i].make(r);
        }
    if (flash_timer > 0)
        vui_timer_cancel(settings_win, flash_timer);
    flash_timer = flash ? vui_timer(settings_win, 700, false, flash_end, NULL) : 0;
    sharing_refresh(NULL, NULL);
    vui_window_set_title(settings_win, filter[0] ? _("Search") : _(section_names[current]));
    vui_changed(content);
}

// the sidebar: every section, or those with a row the search finds
static void list_sections(void)
{
    static const char *const icons[NSECTIONS] = { "display", "appearance", "browser", "keyboard", "mouse", "sound", "bell", "network", "sharing", "users", "login", "about" };
    const char *filter = vui_textbox_text(search);
    vui_list_clear(sidebar);
    nlisted = 0;
    for (int s = 0; s < NSECTIONS; s++)
    {
        bool any = filter[0] == '\0';
        for (int i = 0; i < NROWS && !any; i++)
            any = rows[i].section == s && row_shown(&rows[i], filter);
        if (any)
        {
            listed[nlisted++] = s;
            vui_list_icon(sidebar, vui_list_add(sidebar, _(section_names[s])), icons[s]);
            if (s == current)
                vui_list_select(sidebar, nlisted - 1);
        }
    }
}

static void relist(vui_window *win, void *ctx)
{
    (void)win, (void)ctx;
    list_sections();
}

static void on_section(vui_widget *w, void *ctx)
{
    (void)ctx;
    int i = vui_list_selected(w);
    if (i < 0 || i >= nlisted)
        return;
    current = listed[i];
    if (vui_textbox_text(search)[0]) // a section picked: its rows, not the search's; the list is redone after this event
    {
        vui_textbox_set_text(search, "");
        vui_timer(w->win, 1, false, relist, NULL);
    }
    show();
}

static void on_search(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    list_sections();
    show();
}

// settings NAME: a section by its English name, or the rows of that name, found as the search field does
static void open_at(const char *name)
{
    for (int s = 0; s < NSECTIONS; s++)
        if (strcmp(section_names[s], name) == 0)
        {
            current = s;
            return;
        }
    vui_textbox_set_text(search, _(name));
}

// settings --selftest: every section laid out, and no text cut off (M63)
static int selftest(vui_window *win)
{
    int cut = 0, found = 0;
    const char *was = getenv("HOME");
    char *home = strdup(was ? was : "/"); // the wallpaper tile shows the picture: in a home of its own
    mkdir("/tmp/settings-home", 0700);
    setenv("HOME", "/tmp/settings-home", 1);
    vel_setting_set("wallpaper-image", "/usr/share/images/gradient.png");
    load_thumb();
    if (thumb == NULL || thumb[0] == thumb[THUMB_W - 1])
        printf("settings-selftest: no picture in the wallpaper tile\n"), cut++;
    if (thumb_selected() != OWN)
        printf("settings-selftest: the own picture is not the chosen one\n"), cut++;
    for (int i = 0; i < OWN; i++)
    {
        pick_wallpaper(NULL, i);
        if (thumb_selected() != i || thumb || (i >= COUNT(wallpapers) && shipped[i - COUNT(wallpapers)] == NULL))
            printf("settings-selftest: wallpaper %d can't be chosen\n", i), cut++;
    }
    vel_setting_set("wallpaper-image", "");
    load_thumb();
    uint32_t *round = face_read("/usr/share/images/gradient.png", 32);
    if (round == NULL || round[0] >> 24 != 0 || round[16 * 32 + 16] >> 24 != 255 || face_read("/tmp", 32) || face_read("/etc/passwd", 32))
        printf("settings-selftest: the user's picture is not a circle\n"), cut++;
    free(round);
    setenv("HOME", home, 1);
    free(home);
    vui_textbox_set_text(search, _("Wallpaper"));
    show();
    for (vui_widget *w = content->first; w; w = w->next)
        found += w->first != NULL;
    if (found != 1)
        printf("settings-selftest: the search found %d rows\n", found), cut++;
    for (int i = 0; i < NROWS; i++) // each row as a search shows it, without its neighbours
    {
        vui_textbox_set_text(search, _(rows[i].label));
        show();
        vui_update(win);
    }
    vui_textbox_set_text(search, "");
    open_at("Network");
    if (current != NETWORK || vui_textbox_text(search)[0])
        printf("settings-selftest: Network opened section %d\n", current), cut++;
    open_at("Dark mode");
    if (strcmp(vui_textbox_text(search), _("Dark mode")) != 0)
        printf("settings-selftest: Dark mode was not looked for\n"), cut++;
    vui_textbox_set_text(search, "");
    for (current = 0; current < NSECTIONS; current++)
    {
        show();
        vui_update(win);
        int n = vui_cut_off(vui_root(win));
        if (n)
            printf("settings-selftest: %d cut off in %s\n", n, section_names[current]);
        cut += n;
    }
    printf("settings-selftest: %s, %s, sidebar on the %s\n", cut ? "FAILED" : "ok", _("Display"),
           sidebar->x > content->x ? "right" : "left");
    return cut != 0;
}

// settings --rows, for search: a line per section and row: the argument that opens it, its name, a row's section
static int print_rows(void)
{
    for (int s = 0; s < NSECTIONS; s++)
        printf("%s\t%s\t\n", section_names[s], _(section_names[s]));
    for (int i = 0; i < NROWS; i++)
        printf("%s\t%s\t%s\n", rows[i].label, _(rows[i].label), _(section_names[rows[i].section]));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--rows") == 0)
        return print_rows();
    FILE *f = fopen("/dev/fbmode", "r");
    if (f)
        fscanf(f, "%ux%u %ux%u", &screen_w, &screen_h, &boot_w, &boot_h), fclose(f);
    vui_window *win = settings_win = vui_window_new(_("Settings"), 720, 480);
    if (win == NULL)
        return 1;
    vui_widget *bar = vui_toolbar(win);
    vui_toolbar_title(bar);
    search = vui_textbox(bar, 22);
    vui_textbox_placeholder(search, _("Search"), true);
    vui_textbox_on_change(search, on_search, NULL);
    vui_name(search, _("Search"));
    vui_box_set(vui_root(win), 0, 0);
    vui_widget *main_row = vui_hbox(vui_root(win));
    vui_box_set(main_row, 0, 0);
    vui_expand(main_row);
    vui_widget *side = vui_vbox(main_row);
    vui_box_set(side, 0, 0);
    vui_box_colour(side, VUI_COLOUR(title_unfocused));
    vui_gap(side, 4);
    sidebar = vui_list(side, NSECTIONS, on_section, NULL);
    vui_list_sidebar(sidebar);
    vui_expand(sidebar);
    vui_name(sidebar, _("Settings"));
    vui_line(main_row, VUI_COLOUR(title_line)); // seen only in high contrast
    vui_widget *area = vui_scroll(main_row, 380); // 12 px over the content and 18 at its sides
    vui_expand(area->parent); // the scroll area takes the rest of the width
    vui_box_set(area, 0, 0);
    vui_gap(area, 12);
    vui_widget *middle = vui_hbox(area);
    vui_box_set(middle, 0, 0);
    vui_gap(middle, 18);
    content = vui_vbox(middle);
    vui_box_set(content, 0, 0);
    vui_expand(content);
    vui_gap(middle, 18 - 8); // the scroll bar's place is the rest
    vui_gap(area, 12);
    bool test = argc > 1 && strcmp(argv[1], "--selftest") == 0;
    if (argc > 1 && !test)
        open_at(argv[1]);
    list_sections();
    show();
    if (test)
        return selftest(win);
    vui_timer(win, 1000, true, sharing_refresh, NULL);
    vui_on_event(win, on_event, NULL);
    return vui_run(win);
}
