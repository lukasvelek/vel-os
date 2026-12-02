// The regression suite that make test runs (as init, see kernel.c). Prints PASS/FAIL per
// check and exits with the number of failures. Add tests for each new milestone here.
#include "libc.h"

static int failures;

static void check(int ok, const char *what)
{
    printf("test: %s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// fork + exec argv with stdout into out (NUL-terminated); returns the wait status
static int run_capture(char *const argv[], char *out, size_t size)
{
    int fds[2];
    if (pipe(fds) < 0)
        return -1;

    int pid = fork();
    if (pid == 0)
    {
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]);
        close(fds[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(fds[1]);

    size_t len = 0;
    long n;
    while (len < size - 1 && (n = read(fds[0], out + len, size - 1 - len)) > 0)
        len += n;
    out[len] = '\0';
    close(fds[0]);

    int status = -1;
    waitpid(pid, &status, 0);
    return status;
}

static int exited_with(int status, int code)
{
    return WIFEXITED(status) && WEXITSTATUS(status) == code;
}

static int killed_by(int status, int sig)
{
    return WIFSIGNALED(status) && WTERMSIG(status) == sig;
}

static void test_exec(void)
{
    char out[512];
    char *hello[] = { "/bin/hello", "a", "b", NULL };
    int status = run_capture(hello, out, sizeof(out));
    check(exited_with(status, 2), "exec passes argv (hello exits with its argument count)");
    check(strcmp(out, "hello from user mode (/bin/hello a b)\nhello from user mode (/bin/hello a b)\n"
                      "hello from user mode (/bin/hello a b)\n") == 0, "exec'd program writes to a pipe on stdout");

    char *evil[] = { "/bin/evil", NULL };
    status = run_capture(evil, out, sizeof(out));
    check(strncmp(out, "evil: system calls refused", 26) == 0, "syscalls refuse kernel pointers (EFAULT)");
    check(killed_by(status, SIGSEGV), "reading kernel memory kills with SIGSEGV");

    char *none[] = { "x", NULL };
    check(execv("/nope", none) == -1 && errno == ENOENT, "execve of a missing file: ENOENT");
    check(execv("/etc/motd", none) == -1 && errno == ENOEXEC, "execve of a text file: ENOEXEC");
    check(execv("/bin", none) == -1 && errno == ENOEXEC, "execve of a directory: ENOEXEC");
}

static int shared_global = 1;

static void test_fork(void)
{
    int local = 1;
    int parent_pid = getpid();
    int pid = fork();

    if (pid == 0)
    {
        shared_global = 2; // copy-on-write: the parent must not see these
        local = 2;
        _exit(shared_global == 2 && local == 2 && getpid() != parent_pid ? 0 : 1);
    }

    int status = -1;
    check(pid > 0 && waitpid(pid, &status, 0) == pid, "fork + waitpid");
    check(exited_with(status, 0), "child sees its own writes and its own pid");
    check(shared_global == 1 && local == 1, "parent's memory unchanged by child's writes");
    shared_global = 3; // now the only user of the page: written in place
    check(shared_global == 3, "parent writes after the child is gone");

    // many children, collected in any order
    int sum = 0, ok = 1;
    for (int i = 0; i < 50; i++)
    {
        pid = fork();
        if (pid == 0)
            _exit(i);
        if (pid < 0)
            ok = 0;
    }
    for (int i = 0; i < 50; i++)
    {
        if (wait(&status) <= 0 || !WIFEXITED(status))
            ok = 0;
        sum += WEXITSTATUS(status);
    }
    check(ok && sum == 49 * 50 / 2, "50 children exit and are collected with their codes");
    check(wait(&status) == -1 && errno == ECHILD, "wait without children: ECHILD");
}

static char pipe_buf[64] = "orig";

static void test_pipes(void)
{
    int fds[2];
    check(pipe(fds) == 0, "pipe");

    int pid = fork();
    if (pid == 0)
    {
        close(fds[0]);
        write(fds[1], "ping", 4);
        sleep_ms(100); // keep pipe_buf's page shared while the parent's read() writes it
        _exit(strcmp(pipe_buf, "orig") == 0 ? 0 : 1);
    }
    close(fds[1]);

    long n = read(fds[0], pipe_buf, sizeof(pipe_buf) - 1);
    pipe_buf[n > 0 ? n : 0] = '\0';
    check(n == 4 && strcmp(pipe_buf, "ping") == 0, "read gets what the child wrote");

    int status = -1;
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "kernel write into a shared copy-on-write page copies it");
    check(read(fds[0], pipe_buf, 1) == 0, "read returns 0 (EOF) once all writers are gone");
    close(fds[0]);

    // writing with no reader left: SIGPIPE
    pipe(fds);
    pid = fork();
    if (pid == 0)
    {
        close(fds[0]);
        for (;;)
            write(fds[1], "x", 1); // fills the pipe, then waits until the parent closes it
    }
    close(fds[0]);
    close(fds[1]);
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGPIPE), "writing to a pipe without readers: SIGPIPE");
}

