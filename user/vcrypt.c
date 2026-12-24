// vcrypt (M36g): encrypted partitions. Root only. The passphrases are asked for; from a pipe they are read as lines.
#include <termios.h>
#include "gpt.h"
#include "vcrypt.h"

static bool ask(const char *prompt, char out[VCRYPT_PASS_MAX + 2])
{
    struct termios saved, t;
    bool tty = tcgetattr(0, &saved) == 0;
    if (tty)
    {
        t = saved;
        t.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSANOW, &t);
        printf("%s: ", prompt);
        fflush(stdout);
    }
    bool ok = fgets(out, VCRYPT_PASS_MAX + 2, stdin) != NULL;
    if (tty)
    {
        tcsetattr(0, TCSANOW, &saved);
        printf("\n");
    }
    size_t n = ok ? strcspn(out, "\n") : 0;
    if (n > VCRYPT_PASS_MAX)
        fprintf(stderr, "vcrypt: a passphrase has at most %d bytes\n", VCRYPT_PASS_MAX);
    out[n > VCRYPT_PASS_MAX ? 0 : n] = '\0';
    return out[0] != '\0';
}

static bool ask_new(char out[VCRYPT_PASS_MAX + 2])
{
    char again[VCRYPT_PASS_MAX + 2];
    bool ok = ask("New passphrase", out) && ask("The new passphrase again", again);
    if (ok && strcmp(out, again) != 0)
    {
        fprintf(stderr, "vcrypt: they differ\n");
        ok = false;
    }
    crypto_wipe(again, sizeof(again));
    return ok;
}

int main(int argc, char **argv)
{
    char pass[VCRYPT_PASS_MAX + 2] = "", new[VCRYPT_PASS_MAX + 2] = "";
    const char *cmd = argc > 1 ? argv[1] : "", *dev = argc > 2 ? argv[2] : "";
    bool ok = false;
    errno = 0;
    setvbuf(stdin, NULL, _IONBF, 0); // no passphrase stays in stdio's buffer
    if (strcmp(cmd, "format") == 0 && argc == 4 && strcmp(argv[3], "--yes") == 0)
    {
        if (gpt_mounted(dev))
            errno = EBUSY;
        else if (!ask_new(new))
            return 1;
        else
            ok = vcrypt_format(dev, new);
    }
    else if (strcmp(cmd, "open") == 0 && argc == 3)
    {
        if (!ask("Passphrase", pass))
            return 1;
        ok = vcrypt_unlock(dev, pass);
        if (ok)
            printf("%sc\n", dev);
    }
    else if (strcmp(cmd, "close") == 0 && argc == 3)
        ok = vcrypt_lock(dev);
    else if (strcmp(cmd, "passwd") == 0 && argc == 3)
    {
        if (!ask("Passphrase now", pass) || !ask_new(new))
            return 1;
        ok = vcrypt_passwd(dev, pass, new);
    }
    else if (strcmp(cmd, "check") == 0 && argc == 3)
        return vcrypt_is(dev) ? 0 : 1;
    else
    {
        fprintf(stderr, "usage: vcrypt format PARTITION --yes   encrypts it; everything on it is lost\n"
                        "       vcrypt open PARTITION           its plain text becomes PARTITIONc, to mkfs or mount\n"
                        "       vcrypt close PARTITION          after unmounting it\n"
                        "       vcrypt passwd PARTITION         changes the passphrase, also of the disk in use\n"
                        "       vcrypt check PARTITION          exit status 0: it is encrypted\n");
        return 2;
    }
    crypto_wipe(pass, sizeof(pass)), crypto_wipe(new, sizeof(new));
    if (!ok)
        fprintf(stderr, "vcrypt: %s: %s\n", dev, errno == EACCES ? "wrong passphrase" : errno == EINVAL ? "not an encrypted partition"
                                                : errno == EBUSY ? "in use" : strerror(errno));
    return !ok;
}
