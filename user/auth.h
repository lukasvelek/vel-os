// Asking for and checking passwords: shared by login and sudo, which run as root to read /etc/shadow.
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "crypt.h"

// prints prompt to stderr and reads one line into buf, without the newline; echo off for
// passwords when stdin is a terminal. Ctrl-D (end of input) exits with 1.
__attribute__((unused)) static void ask(const char *prompt, char *buf, size_t size, int echo) // (the greeter does not use it)
{
    struct termios saved, t;
    int tty = tcgetattr(STDIN_FILENO, &saved) == 0;
    t = saved;
    if (tty && !echo)
    {
        t.c_lflag &= ~ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
    }

    fprintf(stderr, "%s", prompt);
    char *line = fgets(buf, size, stdin);
    if (tty && !echo)
    {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        fprintf(stderr, "\n"); // the Enter the user typed wasn't shown either
    }
    if (line == NULL)
        exit(1);
    buf[strcspn(buf, "\n")] = '\0';
}

// whether password is name's; wipes password
static int password_ok(const char *name, char *password)
{
    // /etc/shadow holds sha512-crypt hashes (crypt.h); anything else never matches
    struct spwd *sp = getspnam(name);
    char hash[SHA512_CRYPT_MAX];
    int ok = sp != NULL && sha512_crypt(password, sp->sp_pwdp, hash) != NULL && strcmp(hash, sp->sp_pwdp) == 0;
    memset(password, 0, strlen(password));
    memset(hash, 0, sizeof(hash));
    return ok;
}
