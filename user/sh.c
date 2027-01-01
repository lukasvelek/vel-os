// The shell. With dash installed (it is on every image) this only sets up dash, a POSIX shell: ~, ;, &, $VAR, quotes, cd.
// The rest is for a system without it.
// Runs commands and pipelines (a | b | c), with output to a file (> file replaces it,
// >> file appends to it). Commands without a slash are looked up in /bin.
// Each pipeline is a process group in the foreground, so Ctrl-C ends it, not the shell.
// Job control: Ctrl-Z stops the foreground pipeline; jobs lists them, fg [N] and bg [N] go on
// with one in the foreground or the background.
//   sh            interactive, reads lines from stdin
//   sh -c LINE    runs LINE and exits with its status (dash: also sh FILE, and commands from a pipe)
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <velos/settings.h>

#define LINE_MAX 256
#define CMDS_MAX 8
#define ARGV_MAX 32 // the kernel's limit (ARGS_MAX)

static int interactive;

#define JOBS_MAX 8
// a stopped or background pipeline (interactive only); pgid 0: a free slot
struct job {
    int pgid;
    int pids[CMDS_MAX];
    int n;
    int left;     // processes not yet ended
    int last;     // pid of the last command, whose status is the job's
    int status;
    int stopped;
    char cmd[LINE_MAX];
};
static struct job jobs[JOBS_MAX];
static struct job fg_job; // the pipeline in the foreground now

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
        // VEL OS's programs in /bin, the ports' (toybox's cp, grep, wc, ...) in /usr/bin
        snprintf(path, sizeof(path), "/bin/%s", cmd);
        execv(path, argv);
        snprintf(path, sizeof(path), "/usr/bin/%s", cmd);
        cmd = path;
    }

    execv(cmd, argv);
    fprintf(stderr, "sh: %s: not found\n", argv[0]);
    _exit(127);
}

// one wait status for job j
static void job_update(struct job *j, int pid, int st)
{
    if (WIFSTOPPED(st))
        j->stopped = 1;
    else if (WIFCONTINUED(st))
        j->stopped = 0;
    else
    {
        j->left--;
        if (pid == j->last)
            j->status = st;
    }
}

// waits for the foreground job j until it ends or stops; returns its status, or -1 if it stopped
// (then it is kept in jobs[] as job N)
static int wait_foreground(struct job *j)
{
    tcsetpgrp(STDIN_FILENO, j->pgid);
    while (j->left > 0 && !j->stopped)
    {
        int st;
        int pid = waitpid(-j->pgid, &st, WUNTRACED);
        if (pid < 0)
            break;
        job_update(j, pid, st);
    }
    tcsetpgrp(STDIN_FILENO, getpgid(0));
    if (j->left > 0 && j->stopped)
    {
        int n = 0;
        while (n < JOBS_MAX && jobs[n].pgid != 0 && jobs[n].pgid != j->pgid)
            n++;
        if (n == JOBS_MAX)
        {
            fprintf(stderr, "sh: too many jobs; ending this one\n");
            kill(-j->pgid, SIGKILL);
            kill(-j->pgid, SIGCONT);
            return -1;
        }
        jobs[n] = *j;
        printf("\n[%d]+ Stopped  %s\n", n + 1, j->cmd);
        return -1;
    }
    return j->status;
}

// the job a fg/bg argument names ("2" or "%2"; none: the most recent), or NULL
static struct job *find_job(char *arg)
{
    int n = -1;
    if (arg == NULL)
    {
        for (int i = 0; i < JOBS_MAX; i++)
            if (jobs[i].pgid != 0)
                n = i;
    }
    else
        n = atoi(arg[0] == '%' ? arg + 1 : arg) - 1;
    if (n < 0 || n >= JOBS_MAX || jobs[n].pgid == 0)
    {
        fprintf(stderr, "sh: no such job\n");
        return NULL;
    }
    return &jobs[n];
}

