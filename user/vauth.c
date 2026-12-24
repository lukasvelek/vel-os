// vauth command [args] (M53c): the graphical admin password prompt. Setuid root, like sudo, and with sudo's rules
// (/etc/sudoers, the caller's own password, auth.h's rate limit and log), but it asks in a window, so Settings and
// the store can run one privileged command without a terminal. Root is let through without asking. Exit status:
// the command's, or 1 if the password was not given.
#include <grp.h>
#include <pwd.h>
#include <sys/wait.h>
#include <velos/vui.h>
#include <velos/wm.h>
#include "auth.h"

static vui_window *win;
static vui_widget *password_box, *message;
static struct passwd *pw;
static int granted;

static void try_password(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    char password[128];
    snprintf(password, sizeof(password), "%s", vui_textbox_text(password_box));
    vui_textbox_set_text(password_box, "");
    long wait = 0;
    int ok = auth_check("vauth", pw->pw_name, password, &wait); // wipes password
    if (ok == 1)
    {
        granted = 1;
        vui_quit(win);
        return;
    }
    char text[64];
    if (ok < 0)
        snprintf(text, sizeof(text), _("Too many tries: wait %ld s"), wait);
    else
    {
        sleep(1); // slows down guessing, as sudo does
        snprintf(text, sizeof(text), _("Wrong password"));
    }
    vui_label_set_text(message, text);
    vui_focus(password_box);
}

static void cancel(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    vui_quit(win);
}

int main(int argc, char **argv)
{
    if (argc < 2 || argv[1][0] != '/')
    {
        fprintf(stderr, "usage: vauth /path/to/command [args]\n");
        return 1;
    }
    uid_t uid = getuid();
    pw = getpwuid(uid);
    if (uid != 0)
    {
        if (pw == NULL || !auth_sudoer(pw->pw_name))
        {
            if (pw != NULL)
                auth_log("vauth", pw->pw_name, "refused: not in /etc/sudoers");
            fprintf(stderr, "vauth: /etc/sudoers does not let you\n");
            return 1;
        }
        // the live system (M61a): its only account's password is printed on the screen, and nothing on it lasts
        granted = access("/usr/lib/vel-boot/boot/kernel", F_OK) == 0;
    }
    if (uid != 0 && !granted)
    {
        win = vui_window_new(_("Administrator password"), 0, 0);
        if (win == NULL)
        {
            fprintf(stderr, "vauth: run me from wm\n");
            return 1;
        }
        vui_widget *root = vui_root(win);
        const char *name = strrchr(argv[1], '/') + 1;
        char text[160];
        snprintf(text, sizeof(text), _("%.40s needs an administrator to go on."), name);
        vui_label(root, text);
        snprintf(text, sizeof(text), _("Password for %.40s:"), pw->pw_name);
        message = vui_label(root, text);
        password_box = vui_textbox(root, 24);
        vui_textbox_set_password(password_box, true);
        vui_textbox_on_enter(password_box, try_password, NULL);
        vui_widget *buttons = vui_hbox(root);
        vui_button(buttons, _("Cancel"), cancel, NULL);
        vui_button_set_default(vui_button(buttons, _("OK"), try_password, NULL));
        vui_focus(password_box);
        vui_run(win);
        if (!granted)
            return 1;
        auth_log("vauth", pw->pw_name, "ran as root");
        for (int i = 0; i < 4; i++)
            close(WM_FD_PIXELS + i); // the window goes now, not when the command ends
    }
    // euid is 0 here, so these set the real and saved ids too: the command is fully root
    if (setgroups(0, NULL) < 0 || setgid(0) < 0 || setuid(0) < 0)
    {
        perror("vauth: cannot become root");
        return 1;
    }
    char *env[] = { "PATH=/bin:/usr/bin", "HOME=/root", "USER=root", NULL }; // nothing of the caller's steers a root program
    execve(argv[1], argv + 1, env);
    fprintf(stderr, "vauth: %s: ", argv[1]);
    perror(NULL);
    return 127;
}
