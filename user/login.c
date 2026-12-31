// Asks for a user name and password on the console, then starts that user's shell as them.
// init runs it as root, so it can read /etc/shadow and change to any user.
#define _DEFAULT_SOURCE
#include <grp.h>
#include <pwd.h>
#include <velos/settings.h>
#include "auth.h"
#include "keyring.h"

int main(void)
{
    // the console's user gets the screen, the raw input devices and the sound (root's, 0600, at boot)
    static const char *const devices[] = { "/dev/fb0", "/dev/fbmode", "/dev/fbcursor", "/dev/input", "/dev/dsp" };
    char name[64], password[128], again[128];
    struct passwd *pw;

    for (;;)
    {
        ask("login: ", name, sizeof(name), 1);
        ask("password: ", password, sizeof(password), 0);

        memcpy(again, password, sizeof(again)); // for the keyring (M53c)
        long wait = 0;
        int ok = auth_check("login", name, password, &wait); // wipes password
        pw = getpwnam(name);
        if (ok == 1 && pw != NULL)
            keyring_tell("unlock", pw->pw_uid, again, NULL);
        explicit_bzero(again, sizeof(again));
        if (ok == 1 && pw != NULL)
            break;
        if (ok < 0)
        {
            printf("Too many wrong passwords: try again in %ld s\n", wait);
            continue;
        }
        sleep(1); // slows down guessing
        printf("Login incorrect\n");
    }

    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        chown(devices[i], pw->pw_uid, pw->pw_gid);

    // group first: after setuid we are no longer root and may not change it
    if (initgroups(pw->pw_name, pw->pw_gid) < 0 || setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0)
    {
        perror("login: cannot change user");
        return 1;
    }

    setenv("HOME", pw->pw_dir, 1);
    setenv("USER", pw->pw_name, 1);
    setenv("SHELL", pw->pw_shell, 1);
    vel_zone_apply(); // as the user: it reads their settings
    char *argv[] = { pw->pw_shell, NULL };
    execv(argv[0], argv);
    perror("login: cannot start the shell");
    return 1;
}