static void test_files(void)
{
    char buf[128];
    struct sys_stat st;

    int fd = open("/etc/motd", O_RDONLY);
    check(fd >= 0, "open a file");
    long n = read(fd, buf, sizeof(buf));
    check(n > 7 && strncmp(buf, "Welcome", 7) == 0, "read it");
    check(read(fd, buf, sizeof(buf)) == 0, "read at the end returns 0");
    check(fstat(fd, &st) == 0 && st.type == SYS_STAT_FILE && (long)st.size == n, "fstat a file");
    check(write(fd, "x", 1) == -1 && errno == EBADF, "write to a read-only file: EBADF");

    check(dup2(fd, 10) == 10 && close(fd) == 0 && fstat(10, &st) == 0, "dup2 keeps the file open");
    check(close(10) == 0 && close(10) == -1 && errno == EBADF, "close twice: EBADF");
    check(dup2(99, 3) == -1 && errno == EBADF, "dup2 of a bad fd: EBADF");

    check(open("/nope", O_RDONLY) == -1 && errno == ENOENT, "open a missing file: ENOENT");
    check(open("/etc/motd", 1) == -1 && errno == EROFS, "open for writing: EROFS");

    fd = open("/bin", O_RDONLY);
    struct sys_dirent d;
    int found = 0;
    while (readdir(fd, &d) == 1)
        found |= strcmp(d.name, "sh") == 0 && d.type == SYS_STAT_FILE;
    check(found, "readdir lists /bin/sh");
    check(read(fd, buf, 1) == -1 && errno == EISDIR, "read a directory: EISDIR");
    close(fd);
}

// a child that blocks reading a pipe nobody writes to; *ready tells when it's set up
static int start_blocked_child(int ignore_sigint, int new_group, int *unblock_fd)
{
    int ready[2], block[2];
    pipe(ready);
    pipe(block);

    int pid = fork();
    if (pid == 0)
    {
        if (ignore_sigint)
            signal(SIGINT, SIG_IGN);
        if (new_group)
            setpgid(0, 0);
        write(ready[1], "r", 1);
        char c = 0;
        long n = read(block[0], &c, 1); // the signal must interrupt this, or not if ignored
        _exit(n == 1 && c == 'g' ? 0 : 1);
    }

    char c;
    read(ready[0], &c, 1);
    close(ready[0]);
    close(ready[1]);
    close(block[0]);
    *unblock_fd = block[1];
    return pid;
}

static void test_signals(void)
{
    int status, unblock;

    int pid = start_blocked_child(0, 0, &unblock);
    check(kill(pid, SIGKILL) == 0 && waitpid(pid, &status, 0) == pid && killed_by(status, SIGKILL),
          "SIGKILL ends a process blocked in read");
    close(unblock);

    pid = start_blocked_child(0, 0, &unblock);
    kill(pid, SIGINT);
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGINT), "SIGINT's default action ends the process");
    close(unblock);

    pid = start_blocked_child(1, 0, &unblock);
    kill(pid, SIGINT);
    sleep_ms(50); // give an ignored signal the chance to do something wrong
    check(waitpid(pid, &status, WNOHANG) == 0, "an ignored SIGINT doesn't end it (WNOHANG: still running)");
    write(unblock, "g", 1);
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "nor interrupt its read");
    close(unblock);

    pid = start_blocked_child(0, 1, &unblock);
    check(getpgid(pid) == pid, "setpgid(0, 0) makes a new process group");
    check(kill(-pid, SIGINT) == 0 && waitpid(pid, &status, 0) == pid && killed_by(status, SIGINT),
          "kill(-pgid) signals the group");
    close(unblock);

    check(kill(99999, SIGINT) == -1 && errno == ESRCH, "kill of a missing process: ESRCH");
    check(signal(SIGKILL, SIG_IGN) == -1 && errno == EINVAL, "SIGKILL can't be ignored");

    pid = fork();
    if (pid == 0)
    {
        sleep_ms(60000);
        _exit(0);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGKILL), "a signal cuts a sleep short");
}

static void test_shell(void)
{
    char out[256];

    char *pipeline[] = { "/bin/sh", "-c", "echo one two three | wc", NULL };
    int status = run_capture(pipeline, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "1 3 14\n") == 0, "sh -c 'echo one two three | wc'");

    char *three[] = { "/bin/sh", "-c", "cat /etc/motd | cat | wc", NULL };
    status = run_capture(three, out, sizeof(out));
    check(exited_with(status, 0) && strncmp(out, "1 ", 2) == 0, "three-stage pipeline");

    char *missing[] = { "/bin/sh", "-c", "nope", NULL };
    status = run_capture(missing, out, sizeof(out));
    check(exited_with(status, 127), "sh: unknown command exits 127");
}

int main(void)
{
    test_exec();
    test_fork();
    test_pipes();
    test_files();
    test_signals();
    test_shell();

    printf("test: %d failure(s)\n", failures);
    return failures;
}
