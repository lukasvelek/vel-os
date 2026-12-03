// Asks for a user name and password on the console, then starts that user's shell as them.
// init runs it as root, so it can read /etc/shadow and change to any user.
#include <pwd.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

// reads one line into buf, without the newline; echo off for passwords
static void ask(const char *prompt, char *buf, size_t size, int echo)
{
    struct termios saved, t;
    tcgetattr(STDIN_FILENO, &saved);
    t = saved;
    if (!echo)
        t.c_lflag &= ~ECHO;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);

    printf("%s", prompt);
    fflush(stdout);
    char *line = fgets(buf, size, stdin);
    tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    if (!echo)
        printf("\n"); // the Enter the user typed wasn't shown either
    if (line == NULL)
        exit(1); // Ctrl-D: init starts a new login
    buf[strcspn(buf, "\n")] = '\0';
}

int main(void)
{
    // the console's user gets the screen and the raw input devices (root's, 0600, at boot)
    static const char *const devices[] = { "/dev/fb0", "/dev/kbd", "/dev/mouse" };
    char name[64], password[128];
    struct passwd *pw;

    for (;;)
    {
        ask("login: ", name, sizeof(name), 1);
        ask("password: ", password, sizeof(password), 0);

        // shortcut: /etc/shadow holds plain-text passwords, protected only by its mode (0600, root);
        // store crypt() hashes once mlibc has crypt
        pw = getpwnam(name);
        struct spwd *sp = pw != NULL ? getspnam(name) : NULL;
        int ok = sp != NULL && strcmp(sp->sp_pwdp, password) == 0;
        memset(password, 0, sizeof(password));
        if (ok)
            break;
        sleep(1); // slows down guessing
        printf("Login incorrect\n");
    }

    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        chown(devices[i], pw->pw_uid, pw->pw_gid);

    // group first: after setuid we are no longer root and may not change it
    if (setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0)
    {
        perror("login: cannot change user");
        return 1;
    }

    setenv("HOME", pw->pw_dir, 1);
    setenv("USER", pw->pw_name, 1);
    setenv("SHELL", pw->pw_shell, 1);
    char *argv[] = { pw->pw_shell, NULL };
    execv(argv[0], argv);
    perror("login: cannot start the shell");
    return 1;
}
