// xattr (M54b): a file's extended attributes, as macOS's command: "xattr FILE..." names them, "-l" shows the values too,
// "-p NAME FILE" prints one, "-w NAME VALUE FILE" sets it, "-d NAME FILE" removes it. A name without a namespace is a user. one.
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>

static char value[65536];

static bool show(const char *file, const char *name)
{
    ssize_t n = getxattr(file, name, value, sizeof(value));
    for (ssize_t i = 0; i < n; i++)
        if (isprint((unsigned char)value[i]) || value[i] == '\n' || (unsigned char)value[i] >= 0x80)
            putchar(value[i]);
        else
            printf("\\x%02x", (unsigned char)value[i]); // never raw: a value may hold a terminal's control codes
    putchar('\n');
    return n >= 0;
}

static bool list(const char *file, bool values, bool many)
{
    static char names[65536];
    ssize_t n = listxattr(file, names, sizeof(names));
    for (char *p = names; n > 0 && p < names + n; p += strlen(p) + 1)
    {
        if (many)
            printf("%s: ", file);
        printf(values ? "%s: " : "%s\n", p);
        if (values && !show(file, p))
            return false;
    }
    return n >= 0;
}

int main(int argc, char **argv)
{
    char op = argc > 2 && argv[1][0] == '-' && argv[1][1] != '\0' && argv[1][2] == '\0' ? argv[1][1] : '\0', name[256];
    int files = op == 'w' ? 4 : op == 'p' || op == 'd' ? 3 : op == 'l' ? 2 : 1, bad = 0;
    if (argc <= files || (argv[1][0] == '-' && strchr("lpwd", op) == NULL) || (op == '\0' && argv[1][0] == '-'))
        return fprintf(stderr, "usage: xattr [-l] FILE... | -p NAME FILE... | -w NAME VALUE FILE... | -d NAME FILE...\n"), 2;
    if (files > 2)
        snprintf(name, sizeof(name), "%s%s", strchr(argv[2], '.') && (strncmp(argv[2], "user.", 5) == 0 || strncmp(argv[2], "trusted.", 8) == 0
                 || strncmp(argv[2], "security.", 9) == 0) ? "" : "user.", argv[2]);
    for (int i = files; i < argc; i++)
        if (!(op == 'w' ? setxattr(argv[i], name, argv[3], strlen(argv[3]), 0) == 0 : op == 'd' ? removexattr(argv[i], name) == 0
              : op == 'p' ? show(argv[i], name) : list(argv[i], op == 'l', argc - files > 1)))
        {
            fprintf(stderr, "xattr: ");
            perror(argv[i]);
            bad = 1;
        }
    return bad;
}
