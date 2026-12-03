// The shell: runs commands and pipelines (a | b | c), with output to a file (> file replaces it,
// >> file appends to it). Commands without a slash are looked up in /bin.
// Each pipeline is a process group in the foreground, so Ctrl-C ends it, not the shell.
//   sh            interactive, reads lines from stdin
//   sh -c LINE    runs LINE and exits with its status
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#define LINE_MAX 256
#define CMDS_MAX 8
#define ARGV_MAX 32 // the kernel's limit (ARGS_MAX)

static int interactive;

// Ctrl-C at the prompt: the handler does nothing, but read() returns with EINTR, so the
// shell drops the line and prints a fresh prompt.
static void on_sigint(int sig)
{
    (void)sig;
}

// Splits s in place at spaces. Returns argc, or -1 if there are too many words.
static int split_words(char *s, char *argv[])
{
    int argc = 0;

    for (char *p = s; *p; )
    {
        while (*p == ' ' || *p == '\t')
            *p++ = '\0';
        if (*p == '\0')
            break;
        if (argc == ARGV_MAX)
            return -1;
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
    }

    argv[argc] = NULL;
    return argc;
}

// Takes "> file" and ">> file" (also written ">file") out of argv; *file gets the last one, or
// NULL. Returns the words left, or -1 if a > has no file.
static int take_redirect(char *argv[], char **file, int *append)
{
    int n = 0;
    *file = NULL;
    for (int i = 0; argv[i] != NULL; i++)
    {
        if (argv[i][0] != '>')
        {
            argv[n++] = argv[i];
            continue;
        }
        *append = argv[i][1] == '>';
        *file = argv[i] + 1 + *append;
        if (**file == '\0' && (*file = argv[++i]) == NULL)
            return -1;
    }
    argv[n] = NULL;
    return n;
}

// in a child: replaces it with the program, or exits 127
static void exec_command(char **argv)
{
    char path[LINE_MAX + 8];
    const char *cmd = argv[0];

    if (strchr(cmd, '/') == NULL)
    {
        size_t len = strlen(cmd);
        memcpy(path, "/bin/", 5);
        memcpy(path + 5, cmd, len + 1);
        cmd = path;
    }

    execv(cmd, argv);
    fprintf(stderr, "sh: %s: not found\n", argv[0]);
    _exit(127);
}

// Runs one line. Returns the wait status of the last command, or -1 if nothing ran.
static int run_line(char *line)
{
    char *cmds[CMDS_MAX];
    char *argvs[CMDS_MAX][ARGV_MAX + 1];
    int n = 0;

    cmds[n++] = line;
    for (char *p = line; *p; p++)
    {
        if (*p != '|')
            continue;
        if (n == CMDS_MAX)
        {
            fprintf(stderr, "sh: too many commands in a pipeline\n");
            return -1;
        }
        *p = '\0';
        cmds[n++] = p + 1;
    }

    char *outs[CMDS_MAX];
    int appends[CMDS_MAX];
    for (int i = 0; i < n; i++)
    {
        int argc = split_words(cmds[i], argvs[i]);
        if (argc == 0 && n == 1)
            return -1; // empty line
        if (argc > 0)
            argc = take_redirect(argvs[i], &outs[i], &appends[i]);
        if (argc <= 0)
        {
            fprintf(stderr, argc < 0 ? "sh: too many arguments, or > without a file\n" : "sh: syntax error\n");
            return -1;
        }
    }

    if (n == 1 && strcmp(argvs[0][0], "exit") == 0)
        exit(0);

    int pids[CMDS_MAX];
    int pgid = 0;
    int in = STDIN_FILENO; // where the next command reads from

    for (int i = 0; i < n; i++)
    {
        int fds[2] = { -1, -1 };
        if (i < n - 1 && pipe(fds) < 0)
        {
            fprintf(stderr, "sh: cannot create a pipe\n");
            n = i; // still wait for the ones already started
            break;
        }

        int pid = fork();
        if (pid == 0)
        {
            if (interactive)
            {
                setpgid(0, pgid); // the first command starts the group
                signal(SIGINT, SIG_DFL);
            }
            if (in != STDIN_FILENO)
            {
                dup2(in, STDIN_FILENO);
                close(in);
            }
            if (fds[1] >= 0)
            {
                dup2(fds[1], STDOUT_FILENO);
                close(fds[1]);
                close(fds[0]);
            }
            if (outs[i] != NULL)
            {
                int fd = open(outs[i], O_WRONLY | O_CREAT | (appends[i] ? O_APPEND : O_TRUNC), 0644);
                if (fd < 0)
                {
                    fprintf(stderr, "sh: %s: cannot open\n", outs[i]);
                    _exit(1);
                }
                dup2(fd, STDOUT_FILENO);
                close(fd);
            }
            exec_command(argvs[i]);
        }

        if (interactive && pid > 0)
        {
            if (pgid == 0)
                pgid = pid;
            setpgid(pid, pgid); // here too: the child may not have run yet
        }
        pids[i] = pid;

        if (in != STDIN_FILENO)
            close(in);
        if (fds[1] >= 0)
        {
            close(fds[1]);
            in = fds[0];
        }
    }

    if (interactive && pgid != 0)
        tcsetpgrp(STDIN_FILENO, pgid);

    int status = -1;
    for (int i = 0; i < n; i++)
    {
        int st;
        if (pids[i] > 0 && waitpid(pids[i], &st, 0) == pids[i] && i == n - 1)
            status = st;
    }

    if (interactive)
        tcsetpgrp(STDIN_FILENO, getpgid(0));
    return status;
}

static void report(int status, const char *cmd)
{
    if (status == -1)
        return;
    if (WIFSIGNALED(status) && WTERMSIG(status) != SIGINT) // Ctrl-C already showed ^C
        printf("[%s: killed by signal %d]\n", cmd, WTERMSIG(status));
    else if (WIFEXITED(status) && WEXITSTATUS(status) != 0 && WEXITSTATUS(status) != 127)
        printf("[%s: exit code %d]\n", cmd, WEXITSTATUS(status));
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "-c") == 0)
    {
        int status = run_line(argv[2]);
        if (status == -1)
            return 0;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }

    interactive = 1;
    struct sigaction sa = { .sa_handler = on_sigint };
    sigaction(SIGINT, &sa, NULL);
    setpgid(0, 0);
    tcsetpgrp(STDIN_FILENO, getpid());

    printf("VEL OS shell. Programs are in /bin (try ls /bin). Ctrl-C stops a program; exit or Ctrl-D leaves.\n");

    for (;;)
    {
        char line[LINE_MAX];
        char first[LINE_MAX];

        printf("$ ");
        fflush(stdout); // no newline, so line buffering wouldn't send it
        long n = read(STDIN_FILENO, line, sizeof(line) - 1);
        if (n == 0)
            return 0; // Ctrl-D
        if (n < 0)
            continue; // Ctrl-C (EINTR): the tty already echoed ^C and a newline
        if (line[n - 1] == '\n')
            n--;
        line[n] = '\0';

        // the first word, for messages (run_line cuts the line up)
        size_t start = 0;
        while (line[start] == ' ')
            start++;
        size_t end = start;
        while (line[end] && line[end] != ' ' && line[end] != '|')
            end++;
        memcpy(first, line + start, end - start);
        first[end - start] = '\0';

        report(run_line(line), first);
    }
}
