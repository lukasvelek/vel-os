// The shell: reads a line, runs /bin/<command> with its arguments, waits for it.
#include "libc.h"

#define LINE_MAX 256
#define ARGV_MAX 32 // the kernel's limit (ARGS_MAX)

// Reads one line with echo and backspace; the kernel hands us raw key presses.
static void read_line(char *line, size_t size)
{
    size_t n = 0;

    for (;;)
    {
        char c;
        if (read(&c, 1) != 1)
            continue;

        if (c == '\n')
        {
            write("\n", 1);
            line[n] = '\0';
            return;
        }
        if (c == '\b')
        {
            if (n > 0)
            {
                n--;
                write("\b \b", 3);
            }
            continue;
        }
        if (c == '\t')
            c = ' ';
        if (c >= ' ' && c <= '~' && n < size - 1)
        {
            line[n++] = c;
            write(&c, 1);
        }
    }
}

// Splits line in place at spaces. Returns argc, or -1 if there are too many words.
static int split(char *line, char *argv[])
{
    int argc = 0;

    for (char *p = line; *p; )
    {
        while (*p == ' ')
            *p++ = '\0';
        if (*p == '\0')
            break;
        if (argc == ARGV_MAX)
            return -1;
        argv[argc++] = p;
        while (*p && *p != ' ')
            p++;
    }

    argv[argc] = NULL;
    return argc;
}

int main(void)
{
    char line[LINE_MAX];
    char *argv[ARGV_MAX + 1];
    char path[LINE_MAX + 8];

    printf("VEL OS shell. Programs are in /bin (try ls /bin); exit leaves the shell.\n");

    for (;;)
    {
        printf("$ ");
        read_line(line, sizeof(line));

        int argc = split(line, argv);
        if (argc < 0)
        {
            printf("sh: too many arguments\n");
            continue;
        }
        if (argc == 0)
            continue;
        if (strcmp(argv[0], "exit") == 0)
            return 0;

        // a name without a slash is looked up in /bin
        const char *cmd = argv[0];
        if (strchr(cmd, '/') == NULL)
        {
            size_t len = strlen(cmd);
            memcpy(path, "/bin/", 5);
            memcpy(path + 5, cmd, len + 1);
            cmd = path;
        }

        long pid = spawn(cmd, argv);
        if (pid < 0)
        {
            printf("sh: %s: not found\n", argv[0]);
            continue;
        }

        long code = wait(pid);
        if (code != 0)
            printf("[%s: exit code %ld]\n", argv[0], code);
    }
}
