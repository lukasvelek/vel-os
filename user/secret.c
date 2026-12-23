// secret (M53c): the keyring (keyring.h) from the command line.
//   secret set NAME      keeps what is on stdin (a line, not shown, on a terminal)
//   secret get NAME | delete NAME | list | lock
//   secret unlock        after a login without the password (an SSH key), or when root changed the password: asks for the
//                        one the keyring still has
//   secret change        asks for the keyring's password and a new one
// The login programs run `secret unlock|change|lock UID` as root, with the passwords on stdin.
#include <stdbool.h>
#include <stdio.h>
#include <termios.h>
#include "keyring.h"
#include "monocypher.h"

#define BLOCKS 16384 // KiB of memory, and rounds: about OWASP's least for Argon2id
#define PASSES 3

static int fail(long e)
{
    fprintf(stderr, "secret: %s\n", e == -EACCES ? "the keyring is locked, or that is not its password" : e == -ENOENT ? "no such secret"
            : e == -ENOSPC ? "too big" : strerror((int)-e));
    return 1;
}

static bool line(const char *prompt, char *buf, size_t size)
{
    struct termios saved, t;
    bool tty = tcgetattr(STDIN_FILENO, &saved) == 0;
    if (tty)
    {
        t = saved;
        t.c_lflag &= ~ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
        fprintf(stderr, "%s", prompt);
    }
    bool ok = fgets(buf, (int)size, stdin) != NULL;
    if (tty)
    {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        fprintf(stderr, "\n");
    }
    if (ok)
        buf[strcspn(buf, "\n")] = '\0';
    return ok;
}

// k->key from the password; the salt and the costs are the keyring's, or new ones
static bool derive(struct keyring_key *k, char *password)
{
    if (k->blocks < 8 || k->blocks > 1 << 20 || k->passes < 1 || k->passes > 100)
        return false;
    void *work = malloc((size_t)k->blocks * 1024);
    if (work == NULL)
        return false;
    crypto_argon2(k->key, sizeof(k->key), work, (crypto_argon2_config){ CRYPTO_ARGON2_ID, k->blocks, k->passes, 1 },
                  (crypto_argon2_inputs){ (uint8_t *)password, k->salt, (uint32_t)strlen(password), sizeof(k->salt) }, crypto_argon2_no_extras);
    free(work);
    crypto_wipe(password, strlen(password));
    return true;
}

static bool fresh(struct keyring_key *k)
{
    k->blocks = BLOCKS;
    k->passes = PASSES;
    return getentropy(k->salt, sizeof(k->salt)) == 0;
}

int main(int argc, char **argv)
{
    static char buf[KEYRING_TOTAL];
    const char *what = argc > 1 ? argv[1] : "", *arg = argc > 2 ? argv[2] : NULL;
    bool unlock = strcmp(what, "unlock") == 0, change = strcmp(what, "change") == 0, lock = strcmp(what, "lock") == 0;
    uint32_t uid = geteuid();
    long n;
    if ((unlock || change || lock) && argc <= 3)
    {
        if (arg != NULL)
            uid = (uint32_t)strtoul(arg, NULL, 10);
        if (lock)
            return (n = keyring_call(KEYRING_LOCK, uid, NULL, 0, NULL, 0)) < 0 ? fail(n) : 0;
        struct keyring_key k[2] = { 0 };
        char password[256];
        n = keyring_call(KEYRING_INFO, uid, NULL, 0, &k[0], sizeof(k[0]));
        if (n == -ENOENT && change)
            return 0; // nothing to change
        if (n < 0 && n != -ENOENT)
            return fail(n);
        if (n == -ENOENT && !fresh(&k[0]))
            return fail(-EIO);
        if (!line("the keyring's password: ", password, sizeof(password)) || !derive(&k[0], password))
            return fail(-EINVAL);
        if (change && (!line("new password: ", password, sizeof(password)) || !fresh(&k[1]) || !derive(&k[1], password)))
            return fail(-EINVAL);
        n = keyring_call(change ? KEYRING_CHANGE : KEYRING_OPEN, uid, k, sizeof(k[0]) * (change ? 2 : 1), NULL, 0);
        crypto_wipe(k, sizeof(k));
        return n < 0 ? fail(n) : 0;
    }
    if (strcmp(what, "list") == 0 && argc == 2)
    {
        if ((n = keyring_call(KEYRING_LIST, uid, NULL, 0, buf, sizeof(buf))) < 0)
            return fail(n);
        for (long i = 0; i < n; i += (long)strlen(buf + i) + 1)
            puts(buf + i);
        return 0;
    }
    bool set = strcmp(what, "set") == 0, get = strcmp(what, "get") == 0;
    if (argc != 3 || (!set && !get && strcmp(what, "delete") != 0))
    {
        fprintf(stderr, "usage: secret set NAME | get NAME | delete NAME | list | lock | unlock | change\n");
        return 2;
    }
    size_t len = strlen(arg) + 1;
    if (len > KEYRING_NAME || len == 1)
        return fail(-ENOSPC);
    if (get)
    {
        if ((n = keyring_call(KEYRING_GET, uid, arg, len, buf, sizeof(buf))) < 0)
            return fail(n);
        fwrite(buf, 1, (size_t)n, stdout);
        if (isatty(STDOUT_FILENO))
            putchar('\n');
        return fflush(stdout) == 0 ? 0 : 1;
    }
    memcpy(buf, arg, len);
    if (set)
    {
        if (isatty(STDIN_FILENO))
        {
            if (!line("secret: ", buf + len, KEYRING_VALUE))
                return 1;
            len += strlen(buf + len);
        }
        else
            len += fread(buf + len, 1, KEYRING_VALUE + 1, stdin);
        if (len - strlen(arg) - 1 > KEYRING_VALUE)
            return fail(-ENOSPC);
    }
    n = keyring_call(set ? KEYRING_SET : KEYRING_DELETE, uid, buf, len, NULL, 0);
    crypto_wipe(buf, sizeof(buf));
    return n < 0 ? fail(n) : 0;
}
