// greeter (M27): the graphical login. init runs `wm greeter FD` as root; this checks a user name and
// password (auth.h, as login does), writes the name to FD, a pipe from init, and exits, which ends
// that wm. init then starts the user's own session (`wm panel term`). Restart and Shut down are
// here too: nobody is logged in and the greeter is root's.
#include <pwd.h>
#include <sys/reboot.h>
#include <velos/vui.h>
#include "auth.h"

static vui_window *win;
static vui_widget *user_box, *password_box, *message;
static int result_fd = STDOUT_FILENO; // where the name of whoever logged in goes

static void log_in(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    char password[128];
    snprintf(password, sizeof(password), "%s", vui_textbox_text(password_box));
    vui_textbox_set_text(password_box, ""); // the next try starts empty, win or lose
    long wait = 0;
    int ok = auth_check("greeter", vui_textbox_text(user_box), password, &wait); // wipes password
    struct passwd *pw = getpwnam(vui_textbox_text(user_box));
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

static void next_field(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    vui_focus(password_box);
}

static void restart(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    reboot(RB_AUTOBOOT);
}

static void shut_down(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    reboot(RB_POWER_OFF);
}

int main(int argc, char **argv)
{
    if (argc > 1)
        result_fd = atoi(argv[1]);
    win = vui_window_new("VEL OS", 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "greeter: run me from wm\n");
        return 1;
    }
    vui_widget *root = vui_root(win);
    vui_label(root, _("Welcome to VEL OS"));
    vui_label(root, _("User name:"));
    user_box = vui_textbox(root, 24);
    vui_textbox_on_enter(user_box, next_field, NULL);
    vui_label(root, _("Password:"));
    password_box = vui_textbox(root, 24);
    vui_textbox_set_password(password_box, true);
    vui_textbox_on_enter(password_box, log_in, NULL);
    message = vui_label(root, "                        "); // room for what goes here
    vui_widget *row = vui_hbox(root);
    vui_box_set(row, 0, 6);
    vui_button(row, _("Log in"), log_in, NULL);
    vui_button(row, _("Restart"), restart, NULL);
    vui_button(row, _("Shut down"), shut_down, NULL);
    return vui_run(win) < 0;
}