// jobs, fg and bg; returns 1 if argv was one of them, with *status set
static int job_builtin(char **argv, int *status)
{
    *status = -1;
    if (strcmp(argv[0], "jobs") == 0)
    {
        for (int i = 0; i < JOBS_MAX; i++)
            if (jobs[i].pgid != 0)
                printf("[%d]  %s  %s\n", i + 1, jobs[i].stopped ? "Stopped" : "Running", jobs[i].cmd);
        return 1;
    }
    int fg = strcmp(argv[0], "fg") == 0;
    if (!fg && strcmp(argv[0], "bg") != 0)
        return 0;
    struct job *j = find_job(argv[1]);
    if (j == NULL)
        return 1;
    j->stopped = 0;
    if (fg)
    {
        struct job f = *j;
        j->pgid = 0; // wait_foreground puts it back if it stops again
        printf("%s\n", f.cmd);
        kill(-f.pgid, SIGCONT);
        fg_job = f;
        *status = wait_foreground(&fg_job);
    }
    else
    {
        printf("[%d] %s &\n", (int)(j - jobs) + 1, j->cmd);
        kill(-j->pgid, SIGCONT);
    }
    return 1;
}

// collects background jobs that ended or stopped, before a prompt
static void reap_jobs(void)
{
    int st, pid;
    while ((pid = waitpid(-1, &st, WNOHANG | WUNTRACED)) > 0)
    {
        for (int i = 0; i < JOBS_MAX; i++)
        {
            struct job *j = &jobs[i];
            int mine = 0;
            for (int k = 0; j->pgid != 0 && k < j->n; k++)
                mine |= j->pids[k] == pid;
            if (!mine)
                continue;
            int was_stopped = j->stopped;
            job_update(j, pid, st);
            if (j->left == 0)
            {
                printf("[%d]  Done  %s\n", i + 1, j->cmd);
                j->pgid = 0;
            }
            else if (j->stopped && !was_stopped)
                printf("[%d]+ Stopped  %s\n", i + 1, j->cmd);
            break;
        }
    }
}

// Runs one line. Returns the wait status of the last command, or -1 if nothing ran.
static int run_line(char *line)
{
    char whole[LINE_MAX];
    strncpy(whole, line, sizeof(whole) - 1);
    whole[sizeof(whole) - 1] = '\0';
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

    int jstatus;
    if (n == 1 && interactive && job_builtin(argvs[0], &jstatus))
        return jstatus;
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
                signal(SIGTSTP, SIG_DFL);
                signal(SIGTTIN, SIG_DFL);
                signal(SIGTTOU, SIG_DFL);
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

    if (!interactive || pgid == 0)
    {
        int status = -1;
        for (int i = 0; i < n; i++)
        {
            int st;
            if (pids[i] > 0 && waitpid(pids[i], &st, 0) == pids[i] && i == n - 1)
                status = st;
        }
        return status;
    }

    fg_job = (struct job){ .pgid = pgid, .n = n, .left = 0, .last = pids[n - 1], .status = -1 };
    for (int i = 0; i < n; i++)
        if (pids[i] > 0)
            fg_job.pids[i] = pids[i], fg_job.left++;
    memcpy(fg_job.cmd, whole, sizeof(whole));
    return wait_foreground(&fg_job);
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

static void greet(void)
{
    printf("VEL OS shell. Programs are in /bin and /usr/bin (try ls /bin). Ctrl-C stops a program, Ctrl-Z pauses it (fg, bg, jobs); exit or Ctrl-D leaves.\n");
    if (access("/usr/lib/vel-boot/boot/kernel", F_OK) == 0) // M61a
        printf("This is the live system: nothing you do here is kept. To install VEL OS: sudo vinstall (the password is: user)\n");
    fflush(stdout); // before an exec
}

int main(int argc, char **argv)
{
    if (access("/bin/dash", X_OK) == 0)
    {
        if (argc == 1 && isatty(STDIN_FILENO))
        {
            greet();
            setenv("PATH", "/bin:/usr/bin", 0); // dash's own puts /usr/bin first, and programs are not told of it
            setenv("PS1", "$PWD $ ", 0);
            if (getenv("TZ") == NULL)
                vel_zone_apply(); // over ssh nobody else did
            setpgid(0, 0); // dash waits until the terminal is its own, and on the serial line nobody gives it that
            tcsetpgrp(STDIN_FILENO, getpid());
        }
        execv("/bin/dash", argv);
    }
    if (argc >= 3 && strcmp(argv[1], "-c") == 0)
    {
        int status = run_line(argv[2]);
        if (status == -1)
            return 0;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }

    interactive = 1;
    struct sigaction sa = { .sa_handler = on_sigint };
    sigaction(SIGINT, &sa, NULL);
    signal(SIGTSTP, SIG_IGN); // Ctrl-Z stops programs, not the shell
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    setpgid(0, 0);
    tcsetpgrp(STDIN_FILENO, getpid());

    greet();
    for (;;)
    {
        char line[LINE_MAX];
        char first[LINE_MAX];

        reap_jobs();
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
