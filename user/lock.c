// lock (M32c): the lock screen. wm starts it on Ctrl+Alt+L or after the idle time in ~/.config/lock-idle,
// and while it runs wm draws and gives input to nothing else. It checks the password of whoever runs wm
// (auth.h: setuid root, like sudo, to read /etc/shadow); the right one asks wm to unlock (WM_REQ_UNLOCK) and
// it exits. If it is killed instead, wm starts another.
#include <pwd.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "auth.h"

static vui_window *win;
static vui_widget *password_box, *message;
static const char *user;

static void try_password(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char password[128];
    snprintf(password, sizeof(password), "%s", vui_textbox_text(password_box));
    vui_textbox_set_text(password_box, "");
    if (password_ok(user, password)) // wipes password
    {
        wm_unlock();
        vui_quit(win);
        return;
    }
    sleep(1); // slows down guessing, as login does
    vui_label_set_text(message, _("Wrong password"));
    vui_focus(password_box);
}

int main(void)
{
    struct passwd *pw = getpwuid(getuid());
    if (pw == NULL)
        return 1;
    user = pw->pw_name;
    win = vui_window_new(_("Locked"), 0, 0);
    if (win == NULL)
    {
        fprintf(stderr, "lock: run me from wm\n");
        return 1;
    }
    vui_widget *root = vui_root(win);
    char who[80];
    snprintf(who, sizeof(who), _("%s is locked"), user);
    vui_label(root, who);
    password_box = vui_textbox(root, 24);
    vui_textbox_set_password(password_box, true);
    vui_textbox_on_enter(password_box, try_password, NULL);
    char ask[64];
    snprintf(ask, sizeof(ask), "%-32s", _("Password:")); // room for the messages
    message = vui_label(root, ask);
    vui_focus(password_box);
    return vui_run(win) < 0;
}
