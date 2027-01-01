// greeter (M27): the graphical login. init runs `wm greeter FD` as root; this checks a user name and
// password (auth.h, as login does), writes the name to FD, a pipe from init, and exits, which ends
// that wm. init then starts the user's own session (wm with the panel and the desktop). Restart and Shut down are
// here too: nobody is logged in and the greeter is root's.
#include <dirent.h>
#include <pwd.h>
#include <sys/reboot.h>
#include <velos/vui.h>
#include "auth.h"
#include "keyring.h"
#include "logincard.h"

static vui_window *win;
static vui_widget *user_box, *password_box, *message;
static vui_widget *at_name[3], *at_password[2]; // what is there only while the name, or the password, is asked for
static int result_fd = STDOUT_FILENO; // where the name of whoever logged in goes
static int remote; // M55b: seen over the network: no restart or shut down before a login, and no root

static void log_in(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    char password[128], again[128];
    snprintf(password, sizeof(password), "%s", vui_textbox_text(password_box));
    memcpy(again, password, sizeof(again)); // for the keyring (M53c)
    vui_textbox_set_text(password_box, ""); // the next try starts empty, win or lose
    long wait = 0;
    int ok = auth_check("greeter", vui_textbox_text(user_box), password, &wait); // wipes password
    struct passwd *pw = getpwnam(vui_textbox_text(user_box));
    if (remote && ok == 1 && pw != NULL && pw->pw_uid == 0)
        ok = 0;
    if (ok == 1 && pw != NULL)
        keyring_tell("unlock", pw->pw_uid, again, NULL);
    explicit_bzero(again, sizeof(again));
    if (ok < 0)
    {
        char text[64];
        snprintf(text, sizeof(text), _("Too many tries: wait %ld s"), wait);
        vui_label_set_text(message, text);
        return;
    }
    if (ok == 1 && pw != NULL)
    {
        dprintf(result_fd, "%s\n", pw->pw_name);
        vui_quit(win);
        return;
    }
    memset(password, 0, sizeof(password));
    sleep(1); // slows down guessing, as login does
    vui_label_set_text(message, _("Login incorrect"));
    vui_focus(password_box);
}

static void show(vui_widget *w, bool on)
{
    w->flags = on ? w->flags & ~VUI_HIDDEN : w->flags | VUI_HIDDEN;
}

static void ask_for(bool password) // one field at a time: the name, then its password
{
    show(user_box, !password);
    show(password_box, password);
    for (int i = 0; i < 3; i++)
        if (at_name[i])
            show(at_name[i], !password);
    for (int i = 0; i < 2; i++)
        show(at_password[i], password);
    // who has chosen a picture shows that there is such a user: to those at the machine only
    card_who(password ? vui_textbox_text(user_box) : "", password && !remote ? getpwnam(vui_textbox_text(user_box)) : NULL);
    vui_label_set_text(message, " ");
    vui_window_fit(win); // other widgets: laid out again
    vui_focus(password ? password_box : user_box);
}

static void next_field(vui_widget *w, void *ctx) // whether there is such a user is not said
{
    (void)w;
    (void)ctx;
    if (vui_textbox_text(user_box)[0])
        ask_for(true);
}

static void back(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    vui_textbox_set_text(password_box, "");
    vui_textbox_set_text(user_box, "");
    ask_for(false);
}

static void end_all(void *how)
{
    reboot((int)(long)how);
}

// M55a: sessions may be waiting behind this screen, or be looked at over the network
static void ask_then(int how)
{
    int others = 0;
    DIR *d = opendir("/run/sessions");
    for (struct dirent *e; d && (e = readdir(d)) != NULL;)
        others += e->d_name[0] != '.';
    if (d)
        closedir(d);
    if (others > 0)
        vui_confirm(_("Others are logged in"), _("Their unsaved work is lost."), how == RB_AUTOBOOT ? _("Restart") : _("Shut down"), end_all, (void *)(long)how);
    else
        reboot(how);
}

static void restart(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    ask_then(RB_AUTOBOOT);
}

static void shut_down(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    ask_then(RB_POWER_OFF);
}

int main(int argc, char **argv)
{
    if (argc > 1)
        result_fd = atoi(argv[1]);
    remote = argc > 2 && strcmp(argv[2], "remote") == 0;
    win = vui_window_new("VEL OS", 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "greeter: run me from wm\n");
        return 1;
    }
    vui_widget *root = vui_root(win);
    card_add(win);
    user_box = vui_textbox(root, 24);
    vui_textbox_placeholder(user_box, _("User name"), false);
    vui_name(user_box, _("User name"));
    vui_textbox_on_enter(user_box, next_field, NULL);
    password_box = vui_textbox(root, 24);
    vui_textbox_placeholder(password_box, _("Password"), false);
    vui_name(password_box, _("Password"));
    vui_textbox_set_password(password_box, true);
    vui_textbox_on_enter(password_box, log_in, NULL);
    message = vui_label(root, " "); // room for what goes here
    vui_widget *row = vui_hbox(root);
    vui_box_set(row, 0, 6);
    if (!remote)
    {
        at_name[0] = vui_button(row, _("Restart"), restart, NULL);
        at_name[1] = vui_button(row, _("Shut down"), shut_down, NULL);
    }
    at_password[0] = vui_button(row, _("Back"), back, NULL);
    vui_expand(vui_label(row, ""));
    vui_button_set_default(at_name[2] = vui_button(row, _("Next"), next_field, NULL));
    vui_button_set_default(at_password[1] = vui_button(row, _("Log in"), log_in, NULL));
    ask_for(false);
    return vui_run(win) < 0;
}
