// The regression suite that make test runs (as init, see kernel.c). Prints PASS/FAIL per
// check and exits with the number of failures. Add tests for each new milestone here.
#define _GNU_SOURCE // pipe2, dup3
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/inotify.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <sys/reboot.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <ucontext.h>
#include <shadow.h>
#include <grp.h>
#include "crypt.h"
#include <velos/settings.h>
#include "regs.h"
#include <velos/theme.h>
#include <locale.h>
#include <wchar.h>
#include "layout.h"
#include <pwd.h>
#include "raw_syscall.h"
#include "png.h"
#include "session.h"
#include "seat.h"
#include "vui/files.h"
static int sh(const char *command);
#include "sound.h"
#include "notify.h"
#include "trash.h"
#include "wm.h"
#include "efiboot.h"
#include <velos/vui.h>

static int failures;
static int capture_uid = -1; // >= 0: run_capture's program runs as this user (and group)
static bool capture_nnp; // run_capture: the child sets no_new_privs before execv (M38a)
static const char *capture_input; // non-NULL: run_capture's program reads this on stdin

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
        int in[2];
        if (capture_input != NULL) // short: fits the pipe before anyone reads it
        {
            if (pipe(in) < 0 || write(in[1], capture_input, strlen(capture_input)) < 0)
                _exit(125);
            dup2(in[0], STDIN_FILENO);
            close(in[0]);
            close(in[1]);
        }
        if (capture_uid >= 0 && (setgid(capture_uid) < 0 || setuid(capture_uid) < 0))
            _exit(126);
        if (capture_nnp && RAW0(SYS_NO_NEW_PRIVS) < 0)
            _exit(126);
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

// runs fn in a child and returns its wait status
static int in_child(int (*fn)(void))
{
    int pid = fork();
    if (pid == 0)
        _exit(fn());
    int status = -1;
    waitpid(pid, &status, 0);
    return status;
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
    check(execv("/etc/motd", none) == -1 && errno == EACCES, "execve of a file without x permission: EACCES");
    check(execv("/bin", none) == -1 && errno == ENOEXEC, "execve of a directory: ENOEXEC");

    // the environment reaches the new program (this program, in its --getenv mode)
    char *env[] = { "GREETING=hi", NULL };
    char *printenv[] = { "/bin/test", "--getenv", "GREETING", NULL };
    int fds[2];
    pipe(fds);
    int pid = fork();
    if (pid == 0)
    {
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]);
        close(fds[1]);
        execve(printenv[0], printenv, env);
        _exit(127);
    }
    close(fds[1]);
    long n = read(fds[0], out, sizeof(out) - 1);
    out[n > 0 ? n : 0] = '\0';
    close(fds[0]);
    waitpid(pid, &status, 0);
    check(strcmp(out, "hi\n") == 0, "execve passes the environment");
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
        _exit(shared_global == 2 && local == 2 && getpid() != parent_pid && getppid() == parent_pid ? 0 : 1);
    }

    int status = -1;
    check(pid > 0 && waitpid(pid, &status, 0) == pid, "fork + waitpid");
    check(exited_with(status, 0), "child sees its own writes, its own pid and its parent");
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
    char *args[] = { "x", "word", "-ab", "-o", "-k 1", "-cv", "end", NULL }, got[64] = "";
    optind = 0;
    for (int c; (c = getopt(7, args, "abo:c:")) != -1; )
        snprintf(got + strlen(got), sizeof(got) - strlen(got), "%c%s,", c, c == 'o' || c == 'c' ? optarg : "");
    check(strcmp(got, "a,b,o-k 1,cv,") == 0 && strcmp(args[optind], "word") == 0, "getopt: grouped options, and an argument that starts with -");
    double d1, d2, d3, d4;
    float f1, f2;
    long double ld;
    check(sscanf("-12.5 0x1.8p3 2.5e2 1.25e-1 nan -inf 7.75", "%lf %lf %lf %lf %f %f %Lf", &d1, &d2, &d3, &d4, &f1, &f2, &ld) == 7 && d1 == -12.5
          && d2 == 12 && d3 == 250 && d4 == 0.125 && f1 != f1 && f2 < -3e38f && ld == 7.75L, "scanf reads numbers with a fraction");
    int in[2];
    if (pipe(in) == 0 && write(in[1], "abc", 3) == 3)
    {
        FILE *f = fdopen(in[0], "r");
        int a = getc(f);
        fflush(NULL);
        check(a == 'a' && getc(f) == 'b' && getc(f) == 'c', "fflush(NULL) keeps what was read from a pipe and not used yet");
        fclose(f);
        close(in[1]);
    }
    int fds[2];
    check(pipe(fds) == 0, "pipe");
    check((fcntl(fds[0], F_GETFL) & O_ACCMODE) == O_RDONLY && (fcntl(fds[1], F_GETFL) & O_ACCMODE) == O_WRONLY, "a pipe's ends say which they are");

    int pid = fork();
    if (pid == 0)
    {
        close(fds[0]);
        write(fds[1], "ping", 4);
        usleep(100000); // keep pipe_buf's page shared while the parent's read() writes it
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
    struct stat st;

    int fd = open("/etc/motd", O_RDONLY);
    check(fd >= 0, "open a file");
    long n = read(fd, buf, sizeof(buf));
    check(n > 7 && strncmp(buf, "Welcome", 7) == 0, "read it");
    check(read(fd, buf, sizeof(buf)) == 0, "read at the end returns 0");
    check(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == n, "fstat a file");
    check(lseek(fd, 1, SEEK_SET) == 1 && read(fd, buf, 6) == 6 && strncmp(buf, "elcome", 6) == 0, "lseek");
    check(lseek(fd, -1, SEEK_SET) == -1 && errno == EINVAL, "lseek before the start: EINVAL");
    check(write(fd, "x", 1) == -1 && errno == EBADF, "write to a read-only file: EBADF");

    check(dup2(fd, 10) == 10 && close(fd) == 0 && fstat(10, &st) == 0, "dup2 keeps the file open");
    check(close(10) == 0 && close(10) == -1 && errno == EBADF, "close twice: EBADF");
    check(dup2(99, 3) == -1 && errno == EBADF, "dup2 of a bad fd: EBADF");

    check(open("/nope", O_RDONLY) == -1 && errno == ENOENT, "open a missing file: ENOENT");
    check(open("/etc", O_WRONLY) == -1 && errno == EISDIR, "open a directory for writing: EISDIR");
    check(stat("/bin", &st) == 0 && S_ISDIR(st.st_mode), "stat a directory");
    check(isatty(STDOUT_FILENO) && !isatty(fd), "isatty");

    // stdio on top of it all
    FILE *f = fopen("/etc/motd", "r");
    check(f != NULL && fgets(buf, sizeof(buf), f) != NULL && strncmp(buf, "Welcome", 7) == 0, "fopen + fgets");
    if (f != NULL)
        fclose(f);

    DIR *dir = opendir("/bin");
    int found = 0;
    struct dirent *d;
    while (dir != NULL && (d = readdir(dir)) != NULL)
        found |= strcmp(d->d_name, "sh") == 0 && d->d_type == DT_REG;
    check(found, "readdir lists /bin/sh");
    if (dir != NULL)
        closedir(dir);

    fd = open("/bin", O_RDONLY);
    check(read(fd, buf, 1) == -1 && errno == EISDIR, "read a directory: EISDIR");
    close(fd);
}

// ---- the disk: ext2 on /, FAT32 on /boot ----

// path's whole content into buf (NUL-terminated); its length, or -1
static long read_file(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    long len = 0, n;
    while (len < (long)size - 1 && (n = read(fd, buf + len, size - 1 - len)) > 0)
        len += n;
    close(fd);
    buf[len] = '\0';
    return len;
}

static long mem_available(void) // kB
{
    char text[512];
    const char *at = read_file("/proc/meminfo", text, sizeof(text)) > 0 ? strstr(text, "MemAvailable:") : NULL;
    return at ? atol(at + 13) : 0;
}

// what the kernel keeps of a program goes when its parent has its status
static void fork_leaves_nothing(void)
{
    long before = 0;
    for (int i = 0; i < 2200; i++)
    {
        if (i == 200) // the first ones may grow the kernel's heap
            before = mem_available();
        int pid = fork();
        if (pid == 0)
            _exit(0);
        waitpid(pid, NULL, 0);
    }
    long kept = before - mem_available();
    check(kept < 400, "2000 processes that ended leave no memory behind"); // 576 bytes each would be 1100 kB
    if (kept >= 400)
        printf("test: %ld kB\n", kept);
}

static int write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    long n = write(fd, text, strlen(text));
    close(fd);
    return n == (long)strlen(text) ? 0 : -1;
}

static int dir_has(const char *dir_path, const char *name)
{
    DIR *dir = opendir(dir_path);
    struct dirent *d;
    int found = 0;
    while (dir != NULL && (d = readdir(dir)) != NULL)
        found |= strcmp(d->d_name, name) == 0;
    if (dir != NULL)
        closedir(dir);
    return found;
}

static char big[300 * 1024];
static char big_back[sizeof(big)];

// four processes append records to path at once: is every one there, whole? The file is as before afterwards
static bool appends_whole(const char *path)
{
    enum { WRITERS = 4, RECORDS = 100 };
    struct stat st, after;
    if (stat(path, &st) != 0)
        return false;
    for (int w = 0; w < WRITERS; w++)
        if (fork() == 0)
        {
            int fd = open(path, O_WRONLY | O_APPEND);
            char record[8];
            for (int i = 0; i < RECORDS; i++)
            {
                snprintf(record, sizeof(record), "%c%05d\n", 'a' + w, i);
                if (write(fd, record, 7) != 7)
                    _exit(1);
            }
            _exit(0);
        }
    bool ok = true;
    int status, next[WRITERS] = { 0 };
    for (int w = 0; w < WRITERS; w++)
        ok &= wait(&status) > 0 && status == 0;
    ok &= stat(path, &after) == 0 && after.st_size == st.st_size + WRITERS * RECORDS * 7;
    int fd = open(path, O_RDWR), n = 0;
    lseek(fd, st.st_size, SEEK_SET);
    for (char record[8] = ""; read(fd, record, 7) == 7; n++)
    {
        int w = record[0] - 'a';
        ok &= w >= 0 && w < WRITERS && atoi(record + 1) == next[w]++; // each writer's in its order
    }
    ok &= ftruncate(fd, st.st_size) == 0;
    close(fd);
    return ok && n == WRITERS * RECORDS;
}

// files and directories on dir ("/tmp" on ext2, "/boot" on FAT32)
static void test_fs_ops(const char *dir, const char *fs)
{
    char path[128], path2[128], what[128], buf[256];
    struct stat st;

    snprintf(path, sizeof(path), "%s/velos-test", dir);
    unlink(path); // left over from a run that crashed
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    snprintf(what, sizeof(what), "%s: create, write and read back", fs);
    check(fd >= 0 && write(fd, "hello", 5) == 5 && lseek(fd, 0, SEEK_SET) == 0
          && read(fd, buf, sizeof(buf)) == 5 && memcmp(buf, "hello", 5) == 0
          && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 5, what);
    close(fd);

    // what rm -rf does: read a directory while removing what it lists; nothing may be skipped
    snprintf(path2, sizeof(path2), "%s/velos-rd", dir);
    mkdir(path2, 0755);
    for (int i = 0; i < 20; i++)
    {
        snprintf(buf, sizeof(buf), "%s/f%d", path2, i);
        close(creat(buf, 0644));
    }
    DIR *rd = opendir(path2);
    for (struct dirent *d; rd != NULL && (d = readdir(rd)) != NULL;)
        if (d->d_name[0] != '.')
        {
            snprintf(buf, sizeof(buf), "%s/%s", path2, d->d_name);
            unlink(buf);
        }
    if (rd != NULL)
        closedir(rd);
    snprintf(what, sizeof(what), "%s: removing entries while reading the directory skips none", fs);
    check(rmdir(path2) == 0, what);

    snprintf(what, sizeof(what), "%s: O_CREAT | O_EXCL on an existing file: EEXIST", fs);
    check(open(path, O_WRONLY | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST, what);

    fd = open(path, O_WRONLY | O_APPEND);
    snprintf(what, sizeof(what), "%s: O_APPEND writes at the end", fs);
    check(fd >= 0 && lseek(fd, 0, SEEK_SET) == 0 && write(fd, " world", 6) == 6
          && read_file(path, buf, sizeof(buf)) == 11 && strcmp(buf, "hello world") == 0, what);
    snprintf(what, sizeof(what), "%s: read on a write-only fd: EBADF", fs);
    check(read(fd, buf, 1) == -1 && errno == EBADF, what);
    close(fd);
    snprintf(what, sizeof(what), "%s: four processes appending at once lose nothing", fs);
    check(appends_whole(path), what);

    fd = open(path, O_RDWR);
    snprintf(what, sizeof(what), "%s: ftruncate grows with zeros and shrinks", fs);
    memset(buf, 'x', sizeof(buf));
    check(fd >= 0 && ftruncate(fd, 5000) == 0 && fstat(fd, &st) == 0 && st.st_size == 5000
          && lseek(fd, 4990, SEEK_SET) == 4990 && read(fd, buf, 20) == 10 && buf[0] == 0 && buf[9] == 0
          && ftruncate(fd, 3) == 0 && read_file(path, buf, sizeof(buf)) == 3 && strcmp(buf, "hel") == 0, what);
    snprintf(what, sizeof(what), "%s: writing past the end leaves zeros in the gap", fs);
    check(lseek(fd, 10000, SEEK_SET) == 10000 && write(fd, "!", 1) == 1 && fstat(fd, &st) == 0
          && st.st_size == 10001 && lseek(fd, 3, SEEK_SET) == 3 && read(fd, buf, 100) == 100
          && buf[0] == 0 && buf[99] == 0, what);
    snprintf(what, sizeof(what), "%s: what is written after shrinking is there after a sync", fs);
    check(ftruncate(fd, 3) == 0 && lseek(fd, 3, SEEK_SET) == 3 && write(fd, "p me", 4) == 4 && fsync(fd) == 0
          && read_file(path, buf, sizeof(buf)) == 7 && strcmp(buf, "help me") == 0, what);
    close(fd);

    fd = open(path, O_WRONLY | O_TRUNC);
    snprintf(what, sizeof(what), "%s: O_TRUNC empties it", fs);
    check(fd >= 0 && fstat(fd, &st) == 0 && st.st_size == 0, what);
    close(fd);

    // 300 KiB: past ext2's 12 direct blocks and across many FAT clusters
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char)(i * 7 + i / 4096);
    fd = open(path, O_RDWR | O_TRUNC);
    long n = fd >= 0 ? write(fd, big, sizeof(big)) : -1;
    memset(big_back, 0, sizeof(big_back));
    long back = fd >= 0 && lseek(fd, 0, SEEK_SET) == 0 ? read(fd, big_back, sizeof(big_back)) : -1;
    snprintf(what, sizeof(what), "%s: a 300 KiB file reads back the same", fs);
    check(n == (long)sizeof(big) && back == n && memcmp(big, big_back, sizeof(big)) == 0, what);
    close(fd);

    // removing a file that is still open: it stays readable until closed
    fd = open(path, O_RDONLY);
    snprintf(what, sizeof(what), "%s: an unlinked file stays readable while open", fs);
    check(fd >= 0 && unlink(path) == 0 && stat(path, &st) == -1 && errno == ENOENT
          && read(fd, big_back, 4096) == 4096 && memcmp(big, big_back, 4096) == 0, what);
    close(fd);
    snprintf(what, sizeof(what), "%s: unlink of a missing file: ENOENT", fs);
    check(unlink(path) == -1 && errno == ENOENT, what);

    // directories
    snprintf(path, sizeof(path), "%s/velos-dir", dir);
    snprintf(path2, sizeof(path2), "%s/velos-dir/inner file", dir);
    snprintf(what, sizeof(what), "%s: mkdir, a file in it, readdir lists both", fs);
    check(mkdir(path, 0755) == 0 && stat(path, &st) == 0 && S_ISDIR(st.st_mode) && write_file(path2, "x") == 0
          && dir_has(dir, "velos-dir") && dir_has(path, "inner file"), what);
    snprintf(what, sizeof(what), "%s: mkdir of an existing name: EEXIST", fs);
    check(mkdir(path, 0755) == -1 && errno == EEXIST, what);
    snprintf(what, sizeof(what), "%s: rmdir of a non-empty directory: ENOTEMPTY", fs);
    check(rmdir(path) == -1 && errno == ENOTEMPTY, what);
    snprintf(what, sizeof(what), "%s: unlink of a directory: EISDIR; rmdir of a file: ENOTDIR", fs);
    check(unlink(path) == -1 && errno == EISDIR && rmdir(path2) == -1 && errno == ENOTDIR, what);
    snprintf(what, sizeof(what), "%s: rmdir once it is empty", fs);
    check(unlink(path2) == 0 && rmdir(path) == 0 && stat(path, &st) == -1 && errno == ENOENT
          && !dir_has(dir, "velos-dir"), what);
    snprintf(what, sizeof(what), "%s: creating in a missing directory: ENOENT", fs);
    check(open(path2, O_WRONLY | O_CREAT, 0644) == -1 && errno == ENOENT
          && mkdir(path2, 0755) == -1 && errno == ENOENT, what);

    // renames
    {
        char other[128];
        snprintf(path, sizeof(path), "%s/velos-old name", dir);
        snprintf(path2, sizeof(path2), "%s/velos-new name", dir);
        snprintf(other, sizeof(other), "%s/velos-ren", dir);
        snprintf(what, sizeof(what), "%s: rename gives a file a new name", fs);
        check(write_file(path, "new") == 0 && rename(path, path2) == 0 && access(path, F_OK) == -1
              && read_file(path2, buf, sizeof(buf)) == 3 && strcmp(buf, "new") == 0, what);
        write_file(path, "newer!");
        int was = open(path2, O_RDONLY), is = open(path, O_RDWR);
        snprintf(what, sizeof(what), "%s: rename over a file replaces it; who had either open keeps it", fs);
        check(rename(path, path2) == 0 && access(path, F_OK) == -1 && read_file(path2, buf, sizeof(buf)) == 6 && strcmp(buf, "newer!") == 0
              && read(was, buf, 9) == 3 && memcmp(buf, "new", 3) == 0 && lseek(is, 0, SEEK_END) == 6 && write(is, "!", 1) == 1
              && read_file(path2, buf, sizeof(buf)) == 7 && strcmp(buf, "newer!!") == 0, what);
        close(was);
        close(is);
        snprintf(buf, sizeof(buf), "%s/sub", other);
        mkdir(other, 0755);
        mkdir(path, 0755);
        snprintf(what, sizeof(what), "%s: rename moves a directory, not over a full one or a file", fs);
        bool moved = rename(path, buf) == 0 && stat(buf, &st) == 0 && S_ISDIR(st.st_mode) && access(path, F_OK) == -1;
        mkdir(path, 0755);
        check(moved && rename(path, other) == -1 && errno == ENOTEMPTY && rename(path, path2) == -1 && errno == ENOTDIR
              && rename(path2, path) == -1 && errno == EISDIR && rename(path, buf) == 0 && rmdir(buf) == 0 && rmdir(other) == 0 && unlink(path2) == 0, what);
    }

    // enough entries that the directory needs more than one block (ext2) or cluster (FAT)
    snprintf(path, sizeof(path), "%s/velos-many", dir);
    mkdir(path, 0755);
    int made = 0, listed = 0, removed = 0;
    for (int i = 0; i < 120; i++)
    {
        snprintf(path2, sizeof(path2), "%s/a file with a rather long name number %d", path, i);
        made += write_file(path2, "") == 0;
    }
    DIR *d = opendir(path);
    while (d != NULL && readdir(d) != NULL)
        listed++;
    if (d != NULL)
        closedir(d);
    for (int i = 0; i < 120; i++)
    {
        snprintf(path2, sizeof(path2), "%s/a file with a rather long name number %d", path, i);
        removed += unlink(path2) == 0;
    }
    snprintf(what, sizeof(what), "%s: a directory of 120 files grows, lists them all and empties", fs);
    check(made == 120 && listed == 120 && removed == 120 && rmdir(path) == 0, what);
}

static void test_disk(void)
{
    char buf[512];
    struct stat st;

    check(dir_has("/", "bin") && dir_has("/", "boot") && dir_has("/", "tmp") && dir_has("/", "lost+found"),
          "/ is the ext2 root on disk");
    check(dir_has("/boot", "EFI") && read_file("/boot/boot/limine/limine.conf", buf, sizeof(buf)) > 0
          && strstr(buf, "protocol: limine") != NULL, "/boot is the ESP: Limine's config reads back");
    check(stat("/boot/BOOT/LIMINE/Limine.CONF", &st) == 0 && S_ISREG(st.st_mode), "FAT32 names ignore case");
    check(rmdir("/boot") == -1 && errno == EBUSY && rmdir("/dev") == -1 && errno == EBUSY,
          "mount points can't be removed: EBUSY");

    test_fs_ops("/root", "ext2"); // /tmp is in memory since M45c
    test_fs_ops("/tmp", "tmpfs");
    test_fs_ops("/boot", "FAT32");

    char out[64];
    char *redirect[] = { "/bin/sh", "-c", "echo hi > /tmp/velos-sh", NULL };
    char *append[] = { "/bin/sh", "-c", "echo there >>/tmp/velos-sh", NULL };
    int ok = exited_with(run_capture(redirect, out, sizeof(out)), 0)
        && exited_with(run_capture(append, out, sizeof(out)), 0);
    check(ok && read_file("/tmp/velos-sh", buf, sizeof(buf)) > 0 && strcmp(buf, "hi\nthere\n") == 0,
          "sh: > and >> write to files");
    unlink("/tmp/velos-sh");

    // left on the disk on purpose: make test reads them on Linux (tools/check-disk.sh)
    check(write_file("/root/from-velos.txt", "written by VEL OS\n") == 0
          && write_file("/boot/A long file name from VEL OS.txt", "written by VEL OS\n") == 0
          && dir_has("/boot", "A long file name from VEL OS.txt"), "files for Linux to read");
}

// ---- users and permissions (M20) ----

// a copy of src at dst; 0 or -1
static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY), out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    char buf[4096];
    long n = -1;
    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n)
        {
            n = -1;
            break;
        }
    close(in);
    close(out);
    return n == 0 ? 0 : -1;
}

// runs as uid 1000 in a child of root; returns how many of its checks failed
static int as_user(void)
{
    int before = failures;
    struct stat st;

    check(setgid(1000) == 0 && setuid(1000) == 0 && getuid() == 1000 && geteuid() == 1000
          && getgid() == 1000 && getegid() == 1000, "user: setgid + setuid drop root");
    check(setuid(0) == -1 && errno == EPERM, "user: root can't be had back");
    check(open("/tmp/secret", O_RDONLY) == -1 && errno == EACCES, "user: can't read root's 0600 file");
    check(open("/etc/shadow", O_RDONLY) == -1 && errno == EACCES, "user: can't read /etc/shadow");
    check(open("/tmp/private/f", O_RDONLY) == -1, "user: can't open a file in root's 0700 directory");
    check(open("/bin/new", O_WRONLY | O_CREAT, 0644) == -1 && errno == EACCES, "user: can't create files in /bin");
    check(open("/dev/input", O_RDONLY) == -1 && errno == EACCES, "user: can't read root's keyboard and mouse");
    check(open("/dev/dsp", O_WRONLY) == -1 && errno == EACCES, "user: can't play on root's sound card");
    // M46a: no kernel address for a normal user: the kernel log is root's, and /proc shows none
    check(open("/dev/kmsg", O_RDONLY) == -1 && errno == EACCES, "user: can't read the kernel log");
    {
        const char *files[] = { "/proc/self/status", "/proc/meminfo", "/proc/cmdline" };
        int clean = 1;
        for (int i = 0; i < 3; i++)
        {
            char text[2048] = "";
            int fd = open(files[i], O_RDONLY);
            if (fd >= 0)
            {
                long n = read(fd, text, sizeof(text) - 1);
                text[n > 0 ? n : 0] = 0;
                close(fd);
            }
            if (fd < 0 || strstr(text, "ffff") != NULL)
            {
                printf("test: %s: %s\n", files[i], fd < 0 ? strerror(errno) : text);
                clean = 0;
            }
        }
        check(clean, "user: /proc shows no kernel address");
    }
    check(unlink("/tmp/secret") == -1 && errno == EPERM, "user: can't remove root's file from sticky /tmp");
    check(chmod("/tmp/secret", 0666) == -1 && errno == EPERM, "user: can't chmod root's file");
    check(chown("/tmp/secret", 1000, 1000) == -1 && errno == EPERM, "user: can't chown");
    check(kill(getppid(), SIGKILL) == -1 && errno == EPERM, "user: can't kill a root process");
    check(reboot(RB_POWER_OFF) == -1 && errno == EPERM, "user: can't power off");
    check(socket(AF_INET, SOCK_RAW, IPPROTO_ICMP) == -1 && errno == EPERM, "user: can't open a raw socket");

    uint64_t sets[2] = { 1ull << 5, 0x5a5a5a5a5a5a5a5a }; // a set of one word, as Swift's Foundation passes
    struct timeval none = { 0, 0 };
    char tname[16] = "";
    select(6, NULL, (fd_set *)sets, NULL, &none);
    check(sets[1] == 0x5a5a5a5a5a5a5a5a, "select: leaves what follows a short set alone");
    check(pthread_setname_np(pthread_self(), "tester") == 0 && pthread_getname_np(pthread_self(), tname, sizeof(tname)) == 0
          && strcmp(tname, "tester") == 0, "a thread's name");
    struct timespec res;
    char temp[] = "/tmp/mk-XXXXXX";
    check(clock_getres(CLOCK_MONOTONIC, &res) == 0 && res.tv_sec == 0 && res.tv_nsec == 1 && mktemp(temp)[0] == '/'
          && strcmp(temp, "/tmp/mk-XXXXXX") != 0 && access(temp, F_OK) < 0, "clock_getres, mktemp");
    int own = open("/tmp/chown-own", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    check(fchown(own, getuid(), getgid()) == 0 && fchown(own, (uid_t)-1, 0) == -1 && errno == EPERM && fchown(own, 0, (gid_t)-1) == -1
          && errno == EPERM, "user: may chown their own file to themself, not to another");
    close(own);
    unlink("/tmp/chown-own");
    int fd = open("/tmp/mine", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    check(fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == 1000 && st.st_gid == 1000 && (st.st_mode & 07777) == 0600,
          "user: a new file is the user's, with the mode asked for");
    close(fd);
    check(chmod("/tmp/mine", 0644) == 0 && stat("/tmp/mine", &st) == 0 && (st.st_mode & 07777) == 0644,
          "user: may chmod their own file");
    check(unlink("/tmp/mine") == 0, "user: may remove their own file from /tmp");
    return failures - before;
}

static void test_users(void)
{
    struct stat st;
    char out[512];

    check(getuid() == 0 && geteuid() == 0, "the test suite runs as root");
    check(stat("/tmp", &st) == 0 && (st.st_mode & 07777) == 01777 && st.st_uid == 0, "/tmp is root's, 1777");
    check(stat("/etc/shadow", &st) == 0 && (st.st_mode & 07777) == 0600 && st.st_uid == 0, "/etc/shadow is root's, 0600");
    check(stat("/home/user", &st) == 0 && st.st_uid == 1000 && st.st_gid == 1000, "/home/user is user's");

    check(umask(077) == 022 && umask(022) == 077, "umask starts at 022");
    int fd = open("/tmp/umask", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    check(fd >= 0 && fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0644 && st.st_uid == 0, "open applies the umask");
    close(fd);
    unlink("/tmp/umask");

    check(write_file("/tmp/secret", "s") == 0 && chmod("/tmp/secret", 0600) == 0 && stat("/tmp/secret", &st) == 0
          && (st.st_mode & 07777) == 0600, "chmod 0600");
    check(mkdir("/tmp/private", 0700) == 0 && write_file("/tmp/private/f", "x") == 0, "mkdir 0700");
    check(exited_with(in_child(as_user), 0), "an unprivileged user is kept out (the user: checks)");

    // a setuid program runs as its owner; the same program without the bit, as its caller
    char *suid[] = { "/tmp/suid-id", NULL }, *plain[] = { "/bin/id", NULL };
    check(copy_file("/bin/id", "/tmp/suid-id") == 0 && chmod("/tmp/suid-id", 04755) == 0, "a setuid root copy of /bin/id");
    capture_uid = 1000;
    int status = run_capture(suid, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "uid=1000 euid=0 gid=1000 egid=1000\n") == 0, "setuid: runs as root");
    status = run_capture(plain, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "uid=1000 euid=1000 gid=1000 egid=1000\n") == 0, "and plain /bin/id as the user");

    // sudo: a wheel member with their password gets root; a wrong password or a non-member doesn't
    char *sudo_id[] = { "/bin/sudo", "id", NULL };
    check(stat("/bin/sudo", &st) == 0 && (st.st_mode & 07777) == 04755 && st.st_uid == 0, "/bin/sudo is setuid root");
    capture_input = "user\n";
    status = run_capture(sudo_id, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "uid=0 euid=0 gid=0 egid=0\n") == 0, "sudo: user's password gives root");
    capture_input = "wrong\n"; // M46b: not asked again within five minutes in the same session
    status = run_capture(sudo_id, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "uid=0 euid=0 gid=0 egid=0\n") == 0, "sudo: the password holds for five minutes");
    char *sudo_k[] = { "/bin/sudo", "-k", NULL };
    run_capture(sudo_k, out, sizeof(out));
    status = run_capture(sudo_id, out, sizeof(out));
    check(exited_with(status, 1) && out[0] == '\0', "sudo: after sudo -k a wrong password doesn't");
    capture_uid = 1001; // in no group
    capture_input = "user\n";
    status = run_capture(sudo_id, out, sizeof(out));
    check(exited_with(status, 1) && out[0] == '\0', "sudo: nor does a user outside wheel");
    capture_input = NULL;
    capture_uid = -1;

    // M46b: after five wrong passwords the next try waits, the right password too; every try is in the auth log
    unlink("/var/lib/auth/user");
    char *login[] = { "/bin/login", NULL };
    capture_input = "user\nwrong\nuser\nwrong\nuser\nwrong\nuser\nwrong\nuser\nwrong\nuser\nuser\n";
    status = run_capture(login, out, sizeof(out));
    capture_input = NULL;
    char log[8192] = "";
    read_file("/var/log/auth.log", log, sizeof(log));
    check(exited_with(status, 1) && strstr(out, "Too many wrong passwords: try again in ") != NULL,
          "login: five wrong passwords make the next try wait, the right one too");
    check(strstr(log, "login: user: wrong password") != NULL && strstr(log, "login: user: refused: too many wrong passwords") != NULL
          && strstr(log, "sudo: user: accepted") != NULL && stat("/var/log/auth.log", &st) == 0 && (st.st_mode & 0777) == 0600,
          "the auth log (root's, 0600) has every try, login's and sudo's");
    unlink("/var/lib/auth/user");
    check(stat("/etc/sudoers", &st) == 0 && (st.st_mode & 07777) == 0440 && st.st_uid == 0, "/etc/sudoers is root's, 0440");

    check(chown("/tmp/suid-id", 1000, 1000) == 0 && stat("/tmp/suid-id", &st) == 0 && st.st_uid == 1000
          && (st.st_mode & 07777) == 0755, "chown clears setuid");

    unlink("/tmp/suid-id");
    unlink("/tmp/secret");
    unlink("/tmp/private/f");
    rmdir("/tmp/private");
}

static void test_devices(void)
{
    char buf[64];
    struct stat st;

    int fd = open("/dev/null", O_RDWR);
    check(fd >= 0 && write(fd, "abc", 3) == 3 && read(fd, buf, sizeof(buf)) == 0, "/dev/null swallows and is empty");
    check(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && !isatty(fd), "/dev/null is a character device, not a tty");
    close(fd);

    memset(buf, 'x', sizeof(buf));
    fd = open("/dev/zero", O_RDONLY);
    check(fd >= 0 && read(fd, buf, sizeof(buf)) == sizeof(buf) && buf[0] == 0 && buf[sizeof(buf) - 1] == 0,
          "/dev/zero reads zeros");
    close(fd);

    fd = open("/dev/tty", O_WRONLY);
    check(fd >= 0 && isatty(fd), "/dev/tty is the console");
    close(fd);

    // the top-left pixel: read it, write it back, read it again
    fd = open("/dev/fb0", O_RDWR);
    char pixel[4], again[4];
    check(fd >= 0 && stat("/dev/fb0", &st) == 0 && st.st_size > 0 && read(fd, pixel, 4) == 4
          && lseek(fd, 0, SEEK_SET) == 0 && write(fd, pixel, 4) == 4
          && lseek(fd, 0, SEEK_SET) == 0 && read(fd, again, 4) == 4 && memcmp(pixel, again, 4) == 0, "/dev/fb0 reads and writes pixels");
    check(lseek(fd, 0, SEEK_END) == st.st_size && write(fd, pixel, 4) == -1 && errno == ENOSPC,
          "/dev/fb0: writing past the end is ENOSPC");
    close(fd);

    DIR *dir = opendir("/dev");
    int count = 0, disks = 0;
    struct dirent *d;
    while (dir != NULL && (d = readdir(dir)) != NULL)
    {
        count += d->d_type == DT_CHR;
        disks += d->d_type == DT_BLK;
    }
    check(count == 17 && disks > 0, "readdir /dev lists 17 devices, and the disks as block devices"); // and the pts directory (M37f: kmsg; M52b: kvm; M40a: gpu; M58a: fuse)
    check(open("/dev/gpu", O_RDWR) == -1 && errno == ENODEV, "/dev/gpu without a 3D device is ENODEV"); // with one: make test-gpu
    if (dir)
        closedir(dir);
    dir = NULL;
    { // M39a: a UTF-8 locale, wide characters, and the layouts' dead keys and Compose
        wchar_t wc = 0;
        mbstate_t ms = { 0 };
        bool utf8 = setlocale(LC_CTYPE, "C.UTF-8") != NULL && mbrtowc(&wc, "\xc4\x8d", 2, &ms) == 2 && wc == 0x10D
                    && wcwidth(0x65E5) == 2 && wcwidth('a') == 1 && wcwidth(0x301) == 0;
        int cz = layout_find("cz");
        struct layout_keys keys = { 0 };
        char out1[24], out2[24], typed[64] = "";
        strcat(typed, layout_feed(&keys, 13, layout_text(cz, 13, 0, 0, 0), out1)); // ´
        strcat(typed, layout_feed(&keys, 30, layout_text(cz, 30, 0, 0, 0), out1)); // a
        strcat(typed, layout_feed(&keys, 13, layout_text(cz, 13, 1, 0, 0), out1)); // ˇ (Shift)
        strcat(typed, layout_feed(&keys, 46, layout_text(cz, 46, 0, 0, 0), out2)); // c
        strcat(typed, layout_feed(&keys, LAYOUT_COMPOSE_KEY, "", out1));
        strcat(typed, layout_feed(&keys, 31, "s", out1));
        strcat(typed, layout_feed(&keys, 31, "s", out2));
        check(utf8 && strcmp(typed, "áčß") == 0 && layout_find("de") >= 0 && layout_find("fr") >= 0 && layout_find("pl") >= 0
              && layout_find("sk") >= 0 && strcmp(layout_text(layout_find("ru"), 16, 0, 0, 0), "й") == 0,
              "UTF-8 locale and wcwidth; Czech ´ and ˇ type á and č, Compose s s types ß; de, fr, pl, sk and ru layouts");
    }
    { // M37f: what GNU tar's extract needs: utimensat, futimens, fchmod and fchown on a descriptor
        write_file("/tmp/times", "t\n");
        struct timespec ts[2] = { { .tv_sec = 1000000000 }, { .tv_sec = 1234567890 } };
        int tfd = open("/tmp/times", O_RDWR);
        struct stat tst;
        bool set = utimensat(AT_FDCWD, "/tmp/times", ts, 0) == 0 && stat("/tmp/times", &tst) == 0 && tst.st_mtime == 1234567890;
        struct timespec omit[2] = { { .tv_nsec = UTIME_OMIT }, { .tv_nsec = UTIME_NOW } };
        bool fd_set = tfd >= 0 && futimens(tfd, omit) == 0 && fstat(tfd, &tst) == 0 && tst.st_mtime > 1234567890
                      && fchmod(tfd, 0640) == 0 && fchown(tfd, 1000, 1000) == 0 && fstat(tfd, &tst) == 0
                      && (tst.st_mode & 07777) == 0640 && tst.st_uid == 1000;
        if (tfd >= 0)
            close(tfd);
        unlink("/tmp/times");
        check(set && fd_set, "utimensat, futimens, fchmod and fchown on a descriptor");
    }
    unsigned char r1[16] = { 0 }, r2[16] = { 0 };
    int rfd = open("/dev/urandom", O_RDONLY);
    check(rfd >= 0 && read(rfd, r1, 16) == 16 && read(rfd, r2, 16) == 16 && memcmp(r1, r2, 16) != 0,
          "/dev/urandom gives different bytes each time");
    if (rfd >= 0)
        close(rfd);
    if (dir != NULL)
        closedir(dir);

    // nobody types or moves the test machine's mouse, so nothing is queued; reads are whole events
    fd = open("/dev/input", O_RDONLY);
    check(fd >= 0 && read(fd, buf, sizeof(buf)) == 0 && read(fd, buf, 2) == 0, "/dev/input is empty and doesn't block");
    close(fd);

    struct { uint32_t width, height, pitch, bpp; } fb;
    fd = open("/dev/fbinfo", O_RDONLY);
    check(fd >= 0 && read(fd, &fb, sizeof(fb)) == sizeof(fb) && fb.bpp == 32 && fb.height > 0
        && fb.pitch >= fb.width * 4 && read(fd, &fb, sizeof(fb)) == 0, "/dev/fbinfo describes the framebuffer once");
    close(fd);
}

// ---- M23: graphics ----

#define WM_TEST_COLOUR 0x123456

// pixels of colour (0x00RRGGBB) on the screen
static long count_near_on_screen(uint32_t colour, int off) // each of a pixel's three parts is at most off away
{
    struct { uint32_t width, height, pitch, bpp; } fb;
    static uint32_t row[4096];
    int info = open("/dev/fbinfo", O_RDONLY), screen = open("/dev/fb0", O_RDONLY);
    long found = 0;
    if (info >= 0 && screen >= 0 && read(info, &fb, sizeof(fb)) == sizeof(fb) && fb.width <= 4096)
        for (uint32_t y = 0; y < fb.height; y++)
        {
            if (lseek(screen, (off_t)y * fb.pitch, SEEK_SET) < 0 || read(screen, row, fb.width * 4) != (long)fb.width * 4)
                break;
            for (uint32_t x = 0; x < fb.width; x++)
                found += abs((int)(row[x] >> 16 & 255) - (int)(colour >> 16)) <= off && abs((int)(row[x] >> 8 & 255) - (int)(colour >> 8 & 255)) <= off
                         && abs((int)(row[x] & 255) - (int)(colour & 255)) <= off;
        }
    close(info);
    close(screen);
    return found;
}

static long count_on_screen(uint32_t colour) { return count_near_on_screen(colour, 0); }

// a 32x24 window's pixels, less those its round corners blend (radius 8: 18 of each; a window's upper ones are its bar's)
#define ALL_BUT_CORNERS(corners) (32 * 24 - 20 * (corners)) // (a popup loses more: 25 of each at radius 10)

// test --wm-client N, run by wm: a 32x24 window of colour WM_TEST_COLOUR + N, which must show up: whole when it is alone
// (N = 0), else at least the part that a window 24 px right of it and lower, and its shadow (14 px), leave. Waits, to be
// beside the others
static int wm_client(int n)
{
    size_t size;
    uint32_t *pixels = wm_pixels(&size);
    if (pixels == NULL || size < 32 * 24 * 4)
        return printf("wm-client: no window buffer\n"), 1;
    for (int i = 0; i < 32 * 24; i++)
        pixels[i] = WM_TEST_COLOUR + n;
    struct wm_event e;
    // opening the window made it the top one, which wm says (WM_FOCUS) before it acks; reading does not block
    // (a window opened beside this one may take the focus away again: another WM_FOCUS may follow)
    if (wm_present(32, 24) < 0 || wm_event(&e) != 1 || e.type != WM_FOCUS || e.a != 1)
        return printf("wm-client: present or events failed\n"), 1;
    memset(pixels, 0, 32 * 24 * 4); // wm took a copy: what we draw now isn't shown until the next present
    usleep(300000); // wm draws it
    long found = count_on_screen(WM_TEST_COLOUR + n);
    usleep(200000); // still there while the others look
    int least = n == 0 ? ALL_BUT_CORNERS(2) : 8 * 24 - 20;
    printf(found >= least ? "wm-client: ok\n" : "wm-client: %ld pixels, expected %d\n", found, least);
    return found < least;
}

// the next WM_RESIZE (other events are skipped), waiting up to 2 s; 1 and *e, or 0
static int wait_resize(struct wm_event *e)
{
    for (int tries = 0; tries < 20; tries++)
    {
        while (wm_event(e))
            if (e->type == WM_RESIZE)
                return 1;
        struct pollfd pf = { .fd = WM_FD_EVENTS, .events = POLLIN };
        poll(&pf, 1, 100);
    }
    return 0;
}

// test --wm-max, run by wm (M28b): a window that asks to be maximized is told the screen's size
// below the bar, and told its own size again when it asks to go back
static int wm_max_client(void)
{
    struct { uint32_t width, height, pitch, bpp; } screen;
    int info = open("/dev/fbinfo", O_RDONLY);
    size_t size;
    uint32_t *pixels = wm_pixels(&size);
    if (info < 0 || read(info, &screen, sizeof(screen)) != sizeof(screen) || pixels == NULL || size < 32 * 24 * 4)
        return printf("wm-max: no window buffer\n"), 1;
    memset(pixels, 0x40, 32 * 24 * 4);
    struct wm_event e;
    if (wm_present(32, 24) < 0 || wm_maximize(1) < 0 || !wait_resize(&e) || e.a != (int)screen.width || e.b <= 24
        || e.b >= (int)screen.height)
        return printf("wm-max: no resize to the screen's size\n"), 1;
    if (wm_maximize(0) < 0 || !wait_resize(&e) || e.a != 32 || e.b != 24)
        return printf("wm-max: not back to 32x24\n"), 1;
    // M37c: with a 40 px dock (6 px above the bottom, windows 6 px above it) a maximized window ends above it; with the
    // dock hiding itself it fills the screen below its 31 px bar
    struct wm_window dock;
    size_t dsize;
    uint32_t *dp = wm_open_window(&dock) == 0 ? wm_window_pixels(&dock, &dsize) : NULL;
    if (dp == NULL || wm_window_send(&dock, WM_REQ_DOCK, 0, NULL) < 0 || wm_window_present_rows(&dock, 200, 40, 0, 0) < 0)
        return printf("wm-max: no dock\n"), 1;
    usleep(100000);
    if (wm_maximize(1) < 0 || !wait_resize(&e) || e.b != (int)screen.height - 31 - 52)
        return printf("wm-max: with a dock the height is %d, expected %d\n", e.b, (int)screen.height - 31 - 52), 1;
    wm_maximize(0);
    wait_resize(&e);
    wm_window_send(&dock, WM_REQ_DOCK, 1, NULL);
    usleep(100000);
    if (wm_maximize(1) < 0 || !wait_resize(&e) || e.b != (int)screen.height - 31)
        return printf("wm-max: with the dock hidden the height is %d\n", e.b), 1;
    wm_close_window(&dock);
    printf("wm-max: ok\n");
    return 0;
}

// test --wm-two, run by wm (M28c): a program opens a second window (wm_open_window, descriptors over
// AF_UNIX) and both show on the screen
static int wm_two_client(void)
{
    size_t size1, size2;
    struct wm_window second;
    uint32_t *p1 = wm_pixels(&size1);
    if (p1 == NULL || wm_open_window(&second) < 0)
        return printf("wm-two: no second window\n"), 1;
    uint32_t *p2 = wm_window_pixels(&second, &size2);
    if (p2 == NULL || size1 < 32 * 24 * 4 || size2 < 32 * 24 * 4)
        return printf("wm-two: no buffers\n"), 1;
    for (int i = 0; i < 32 * 24; i++)
    {
        p1[i] = WM_TEST_COLOUR + 10;
        p2[i] = WM_TEST_COLOUR + 11;
    }
    if (wm_present(32, 24) < 0 || wm_window_present_rows(&second, 32, 24, 0, 0) < 0)
        return printf("wm-two: present failed\n"), 1;
    usleep(300000);
    long a = count_on_screen(WM_TEST_COLOUR + 10), b = count_on_screen(WM_TEST_COLOUR + 11);
    wm_close_window(&second); // wm sees the end and drops the window
    bool ok = a >= 8 * 24 - 20 && a < 24 * 24 && b >= ALL_BUT_CORNERS(2); // the second covers 9 columns of the first, its shadow 14
    printf(ok ? "wm-two: ok\n" : "wm-two: %ld and %ld pixels\n", a, b);
    return !ok;
}

static bool dnd_wait(const struct wm_window *w, int type, int ms, struct wm_event *out);

// the id of the window that opens next, -1 if none does; and whether window id goes away
static int opened_window(const struct wm_window *me)
{
    struct wm_event e;
    for (int i = 0; i < 50; i++)
        if (dnd_wait(me, WM_WINDOW, 200, &e) && e.b != 0)
            return e.a;
    return -1;
}

static bool window_goes(const struct wm_window *me, int id)
{
    struct wm_event e;
    for (int i = 0; i < 25; i++)
        if (dnd_wait(me, WM_WINDOW, 200, &e) && e.a == id && e.b == 0)
            return true;
    return false;
}

// test --wm-kill, run by wm (M37b): as the panel, it force quits (WM_REQ_KILL) a program wm started (--wm-victim) and one
// that opened its window itself, as a program started in the terminal does. Its own second window must not end it
static int wm_kill_client(void)
{
    struct wm_window me = { WM_FD_PIXELS, WM_FD_EVENTS, WM_FD_REQUESTS, WM_FD_ACKS }, own;
    size_t size;
    uint32_t *px = wm_pixels(&size);
    if (px == NULL || wm_panel() < 0)
        return printf("wm-kill: no window\n"), 1;
    memset(px, 0, 64 * 20 * 4);
    wm_present(64, 20);
    wm_spawn("/bin/test --wm-victim");
    int id = opened_window(&me);
    wm_kill((uint32_t)id);
    if (id < 0 || !window_goes(&me, id))
        return printf("wm-kill: window %d of a program wm started is still open\n", id), 1;
    int pid = fork(), status = 0;
    if (pid == 0)
    {
        if (wm_open_window(&own) == 0)
            wm_window_present_rows(&own, 32, 24, 0, 0);
        sleep(30); // until force quit
        _exit(0);
    }
    id = opened_window(&me);
    wm_kill((uint32_t)id);
    bool gone = id >= 0 && window_goes(&me, id);
    if (!gone)
        kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    if (!gone || !WIFSIGNALED(status))
        return printf("wm-kill: window %d a program opened itself is still open\n", id), 1;
    if (wm_open_window(&own) < 0 || wm_window_present_rows(&own, 32, 24, 0, 0) < 0 || (id = opened_window(&me)) < 0)
        return printf("wm-kill: no window of its own\n"), 1;
    wm_kill((uint32_t)id);
    usleep(300000);
    printf("wm-kill: ok\n"); // still here
    return 0;
}

// test --wm-menu, run by wm: as the panel, it picks a menu item of a window that was opened with wm_open_window (as
// a program started in the terminal does) and logs out: that window is told both, and wm ends when it is gone
static int wm_menu_client(void)
{
    struct wm_window me = { WM_FD_PIXELS, WM_FD_EVENTS, WM_FD_REQUESTS, WM_FD_ACKS }, second;
    size_t size, size2;
    uint32_t *px = wm_pixels(&size);
    if (px == NULL || wm_panel() < 0 || wm_present(64, 20) < 0 || wm_open_window(&second) < 0)
        return printf("wm-menu: no windows\n"), 1;
    uint32_t *px2 = wm_window_pixels(&second, &size2);
    struct wm_request item = { .type = WM_REQ_MENU, .y0 = 1, .text = "File\tOpen" };
    if (px2 == NULL || write(second.requests, &item, sizeof(item)) != sizeof(item) || wm_window_present_rows(&second, 32, 24, 0, 0) < 0)
        return printf("wm-menu: no second window\n"), 1;
    struct wm_event e;
    int id = -1;
    for (int i = 0; i < 25 && id < 0; i++)
        if (dnd_wait(&me, WM_MENU, 200, &e) && e.a == 0)
            id = e.b;
    if (id < 0)
        return printf("wm-menu: the panel never got the menu\n"), 1;
    wm_menu_pick((uint32_t)id, 0);
    bool picked = dnd_wait(&second, WM_MENU, 3000, &e) && e.a == 0 && e.c == 1;
    wm_send(WM_REQ_CLOSE, (uint32_t)id, NULL);
    picked = picked && dnd_wait(&second, WM_CLOSE, 3000, &e) && e.a == 0; // one window: not a log out
    wm_quit(0);
    bool asked = dnd_wait(&second, WM_CLOSE, 3000, &e) && e.a == 1;
    printf(picked && asked ? "wm-menu: ok\n" : "wm-menu: picked %d asked to close %d\n", picked, asked);
    fflush(stdout);
    wm_close_window(&second);
    sleep(10); // wm ends now, and this with it
    return 1;
}

// test --wm-browser, run by wm (M34a): as the panel, it starts NetSurf on a page and looks at the screen: the style sheet's
// background, and a box that only the page's script writes
static int wm_browser_client(void)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    char page[512];
    snprintf(page, sizeof(page), "<!DOCTYPE html><html><head><title>vel page</title><style>body { background: #%06x }"
             " #box { width: 32px; height: 32px; background: #%06x }</style></head><body>"
             "<script>document.write('<div id=\"box\"></div>');</script></body></html>\n", WM_TEST_COLOUR + 20, WM_TEST_COLOUR + 21);
    if (px == NULL || write_file("/tmp/page.html", page) != 0)
        return printf("wm-browser: no window or page\n"), 1;
    memset(px, 0, 64 * 16 * 4);
    wm_panel();
    wm_present(64, 16);
    wm_spawn("/usr/bin/netsurf-fb /tmp/page.html");
    struct wm_window me = { WM_FD_PIXELS, WM_FD_EVENTS, WM_FD_REQUESTS, WM_FD_ACKS };
    struct wm_event e;
    int id = -1;
    bool titled = false;
    long back = 0, box = 0;
    for (int i = 0; i < 100 && !(titled && box == 32 * 32); i++)
    {
        if (dnd_wait(&me, WM_WINDOW, 300, &e) && e.b != 0)
        {
            id = e.a;
            titled |= strcmp(e.text, "vel page") == 0;
        }
        if (titled)
        {
            box = count_on_screen(WM_TEST_COLOUR + 21);
            back = count_on_screen(WM_TEST_COLOUR + 20); // after the box: it is there when the box is
        }
    }
    if (id >= 0)
        wm_kill(id);
    unlink("/tmp/page.html");
    bool ok = titled && back > 100000 && box == 32 * 32;
    if (ok)
        printf("wm-browser: ok\n");
    else
        printf("wm-browser: window %d, titled %d, background %ld, box %ld\n", id, titled, back, box);
    return !ok;
}

// test --wm-zone, run by wm with New York's zone in the settings: it has that zone, Prague's once the settings say so, and so
// does a program that wm starts after that (test --wm-zone-child). A window is told a log out from its close box
static int zone_hour(void)
{
    time_t noon = 1719835200; // 1 July 2024 12:00 UTC
    struct tm tm;
    return localtime_r(&noon, &tm) ? tm.tm_hour : -1;
}

static void vui_send(vui_window *win, int type, int a, int b, int c);
static int closes, log_outs;
static void zone_closed(vui_window *w, void *ctx) { (void)w, (void)ctx; closes++, log_outs += vui_logging_out(); }

static int wm_zone_client(void)
{
    struct wm_window me = { WM_FD_PIXELS, WM_FD_EVENTS, WM_FD_REQUESTS, WM_FD_ACKS };
    struct wm_event e;
    char given[64], out[16] = "";
    snprintf(given, sizeof(given), "%s", getenv("TZ") ? getenv("TZ") : ""); // before libvui sets it
    vui_window *win = vui_window_new("zone", 64, 32);
    if (win == NULL || vui_update(win) < 0)
        return printf("wm-zone: no window\n"), 1;
    int before = zone_hour();
    vel_setting_set("timezone", "CET-1CEST,M3.5.0,M10.5.0/3");
    wm_reload();
    if (dnd_wait(&me, WM_RELOAD, 3000, &e))
        vui_handle_event(win, &e);
    int after = zone_hour();
    unlink("/tmp/zone-child");
    wm_spawn("/bin/test --wm-zone-child");
    for (int i = 0; i < 50 && read_file("/tmp/zone-child", out, sizeof(out)) <= 0; i++)
        usleep(100000);
    unlink("/tmp/zone-child");
    vui_on_close(win, zone_closed, NULL);
    vui_send(win, WM_CLOSE, 1, 0, 0);
    bool told = closes == 1 && log_outs == 1;
    vui_send(win, WM_CLOSE, 0, 0, 0);
    told = told && closes == 2 && log_outs == 1;
    bool ok = strncmp(given, "EST5EDT", 7) == 0 && before == 8 && after == 14 && atoi(out) == 14 && told;
    printf(ok ? "wm-zone: ok\n" : "wm-zone: TZ '%s', %d and then %d o'clock, '%s' in a new program, closes %d, log outs %d\n", given, before, after, out, closes, log_outs);
    return !ok;
}

// test --wm-spawn, run by wm: as the panel, it starts a program with a path that is long and has spaces and a backslash
// (WM_REQ_SPAWN_PART, wm_quote), which it must get as it is; then a folder, which opens in Files
#define SPAWN_DIR "/tmp/wm spawn"
#define SPAWN_FILE SPAWN_DIR "/a name with  two spaces, a back\\slash and more letters than one request of sixty-four holds.txt"
static int wm_spawn_client(void)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    if (px == NULL || wm_panel() < 0)
        return printf("wm-spawn: no window\n"), 1;
    memset(px, 0, 64 * 20 * 4);
    wm_present(64, 20);
    mkdir(SPAWN_DIR, 0755);
    char word[2 * sizeof(SPAWN_FILE)], cmd[sizeof(word) + 32];
    snprintf(cmd, sizeof(cmd), "/bin/test --wm-touch %s", wm_quote(word, sizeof(word), SPAWN_FILE));
    wm_spawn(cmd);
    bool made = false;
    for (int i = 0; i < 50 && !made; i++, usleep(100000))
        made = access(SPAWN_FILE, F_OK) == 0;
    vui_open_file(SPAWN_DIR);
    struct wm_window me = { WM_FD_PIXELS, WM_FD_EVENTS, WM_FD_REQUESTS, WM_FD_ACKS };
    struct wm_event e;
    int id = -1;
    char app[24] = "";
    for (int i = 0; i < 50 && id < 0; i++)
        if (dnd_wait(&me, WM_APP, 200, &e) && strcmp(e.text, "test") != 0)
            id = e.a, snprintf(app, sizeof(app), "%s", e.text);
    if (id >= 0)
        wm_kill(id);
    unlink(SPAWN_FILE);
    rmdir(SPAWN_DIR);
    bool ok = made && strcmp(app, "files") == 0;
    printf(ok ? "wm-spawn: ok\n" : "wm-spawn: file made %d, the folder opened in '%s'\n", made, app);
    return !ok;
}

static int wm_victim_client(void)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    if (px != NULL)
    {
        memset(px, 0, 32 * 24 * 4);
        wm_present(32, 24);
    }
    sleep(30); // until force quit
    return 0;
}

// test --wm-child, run by wm: a program it starts, as a shell in a terminal does, has a window of its own and not this one's
static int wm_child(bool child)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    if (px == NULL)
        return printf("wm-child: no window\n"), 1;
    px[0] = child ? 0x00123456 : 0x00654321;
    wm_present(64, 16);
    if (child)
        return 0;
    char *argv[] = { "/bin/test", "--wm-child2", NULL };
    char out[128];
    int status = run_capture(argv, out, sizeof(out));
    bool own = px[0] == 0x00654321;
    printf(exited_with(status, 0) && own ? "wm-child: ok\n" : "wm-child: status %x, %s\n%s", status, own ? "its own window" : "it drew into this one", out);
    return !own;
}

// test --qt-panel, run by wm with qttest --selftest (M41): this is the panel. The Qt window's menus arrive here
// (WM_MENU); picking Edit > Copy puts its line on libvui's clipboard file, then Edit > Paste takes back what this
// wrote there, and qttest prints it
static int qt_panel_client(void)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    if (px == NULL)
        return printf("qt-panel: no window\n"), 1;
    wm_panel();
    for (int i = 0; i < 64 * 16; i++)
        px[i] = 0;
    wm_present(64, 16);
    int copy = -1, paste = -1, window = -1;
    char clip[64] = "", path[64];
    snprintf(path, sizeof(path), "/tmp/clipboard-%d", (int)getuid());
    struct pollfd p = { .fd = WM_FD_EVENTS, .events = POLLIN };
    int step = 0;
    for (int round = 0; round < 60 && step < 3; round++) // up to 18 s
    {
        struct wm_event e;
        if (poll(&p, 1, 300) > 0)
            while (wm_event(&e))
                if (e.type == WM_MENU && e.c == 0 && e.a >= 0)
                {
                    e.text[sizeof(e.text) - 1] = 0;
                    if (strcmp(e.text, "Edit\tCopy") == 0)
                        copy = e.a, window = e.b;
                    if (strcmp(e.text, "Edit\tPaste") == 0)
                        paste = e.a;
                }
        if (step == 0 && copy >= 0 && paste >= 0)
        {
            struct wm_request r = { .type = WM_REQ_MENU_PICK, .width = (uint32_t)window, .height = (uint32_t)copy };
            write(WM_FD_REQUESTS, &r, sizeof(r));
            step = 1;
        }
        else if (step == 1 && read_file(path, clip, sizeof(clip)) > 0 && strcmp(clip, "from qt") == 0)
        {
            for (int t = 0; t < 50 && count_on_screen(0x1C1F24) <= 100 * 40; t++) // qttest looks for its window when it pastes, and wm may still be bringing it in
                usleep(100000);
            write_file(path, "from vel");
            struct wm_request r = { .type = WM_REQ_MENU_PICK, .width = (uint32_t)window, .height = (uint32_t)paste };
            write(WM_FD_REQUESTS, &r, sizeof(r));
            step = 2;
        }
        else if (step == 2)
        {
            usleep(1000 * 1000); // qttest pastes, prints and quits
            step = 3;
        }
    }
    printf(step == 3 ? "qt-panel: ok\n" : "qt-panel: copy %d paste %d clipboard '%s'\n", copy, paste, clip);
    return step != 3;
}

// test --wm-ime, run by wm with /bin/ime (M39b): Ctrl+Space turns the input method on; pinyin n i h a o shows as
// pre-edit text in the focused textbox and Space commits 你好; u 4 e 2 d Space types 中 by its code; Ctrl+Space
// again turns it off, and a is a again
static vui_widget *ime_box;
static char ime_pre[24];
static int ime_input, ime_at;

static void ime_event(vui_window *w, const struct wm_event *e, void *ctx)
{
    (void)w;
    (void)ctx;
    if (e->type == WM_PREEDIT && strcmp(e->text, "nihao") == 0)
        snprintf(ime_pre, sizeof(ime_pre), "%s", e->text);
}

static void ime_tap(int code)
{
    struct sys_input_event e[2] = { { .type = 1, .code = code, .value = 1 }, { .type = 0 } };
    write(ime_input, e, sizeof(e));
    e[0].value = 0;
    write(ime_input, e, sizeof(e));
}

static void ime_tick(vui_window *w, void *ctx)
{
    (void)ctx;
    static const int keys[] = { -1, 49, 23, 35, 30, 24, 57, 22, 5, 18, 3, 32, 57, 0, 0, 0, 0, 0, -1, 30, 0, 0, 0 };
    int k = keys[ime_at++];
    if (k == -1) // Ctrl+Space
    {
        struct sys_input_event c[2] = { { .type = 1, .code = 29, .value = 1 }, { .type = 0 } };
        write(ime_input, c, sizeof(c));
        ime_tap(57);
        c[0].value = 0;
        write(ime_input, c, sizeof(c));
    }
    else if (k > 0)
        ime_tap(k);
    else if (ime_at == (int)(sizeof(keys) / sizeof(keys[0])))
        vui_quit(w);
}

static int wm_ime_client(void)
{
    ime_input = open("/dev/input", O_WRONLY);
    vui_window *w = vui_window_new("ime", 200, 40);
    if (w == NULL || ime_input < 0)
        return printf("wm-ime: no window or input\n"), 1;
    ime_box = vui_textbox(vui_root(w), 20);
    vui_focus(ime_box);
    vui_on_event(w, ime_event, NULL);
    vui_update(w);
    usleep(1500 * 1000); // the input method starts
    vui_timer(w, 200, true, ime_tick, NULL);
    vui_run(w);
    bool ok = strcmp(vui_textbox_text(ime_box), "\u4f60\u597d\u4e2da") == 0 && strcmp(ime_pre, "nihao") == 0;
    printf(ok ? "wm-ime: ok\n" : "wm-ime: typed '%s' pre-edit '%s'\n", vui_textbox_text(ime_box), ime_pre);
    return !ok;
}

// test --wm-lock, run by wm (M32c): Ctrl+Alt+L, written to /dev/input, starts the lock screen; while it is up the
// keys (a wrong password, then the right one, typed) reach it and not this window; the right one gives the
// keys back
static int lock_input;

static void lock_key(int code, int value)
{
    struct sys_input_event e[2] = { { .type = 1, .code = code, .value = value }, { .type = 0 } }; // EV_KEY, EV_SYN
    write(lock_input, e, sizeof(e));
}

static void lock_tap(int code)
{
    lock_key(code, 1);
    lock_key(code, 0);
}

// waits up to ms for an event of this program's window; -1 if none came. A WM_KEY is counted in *keys.
static int lock_wait(int ms, int *keys)
{
    struct pollfd p = { .fd = WM_FD_EVENTS, .events = POLLIN };
    for (struct wm_event e; poll(&p, 1, ms) > 0;)
        while (wm_event(&e))
        {
            if (e.type == WM_KEY && e.b == 1)
                ++*keys;
            else if (e.type == WM_FOCUS)
                return e.a;
        }
    return -1;
}

static int wm_lock_client(void)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    lock_input = open("/dev/input", O_WRONLY);
    if (px == NULL || lock_input < 0 || size < 32 * 24 * 4)
        return printf("wm-lock: no window or input\n"), 1;
    for (int i = 0; i < 32 * 24; i++)
        px[i] = WM_TEST_COLOUR + 12;
    wm_present(32, 24);
    int keys = 0;
    lock_wait(500, &keys); // our window's focus
    keys = 0;
    lock_tap(30); // a
    lock_wait(500, &keys);
    int typed = keys; // 1: the window gets keys
    lock_key(29, 1); // Ctrl+Alt+L
    lock_key(56, 1);
    lock_tap(38);
    lock_key(56, 0);
    lock_key(29, 0);
    keys = 0;
    int lost = -1;
    for (int i = 0; i < 20 && lost != 0; i++)
        lost = lock_wait(500, &keys); // the lock screen came up: this window lost the keys
    keys = 0; // (the Ctrl and Alt presses came before the lock)
    long shown = count_on_screen(WM_TEST_COLOUR + 12);
    lock_tap(48); // b: the lock screen's, not ours
    lock_tap(45); // a wrong password: x, Enter
    lock_tap(28);
    int gone = -1;
    gone = lock_wait(2500, &keys); // the lock sleeps a second after a wrong one; this window must not get the keys back
    lock_tap(19); // root, Enter
    lock_tap(24);
    lock_tap(24);
    lock_tap(20);
    lock_tap(28);
    int back = -1;
    for (int i = 0; i < 20 && back != 1; i++)
        back = lock_wait(500, &keys); // the right password: the lock screen exits and this window has the keys again
    int leaked = keys;
    keys = 0;
    lock_tap(46); // c
    lock_wait(500, &keys);
    int ok = typed == 1 && lost == 0 && shown == 0 && gone == -1 && back == 1 && leaked == 0 && keys == 1;
    printf(ok ? "wm-lock: ok\n" : "wm-lock: typed %d lost %d shown %ld gone %d back %d leaked %d after %d\n", typed, lost, shown, gone, back, leaked, keys);
    return !ok;
}

// test --wm-conf, run by wm with ~/.config/wallpaper and autostart set (M32c): the desktop has the colour and the
// autostart line's program ran
static int wm_conf_client(uint32_t want)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    if (px == NULL || size < 32 * 24 * 4)
        return printf("wm-conf: no window\n"), 1;
    for (int i = 0; i < 32 * 24; i++)
        px[i] = WM_TEST_COLOUR + 14;
    wm_present(32, 24);
    long bg = 0;
    for (int i = 0; i < 20 && bg < 1000; i++)
    {
        usleep(300000);
        bg = count_on_screen(want);
    }
    printf(bg >= 1000 && access("/tmp/autostarted", F_OK) == 0 ? "wm-conf: ok\n" : "wm-conf: colour pixels %ld\n", bg);
    return !(bg >= 1000 && access("/tmp/autostarted", F_OK) == 0);
}

// test --wm-idle, run by wm with ~/.config/lock-idle set to 2 (M32c): with no input the screen locks by itself
static int wm_idle_client(void)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    lock_input = open("/dev/input", O_WRONLY);
    if (px == NULL || lock_input < 0 || size < 32 * 24 * 4)
        return printf("wm-idle: no window or input\n"), 1;
    for (int i = 0; i < 32 * 24; i++)
        px[i] = WM_TEST_COLOUR + 13;
    wm_present(32, 24);
    int keys = 0, lost = -1;
    for (int i = 0; i < 20 && lost != 0; i++)
        lost = lock_wait(500, &keys); // our window's focus (1), then the lock screen's coming up (0)
    int back = -1;
    lock_tap(19); // root, Enter
    lock_tap(24);
    lock_tap(24);
    lock_tap(20);
    lock_tap(28);
    for (int i = 0; i < 20 && back != 1; i++)
        back = lock_wait(500, &keys);
    printf(lost == 0 && back == 1 ? "wm-idle: ok\n" : "wm-idle: lost %d back %d\n", lost, back);
    return !(lost == 0 && back == 1);
}

// the trash (M32b): files move to ~/.trash, a taken name gets a number, emptying deletes folders too
static void test_trash(void)
{
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    mkdir("/tmp/th", 0700);
    setenv("HOME", "/tmp/th", 1);
    struct stat st;
    for (int i = 0; i < 2; i++)
    {
        int fd = open("/tmp/th/a", O_WRONLY | O_CREAT, 0600);
        close(fd);
        check(trash_move("/tmp/th/a") == 0 && stat("/tmp/th/a", &st) == -1, "trash: a file moves out of its folder");
    }
    check(stat("/tmp/th/.trash/a", &st) == 0 && stat("/tmp/th/.trash/a.1", &st) == 0, "trash: a taken name gets .1");
    mkdir("/tmp/th/d", 0700);
    close(open("/tmp/th/d/f", O_WRONLY | O_CREAT, 0600));
    check(trash_move("/tmp/th/d/") == 0 && stat("/tmp/th/.trash/d/f", &st) == 0, "trash: a folder goes with what is in it");
    rmdir("/tmp/th/d");
    check(trash_move("/tmp/th/none") == -1, "trash: a missing file fails");
    // restore: a second "a" is in the trash as a.1; its origin is free, so it goes back; a taken origin fails
    check(trash_restore("a.1") == 0 && stat("/tmp/th/a", &st) == 0 && stat("/tmp/th/.trash/a.1", &st) == -1, "trash: restore puts a file back where it was");
    check(trash_restore("a.1") == -1 && trash_restore("none") == -1, "trash: restoring twice or a stranger fails");
    check(trash_restore("d/") == 0 && stat("/tmp/th/d/f", &st) == 0, "trash: restore puts a folder back");
    check(trash_move("/tmp/th/d") == 0 && trash_restore("a") == -1 && stat("/tmp/th/.trash/a", &st) == 0, "trash: restore does not overwrite");
    unlink("/tmp/th/a");
    check(trash_empty() == 0 && stat("/tmp/th/.trash/a", &st) == -1 && stat("/tmp/th/.trash/d", &st) == -1 && stat("/tmp/th/.trash/.index", &st) == -1, "trash: emptying deletes files and folders");
    rmdir("/tmp/th/.trash");
    rmdir("/tmp/th");
    if (old_home)
        setenv("HOME", old_home, 1);
    else
        unsetenv("HOME");
    free(old_home);
}

// test --wm-dnd, run by wm (M32b): a drag from one window ends over another (WM_DROP with the position in it), and a
// popup appears at the pointer, gets the pointer, and is closed by a click elsewhere and by Escape
static void dnd_abs(int x, int y)
{
    struct sys_input_event e[3] = { { .type = 3, .code = 0, .value = x }, { .type = 3, .code = 1, .value = y }, { .type = 0 } };
    write(lock_input, e, sizeof(e));
}

static void dnd_button(int down)
{
    lock_key(0x110, down);
    usleep(100000);
}

// the first event of this type on window w within ms; false if none
static bool dnd_wait(const struct wm_window *w, int type, int ms, struct wm_event *out)
{
    struct pollfd p = { .fd = w->events, .events = POLLIN };
    for (struct wm_event e; poll(&p, 1, ms) > 0;)
        while (wm_window_event(w, &e))
            if (e.type == (uint32_t)type)
            {
                *out = e;
                return true;
            }
    return false;
}

// test --wm-desktop, run by wm: a window that is the desktop (WM_REQ_DESKTOP) stays under the other one, gets the clicks and
// drops beside it, has the keys after a click until Alt+Tab, and Alt+F4 does not close it
static int wm_desktop_client(void)
{
    struct wm_window one = wm_first(), desk;
    size_t size1, size2;
    uint32_t screen[4] = { 0 }, *p1 = wm_window_pixels(&one, &size1);
    lock_input = open("/dev/input", O_WRONLY);
    int info = open("/dev/fbinfo", O_RDONLY);
    if (info >= 0)
        read(info, screen, sizeof(screen));
    if (p1 == NULL || lock_input < 0 || screen[0] < 600 || wm_open_window(&desk) < 0)
        return printf("wm-desktop: no windows or input\n"), 1;
    int w = (int)screen[0], h = (int)screen[1];
    uint32_t *p2 = wm_window_pixels(&desk, &size2);
    for (int i = 0; i < 32 * 24; i++)
        p1[i] = WM_TEST_COLOUR + 14;
    for (int i = 0; i < w * h; i++)
        p2[i] = WM_TEST_COLOUR + 20;
    wm_window_present_rows(&one, 32, 24, 0, 0); // centred
    wm_window_send(&desk, WM_REQ_DESKTOP, 0, NULL);
    wm_window_present_rows(&desk, w, h, 0, 0);
    usleep(300000);
    long all = count_on_screen(WM_TEST_COLOUR + 20);
    struct wm_event e;
    dnd_abs(20, h - 20);
    usleep(100000);
    dnd_button(1);
    bool focus = dnd_wait(&desk, WM_FOCUS, 1000, &e) && e.a == 1;
    bool pointer = dnd_wait(&desk, WM_POINTER, 1000, &e) && e.a == 20 && e.b == h - 20;
    dnd_button(0);
    long over = count_on_screen(WM_TEST_COLOUR + 14); // still over it
    lock_tap(46);
    bool key = dnd_wait(&desk, WM_KEY, 1000, &e) && e.a == 46;
    lock_key(56, 1), lock_tap(62), lock_key(56, 0); // Alt+F4
    bool closed = dnd_wait(&desk, WM_CLOSE, 300, &e);
    lock_key(56, 1), lock_tap(15), lock_key(56, 0); // Alt+Tab
    bool back = dnd_wait(&desk, WM_FOCUS, 1000, &e) && e.a == 0;
    dnd_abs(w / 2, h / 2 + 15);
    usleep(100000);
    dnd_button(1);
    wm_window_send(&one, WM_REQ_DRAG, 0, "label");
    usleep(100000);
    dnd_abs(30, h - 40);
    usleep(100000);
    dnd_button(0);
    bool dropped = dnd_wait(&desk, WM_DROP, 1000, &e) && e.a == 30 && e.b == h - 40;
    bool ok = all > (long)w * h * 9 / 10 && over >= ALL_BUT_CORNERS(2) && focus && pointer && key && !closed && back && dropped;
    printf(ok ? "wm-desktop: ok\n" : "wm-desktop: %ld of it shows, %ld of the window; focus %d pointer %d key %d closed %d back %d dropped %d\n",
           all, over, focus, pointer, key, closed, back, dropped);
    return !ok;
}

// test --wm-desk, run by wm beside --wm-desk-seen: libvui's desktop, which crashes the first time and has a line the second
#define DESK_CRASHED "/tmp/desk-crashed"
static int wm_desk_program(void)
{
    vui_window *win = vui_window_new("desktop", 0, 0);
    if (win == NULL)
        return 1;
    bool again = access(DESK_CRASHED, F_OK) == 0;
    vui_window_desktop(win);
    if (again)
        vui_line(vui_root(win), VUI_COLOUR(accent));
    vui_update(win);
    if (!again)
    {
        close(creat(DESK_CRASHED, 0600));
        abort();
    }
    return vui_run(win);
}

// wm starts it again, and it draws the picture of the settings. When this window goes, wm ends: the desktop alone does not keep it
static int wm_desk_seen(void)
{
    size_t size;
    uint32_t *px = wm_pixels(&size);
    if (px == NULL)
        return 1;
    wm_present(32, 24);
    long line = 0, wall = 0;
    for (int i = 0; i < 50 && line < 500; i++)
    {
        usleep(300000);
        line = count_on_screen(vel_theme_dark.accent);
    }
    wall = count_on_screen(0x654321);
    wm_resolution("1024x768"); // a smaller screen: it is as big as that, its line 8 px from each side
    long line2 = 0, wall2 = 0;
    for (int i = 0; i < 20 && line2 != 1024 - 16; i++)
    {
        usleep(300000);
        line2 = count_on_screen(vel_theme_dark.accent);
    }
    wall2 = count_on_screen(0x654321);
    bool ok = line >= 500 && wall > 100000 && line2 == 1024 - 16 && wall2 > 1024 * 768 * 9 / 10;
    printf(ok ? "wm-desk: ok\n" : "wm-desk: line %ld wallpaper %ld, at 1024x768 %ld and %ld\n", line, wall, line2, wall2);
    return !ok;
}

// test --wm-banner, run by wm: as the panel, whose notifications' window is under its right end, also after it changes its size,
// gets the clicks there, and a click beside it leaves it
static int wm_banner_client(void)
{
    struct wm_window bar = { WM_FD_PIXELS, WM_FD_EVENTS, WM_FD_REQUESTS, WM_FD_ACKS }, note;
    size_t size;
    uint32_t screen[4] = { 0 }, *px = wm_window_pixels(&bar, &size);
    int info = open("/dev/fbinfo", O_RDONLY);
    if (info >= 0)
        read(info, screen, sizeof(screen));
    lock_input = open("/dev/input", O_WRONLY);
    if (px == NULL || lock_input < 0 || screen[0] < 600)
        return printf("wm-banner: no window or input\n"), 1;
    for (uint32_t i = 0; i < screen[0] * 26; i++)
        px[i] = 0x202020;
    wm_window_send(&bar, WM_REQ_PANEL, 0, NULL);
    wm_window_present_rows(&bar, screen[0], 26, 0, 0);
    uint32_t *p = wm_open_window(&note) == 0 ? wm_window_pixels(&note, &size) : NULL;
    if (p == NULL)
        return printf("wm-banner: no second window\n"), 1;
    for (int i = 0; i < 120 * 80; i++)
        p[i] = WM_TEST_COLOUR + 16;
    wm_window_send(&note, WM_REQ_POPUP, 3, NULL);
    struct wm_event e;
    bool ok = true;
    for (int i = 0; i < 2; i++) // 100 x 40, then 120 x 80
    {
        int w = i ? 120 : 100, h = i ? 80 : 40;
        wm_window_present_rows(&note, w, h, 0, 0);
        usleep(300000);
        dnd_abs((int)screen[0] - 11 - w + 7, 26 + 9 + 12);
        dnd_button(1), dnd_button(0);
        bool in = false;
        while (dnd_wait(&note, WM_POINTER, 300, &e))
            in |= e.a == 7 && e.b == 12 && e.c == 1;
        long shown = count_on_screen(WM_TEST_COLOUR + 16);
        if (!in || shown < w * h - 100 || shown > w * h)
            printf("wm-banner: %d x %d: clicked %d, %ld pixels\n", w, h, in, shown), ok = false;
    }
    dnd_abs(300, 300);
    dnd_button(1), dnd_button(0);
    if (dnd_wait(&note, WM_CLOSE, 300, &e))
        printf("wm-banner: a click elsewhere closed it\n"), ok = false;
    printf(ok ? "wm-banner: ok\n" : "wm-banner: FAILED\n");
    return !ok;
}

// test --wm-toolbar, run by wm: a window whose toolbar is its title bar. An empty place of it drags the window, its button
// does not; a second press in a row maximizes it; wm's close control is on it
static int toolbar_step, toolbar_clicks, toolbar_sw, toolbar_sh, toolbar_wide;
static bool toolbar_closed;
static void toolbar_click(vui_widget *w, void *ctx) { (void)w, (void)ctx; toolbar_clicks++; }
static void toolbar_close(vui_window *w, void *ctx) { (void)ctx; toolbar_closed = true; vui_quit(w); }
static void toolbar_tick(vui_window *w, void *ctx)
{
    (void)ctx;
    int x = (toolbar_sw - 400) / 2, y = (toolbar_sh - 200) / 2;
    switch (toolbar_step++)
    {
    case 0: dnd_abs(x + 250, y + 22); break;
    case 1: dnd_button(1); break;
    case 2: dnd_abs(x + 280, y + 42); break; // on the way
    case 3: dnd_abs(x + 310, y + 62); break; // 60 right and 40 down
    case 4: dnd_button(0); break;
    case 5: dnd_abs(x + 60 + 400 - 22, y + 40 + 22); break; // its button, where it is now
    case 6: dnd_button(1), dnd_button(0); break;
    case 7: dnd_abs(x + 310, y + 62); break;
    case 8: dnd_button(1), dnd_button(0); break;
    case 9: dnd_button(1), dnd_button(0); break;
    case 12: toolbar_wide = vui_root(w)->w; dnd_abs(18, 22); break; // it is at the screen's corner
    case 13: dnd_button(1), dnd_button(0); break;
    case 20: vui_quit(w); break;
    }
}

static int wm_toolbar_client(void)
{
    uint32_t screen[4] = { 0 };
    int info = open("/dev/fbinfo", O_RDONLY);
    lock_input = open("/dev/input", O_WRONLY);
    vui_window *w = vui_window_new("bar", 400, 200);
    if (w == NULL || lock_input < 0 || read(info, screen, sizeof(screen)) <= 0)
        return printf("wm-toolbar: no window or input\n"), 1;
    toolbar_sw = (int)screen[0], toolbar_sh = (int)screen[1];
    vui_widget *bar = vui_toolbar(w);
    vui_toolbar_title(bar);
    vui_tool(bar, "Save", "check", toolbar_click, NULL);
    vui_label(vui_root(w), "under it");
    vui_on_close(w, toolbar_close, NULL);
    vui_timer(w, 150, true, toolbar_tick, NULL);
    vui_run(w);
    bool ok = toolbar_clicks == 1 && toolbar_wide == toolbar_sw && toolbar_closed;
    printf(ok ? "wm-toolbar: ok\n" : "wm-toolbar: clicks %d width %d of %d closed %d\n", toolbar_clicks, toolbar_wide, toolbar_sw, toolbar_closed);
    return !ok;
}

static int wm_dnd_client(void)
{
    struct wm_window one = { WM_FD_PIXELS, WM_FD_EVENTS, WM_FD_REQUESTS, WM_FD_ACKS }, two, pop;
    size_t size1, size2, size3;
    uint32_t *p1 = wm_window_pixels(&one, &size1);
    lock_input = open("/dev/input", O_WRONLY);
    int info = open("/dev/fbinfo", O_RDONLY);
    uint32_t screen[4] = { 0 };
    if (info >= 0)
        read(info, screen, sizeof(screen));
    if (p1 == NULL || lock_input < 0 || screen[0] < 600 || wm_open_window(&two) < 0)
        return printf("wm-dnd: no windows or input\n"), 1;
    uint32_t *p2 = wm_window_pixels(&two, &size2);
    for (int i = 0; i < 32 * 24; i++)
        p1[i] = p2[i] = WM_TEST_COLOUR + 14;
    wm_window_present_rows(&one, 32, 24, 0, 0); // the first window is centred, the second 24 px right and down
    wm_window_present_rows(&two, 32, 24, 0, 0);
    // M37a: the windows' 30 px bars are WINDOW as vel_look has it, and only the focused one's close control is red
    long bar = 0, closes = 0;
    bool chrome = false;
    for (int i = 0; i < 25 && !chrome; i++) // a busy host may take a while to draw them
    {
        usleep(200000);
        bar = count_on_screen(0x24272D) + count_on_screen(0xF7F8FA);
        closes = count_on_screen(0xFF6159);
        chrome = bar > 30 * 20 && closes >= 80 && closes < 200;
    }
    struct wm_event e;
    dnd_abs(screen[0] / 2, screen[1] / 2 + 15); // the centred window's picture: half the 31 px bar is above the middle
    usleep(100000);
    dnd_button(1);
    wm_window_send(&one, WM_REQ_DRAG, 0, "label");
    usleep(100000);
    int top = 31 + ((int)screen[1] - 31 - 24) / 2; // the first one's picture, under its 31 px bar
    dnd_abs(screen[0] / 2 - 16 + 24 + 10, top + 24 + 12);
    usleep(100000);
    dnd_button(0);
    bool dropped = dnd_wait(&two, WM_DROP, 1000, &e);
    int dx = e.a, dy = e.b;
    bool stray = dnd_wait(&one, WM_DROP, 200, &e);
    dnd_abs(screen[0] / 2, screen[1] / 2 + 15); // and one that ends in its own window
    usleep(100000);
    dnd_button(1);
    wm_window_send(&one, WM_REQ_DRAG, 0, "label");
    usleep(100000);
    dnd_abs(screen[0] / 2 - 4, screen[1] / 2 + 15);
    usleep(100000);
    dnd_button(0);
    bool own = dnd_wait(&one, WM_DROP, 1000, &e);

    // a popup: at the pointer, the pointer reaches it, a click elsewhere closes it
    dnd_abs(200, 200);
    usleep(100000);
    if (wm_open_window(&pop) < 0)
        return printf("wm-dnd: no popup window\n"), 1;
    uint32_t *p3 = wm_window_pixels(&pop, &size3);
    for (int i = 0; i < 32 * 24; i++)
        p3[i] = WM_TEST_COLOUR + 15;
    wm_window_send(&pop, WM_REQ_POPUP, 0, NULL);
    wm_window_present_rows(&pop, 32, 24, 0, 0);
    usleep(200000);
    dnd_abs(205, 207);
    bool moved = dnd_wait(&pop, WM_POINTER, 1000, &e) && e.a == 5 && e.b == 7;
    long on_screen = count_on_screen(WM_TEST_COLOUR + 15);
    dnd_abs(600, 400);
    usleep(100000);
    dnd_button(1);
    bool closed = dnd_wait(&pop, WM_CLOSE, 1000, &e);
    dnd_button(0);
    wm_close_window(&pop);

    // Escape closes one too
    dnd_abs(300, 300);
    usleep(100000);
    struct wm_window pop2;
    wm_open_window(&pop2);
    uint32_t *p4 = wm_window_pixels(&pop2, &size3);
    for (int i = 0; i < 32 * 24; i++)
        p4[i] = WM_TEST_COLOUR + 15;
    wm_window_send(&pop2, WM_REQ_POPUP, 0, NULL);
    wm_window_present_rows(&pop2, 32, 24, 0, 0);
    usleep(200000);
    lock_tap(1);
    bool escaped = dnd_wait(&pop2, WM_CLOSE, 1000, &e);

    // Print Screen writes a PNG
    lock_tap(99);
    bool shot = false;
    for (int i = 0; i < 50 && !shot; i++)
    {
        usleep(200000);
        DIR *d = opendir("/tmp");
        for (struct dirent *de; d && (de = readdir(d));)
            if (strncmp(de->d_name, "screenshot-", 11) == 0)
            {
                char gone[300];
                snprintf(gone, sizeof(gone), "/tmp/%s", de->d_name);
                unlink(gone); // 3 MB of /tmp, which is memory now (M45c)
                shot = true;
            }
        if (d)
            closedir(d);
    }

    // Super and an arrow: half of the screen, all of it, back; and a drag of the bar to an edge
    bool snaps = true;
    int half = (int)screen[0] / 2, wide[] = { half, (int)screen[0] - half, (int)screen[0], 300 };
    dnd_abs(screen[0] / 2, screen[1] / 2 + 15); // onto the first window, which comes up
    dnd_button(1), dnd_button(0);
    wm_window_present_rows(&one, 300, 100, 0, 0);
    for (int i = 0; i < 4; i++)
    {
        lock_key(125, 1);
        lock_tap((int[]){ 105, 106, 103, 108 }[i]);
        lock_key(125, 0);
        snaps = dnd_wait(&one, WM_RESIZE, 1000, &e) && e.a == wide[i] && snaps;
        wm_window_present_rows(&one, 300, 100, 0, 0);
    }
    dnd_abs(screen[0] / 2 - 16 + 200, top - 15);
    usleep(100000);
    dnd_button(1);
    dnd_abs(screen[0] - 1, 300);
    usleep(300000);
    long outline = count_on_screen(vel_theme_dark.accent) + count_on_screen(vel_theme_light.accent);
    dnd_button(0);
    snaps = dnd_wait(&one, WM_RESIZE, 1000, &e) && e.a == wide[1] && snaps;
    if (!snaps)
        printf("wm-dnd: a snap failed: last %d x %d, outline %ld\n", e.a, e.b, outline);

    // the dock gets drops too (an app to pin): 100 x 40, centred, 10 px and its outline above the bottom
    struct wm_window dock;
    uint32_t *p5 = wm_open_window(&dock) == 0 ? wm_window_pixels(&dock, &size3) : NULL;
    if (p5 == NULL || wm_window_send(&dock, WM_REQ_DOCK, 0, NULL) < 0 || wm_window_present_rows(&dock, 100, 40, 0, 0) < 0)
        return printf("wm-dnd: no dock\n"), 1;
    dnd_abs(half + 20, 31 + 30); // the first window fills the right half
    usleep(100000);
    dnd_button(1);
    wm_window_send(&one, WM_REQ_DRAG, 0, "label");
    usleep(100000);
    dnd_abs(((int)screen[0] - 100) / 2 + 7, (int)screen[1] - 51 + 9);
    bool hovered = dnd_wait(&dock, WM_DROP, 1000, &e) && e.c == 1, docked;
    usleep(100000);
    dnd_button(0);
    while ((docked = dnd_wait(&dock, WM_DROP, 1000, &e)) && e.c == 1 && e.a >= 0)
        ;
    docked = docked && hovered && e.c == 0 && e.a == 7 && e.b == 9;
    bool left = dnd_wait(&dock, WM_DROP, 1000, &e) && e.c == 1 && e.a == -1;
    if (!docked || !left)
        printf("wm-dnd: the dock got no drop, or did not hear of the drag: over %d left %d\n", hovered, left);

    // a popup that fills the screen (vui_window_full) is under the dock: a drag from it drops there and it stays, a click there closes it
    struct wm_window all;
    size_t size6;
    if (wm_open_window(&all) != 0 || wm_window_pixels(&all, &size6) == NULL)
        return printf("wm-dnd: no full popup\n"), 1;
    struct wm_request by = { .type = WM_REQ_POPUP_AT, .text = "f" };
    write(all.requests, &by, sizeof(by));
    wm_window_send(&all, WM_REQ_POPUP, 1, NULL);
    wm_window_present_rows(&all, (int)screen[0], (int)screen[1], 0, 0);
    while (dnd_wait(&dock, WM_DROP, 100, &e))
        ;
    dnd_abs(300, 300);
    usleep(100000);
    dnd_button(1);
    bool full = dnd_wait(&all, WM_POINTER, 1000, &e) && e.a == 300 && e.b == 300;
    wm_window_send(&all, WM_REQ_DRAG, 0, "label");
    usleep(100000);
    dnd_abs(((int)screen[0] - 100) / 2 + 7, (int)screen[1] - 51 + 9);
    usleep(100000);
    dnd_button(0);
    bool pinned;
    while ((pinned = dnd_wait(&dock, WM_DROP, 1000, &e)) && e.c == 1)
        ;
    full = full && pinned && e.a == 7 && e.b == 9 && !dnd_wait(&all, WM_CLOSE, 200, &e);
    dnd_button(1);
    full = dnd_wait(&all, WM_CLOSE, 1000, &e) && full;
    dnd_button(0);
    if (!full)
        printf("wm-dnd: the full popup: the drop %d at %d,%d\n", pinned, e.a, e.b);

    bool ok = full && snaps && docked && left && dropped && dx == 10 && dy == 12 && !stray && own && moved && on_screen >= 32 * 24 - 30 * 4 && closed && escaped && shot && chrome;
    printf(ok ? "wm-dnd: ok\n" : "wm-dnd: dropped %d at %d,%d stray %d own %d popup moved %d on screen %ld closed %d escaped %d\n", dropped, dx, dy, stray, own,
           moved, on_screen, closed, escaped);
    if (!ok)
        printf("wm-dnd: screenshot %d bar pixels %ld close pixels %ld\n", shot, bar, closes);
    return !ok;
}

static int works(const char *script);

// the screen's "WxH BOOTWxBOOTH" from /dev/fbmode, or "" without a virtio-gpu's answer
static void read_fbmode(char *text, size_t size)
{
    int fd = open("/dev/fbmode", O_RDONLY);
    long n = fd >= 0 ? read(fd, text, size - 1) : -1;
    text[n > 0 ? n : 0] = '\0';
    if (fd >= 0)
        close(fd);
}

// test --wm-mode, run by wm (M28e): asking for a smaller screen mode changes what /dev/fbmode says
static int wm_mode_client(void)
{
    size_t size;
    uint32_t *pixels = wm_pixels(&size);
    char text[48] = "";
    if (pixels == NULL || wm_present(32, 24) < 0 || wm_resolution("1024x768") < 0)
        return printf("wm-mode: no window\n"), 1;
    for (int tries = 0; tries < 40 && strncmp(text, "1024x768 ", 9) != 0; tries++)
    {
        usleep(50000);
        read_fbmode(text, sizeof(text));
    }
    printf(strncmp(text, "1024x768 ", 9) == 0 ? "wm-mode: ok\n" : "wm-mode: %s\n", text);
    return strncmp(text, "1024x768 ", 9) != 0;
}

// ---- M26g: libvui ----

static int vui_clicks;

static void vui_click(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    vui_clicks++;
}

static int vui_activated;

static void vui_activate(vui_widget *w, void *ctx)
{
    (void)w;
    (void)ctx;
    vui_activated++;
}

static void vui_send(vui_window *win, int type, int a, int b, int c)
{
    struct wm_event e = { .type = (uint32_t)type, .a = a, .b = b, .c = c };
    vui_handle_event(win, &e);
}

static void vui_key(vui_window *win, int code)
{
    vui_send(win, WM_KEY, code, 1, 0);
    vui_send(win, WM_KEY, code, 0, 0);
}

static void vui_type_path(vui_window *win, const char *path) // Ctrl+L, the path and Enter
{
    vui_send(win, WM_KEY, 29, 1, 0);
    vui_key(win, 38);
    vui_send(win, WM_KEY, 29, 0, 0);
    struct wm_event k = { .type = WM_KEY, .b = 1, .c = 1 };
    for (; *path; path++)
        k.text[0] = *path, k.text[1] = '\0', vui_handle_event(win, &k);
    vui_key(win, VUI_KEY_ENTER);
}

// test --vui-client, run by wm: widgets driven with synthetic events. A click calls the button's
// callback, typed keys reach the focused textbox, Tab moves the focus, and only the rows of what
// changed are presented: wm shows a marker we left in a row that was presented and not one in a
// row that was not
static char dialog_path[256];
static int context_count, confirmed;

static void confirm_yes_cb(void *ctx)
{
    (void)ctx;
    confirmed++;
}

static void context_cb(vui_widget *w, void *ctx)
{
    (void)w, (void)ctx;
    context_count++;
}

static void vui_stop_cb(vui_window *win, void *ctx)
{
    (void)ctx;
    vui_quit(win);
}
static int menu_picked;

static void menu_done(int index, void *ctx)
{
    (void)ctx;
    menu_picked = index;
}

static void dialog_done(const char *path, void *ctx)
{
    (void)ctx;
    snprintf(dialog_path, sizeof(dialog_path), "%s", path);
}

static int look_pick;
static void look_yes(void *ctx) { (void)ctx; look_pick = 7; }
static void look_menu(int item, void *ctx)
{
    (void)ctx;
    look_pick = item;
}

// M64: every built-in widget has a name and a role for the screen reader, and `reader --print` hears the focus, typed
// keys and changes, but never a password
static int reader_client(void)
{
    char dir[] = "/tmp/readerXXXXXX", said[4096] = "";
    int out[2], n = 0, bad = 0;
    if (mkdtemp(dir) == NULL || pipe(out) < 0)
        return 1;
    setenv("XDG_RUNTIME_DIR", dir, 1);
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(out[1], STDOUT_FILENO);
        execl("/bin/reader", "reader", "--print", (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    n = read(out[0], said, sizeof(said) - 1); // "ready"
    vui_window *win = vui_window_new("speech", 0, 0);
    vui_widget *root = vui_root(win), *w[7];
    vui_label(root, "Name:");
    w[0] = vui_textbox(root, 12);
    vui_label(root, "Secret:");
    w[1] = vui_textbox(root, 12);
    vui_textbox_set_password(w[1], true);
    vui_textbox_set_text(w[1], "zq");
    w[2] = vui_checkbox(root, "Hidden", false, NULL, NULL);
    vui_label(root, "Volume");
    w[3] = vui_slider(root, 0, 100, 40, NULL, NULL);
    w[4] = vui_button(root, "Go", NULL, NULL);
    vui_label(root, "Places");
    w[5] = vui_list(root, 3, NULL, NULL);
    vui_list_add(w[5], "Home");
    vui_list_add(w[5], "Trash");
    w[6] = vui_canvas(root, 8, 8, NULL, NULL);
    vui_name(w[6], "Picture");
    static const char *const want[] = { "Name:, text field", "Secret:, password field", "Hidden, switch, Off", "Volume, slider, 40",
                                        "Go, button", "Places, list, , 0 / 2", "Picture" };
    for (int i = 0; i < 7; i++)
    {
        char text[256];
        vui_describe(w[i], text, sizeof(text));
        if (strcmp(text, want[i]) != 0)
            printf("wm-reader: %s, not %s\n", text, want[i]), bad++;
    }
    vui_update(win);
    vui_send(win, WM_FOCUS, 1, 0, 0);
    vui_key(win, 47); // v
    vui_key(win, 14); // Backspace
    vui_key(win, 15); // Tab: the password box
    vui_key(win, 45); // x
    vui_key(win, 15);
    vui_key(win, 57); // Space: the switch
    vui_key(win, 15);
    vui_key(win, 106); // Right: the slider
    vui_key(win, 15);
    vui_key(win, 15);
    vui_key(win, 108); // Down: the list
    usleep(300000);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    for (int more; n < (int)sizeof(said) - 1 && (more = read(out[0], said + n, sizeof(said) - 1 - n)) > 0;)
        n += more;
    said[n < 0 ? 0 : n] = '\0';
    static const char *const heard[] = { "!speech\n", "+Name:, text field\n", "!v\n", "!v\n", "!Secret:, password field\n", "!star\n",
        "!Hidden, switch, Off\n", "!Hidden, switch, On\n", "!Volume, slider, 40\n", "!Volume, slider, 45\n", "!Go, button\n", "!Home, 1 / 2, Places, list\n" };
    const char *at = said;
    for (size_t i = 0; i < sizeof(heard) / sizeof(heard[0]) && at; i++)
        if ((at = strstr(at, heard[i])) == NULL)
            printf("wm-reader: no %s", heard[i]), bad++;
        else
            at += strlen(heard[i]);
    if (strstr(said, "zq") || strstr(said, "!x"))
        printf("wm-reader: a password was sent\n"), bad++;
    char path[64];
    snprintf(path, sizeof(path), "%s/reader", dir);
    unlink(path);
    rmdir(dir);
    if (bad)
        fputs(said, stdout);
    printf(bad ? "wm-reader: FAILED\n" : "wm-reader: ok\n");
    return bad != 0;
}

static void app_icons_measure(vui_widget *w, int *pw, int *ph) { (void)w, *pw = 80, *ph = 40; }
static void app_icons_draw(vui_widget *w)
{
    vui_app_icon(w->win, "terminal", w->x, w->y, 40);
    vui_app_icon(w->win, "no such icon", w->x + 40, w->y, 40);
}

static int vui_client(void)
{
    int bad = 0;
#define VCHECK(c) do { if (!(c)) { printf("vui-client: %s (line %d)\n", #c, __LINE__); bad++; } } while (0)
    vui_window *win = vui_window_new("vui test", 0, 0);
    if (win == NULL)
        return printf("vui-client: no window\n"), 1;
    setvbuf(stdout, NULL, _IOLBF, 0); // what it said shows even if it crashes
    vui_widget *root = vui_root(win);
    vui_widget *label = vui_label(root, "libvui");
    vui_widget *text = vui_textbox(root, 12);
    vui_widget *button = vui_button(root, "Click", vui_click, NULL);
    vui_widget *list = vui_list(root, 3, NULL, NULL);
    vui_list_on_activate(list, vui_activate, NULL);
    for (int i = 0; i < 10; i++)
        vui_list_add(list, "row");
    int y0, y1;
    VCHECK(vui_update(win) == 0 && vui_last_present(win, &y0, &y1) && y0 == 0 && y1 == root->h && vui_presents(win) == 1);
    VCHECK(vui_update(win) == 0 && vui_presents(win) == 1); // nothing changed: nothing presented

    VCHECK(vui_has_focus(text)); // the first widget that takes keys
    vui_key(win, 47); // v
    vui_key(win, 18); // e
    vui_key(win, 38); // l
    VCHECK(strcmp(vui_textbox_text(text), "vel") == 0);
    vui_key(win, 15); // Tab
    VCHECK(vui_has_focus(button) && !vui_has_focus(text));
    vui_key(win, 30); // a: the button has no use for it
    VCHECK(strcmp(vui_textbox_text(text), "vel") == 0 && vui_clicks == 0);
    vui_send(win, WM_KEY, 42, 1, 0); // Shift+Tab goes back
    vui_key(win, 15);
    vui_send(win, WM_KEY, 42, 0, 0);
    VCHECK(vui_has_focus(text));
    vui_key(win, 15); // and on to the button again: pressing it then redraws just the button
    VCHECK(vui_has_focus(button));
    VCHECK(vui_update(win) == 0);
    usleep(100000);

    // a click: the pointer goes down over the button, which redraws only itself, then up
    size_t size;
    uint32_t *px = wm_pixels(&size);
    int bx = button->x + button->w / 2, by = button->y + button->h / 2;
    px[label->y * root->w + 1] = 0x765432;        // a row the click will not present
    px[(button->y + 3) * root->w + 1] = 0x765433; // beside the button, in its rows: only the button goes
    vui_send(win, WM_POINTER, bx, by, 1);
    VCHECK(vui_clicks == 0); // not before the button is released
    VCHECK(vui_update(win) == 0 && vui_last_present(win, &y0, &y1) && y0 >= button->y && y1 <= button->y + button->h);
    vui_send(win, WM_POINTER, bx, by, 0);
    VCHECK(vui_clicks == 1 && vui_has_focus(button));
    VCHECK(vui_update(win) == 0);
    usleep(300000); // wm draws it
    VCHECK(count_on_screen(0x765432) == 0 && count_on_screen(0x765433) == 0);
    // two widgets far apart change: what is between them is neither drawn nor sent
    uint32_t *between = &px[(button->y + 3) * root->w + button->x + button->w / 2], *above = &px[(label->y + 1) * root->w + label->x + label->w - 1];
    *between = 0x765434, *above = 0x765435;
    vui_invalidate(label);
    vui_invalidate(list);
    VCHECK(vui_update(win) == 0 && vui_last_present(win, &y0, &y1) && y0 <= label->y && y1 >= list->y + list->h);
    usleep(300000);
    VCHECK(*between == 0x765434 && *above != 0x765435 && count_on_screen(0x765434) == 0);
    vui_invalidate(button);
    vui_send(win, WM_POINTER, bx, by, 1); // down, then up somewhere else: no click
    vui_send(win, WM_POINTER, 1, 1, 0);
    VCHECK(vui_clicks == 1);

    // M28a: a layout's text (wm sets c = 1 and says what the key types), double click, the wheel
    VCHECK(vui_update(win) == 0);
    vui_focus(text);
    struct wm_event k = { .type = WM_KEY, .a = 21, .b = 1, .c = 1 }; // the key US calls y; a Czech layout types z
    strcpy(k.text, "z");
    vui_handle_event(win, &k);
    k.text[0] = 0; // a key that types nothing
    vui_handle_event(win, &k);
    VCHECK(strcmp(vui_textbox_text(text), "velz") == 0);
    int lx = list->x + 10, ly = list->y + 1 + 22 * 1 + 5; // row 1
    vui_send(win, WM_POINTER, lx, ly, 1);
    vui_send(win, WM_POINTER, lx, ly, 0);
    VCHECK(vui_activated == 0 && vui_list_selected(list) == 1);
    vui_send(win, WM_POINTER, lx, ly, 1); // the second press right after: a double click
    vui_send(win, WM_POINTER, lx, ly, 0);
    VCHECK(vui_activated == 1);
    int before = vui_presents(win);
    vui_send(win, WM_SCROLL, -1, lx, ly); // the wheel down: the list shows later rows
    VCHECK(vui_update(win) == 0 && vui_presents(win) == before + 1);

    // M28b: a resize lays everything out again and presents the whole window at the new size
    vui_send(win, WM_RESIZE, 300, 200, 0);
    VCHECK(vui_update(win) == 0 && vui_last_present(win, &y0, &y1) && y0 == 0 && y1 == 200 && root->w == 300 && root->h == 200);

    // M28c: a second window of the program, and the clipboard through a textbox
    vui_window *second = vui_window_new("second", 0, 0);
    VCHECK(second != NULL && vui_update(second) == 0);
    if (second)
        vui_window_close(second);
    // undo in a text box: typing is one step, erasing another, a new edit ends redo, a set text or a password has none
    vui_textbox_set_text(text, "");
    vui_focus(text);
    vui_key(win, 30), vui_key(win, 48), vui_key(win, 46); // abc
    vui_key(win, 14), vui_key(win, 14);                   // Backspace twice
    vui_send(win, WM_KEY, 29, 1, 0);
    vui_key(win, 44); // Ctrl+Z
    VCHECK(strcmp(vui_textbox_text(text), "abc") == 0);
    vui_key(win, 44), vui_key(win, 44); // (one more than there is)
    VCHECK(strcmp(vui_textbox_text(text), "") == 0);
    vui_key(win, 21); // Ctrl+Y
    VCHECK(strcmp(vui_textbox_text(text), "abc") == 0);
    vui_send(win, WM_KEY, 42, 1, 0); // Ctrl+Shift+Z
    vui_key(win, 44);
    vui_send(win, WM_KEY, 42, 0, 0);
    VCHECK(strcmp(vui_textbox_text(text), "a") == 0);
    vui_key(win, 44);
    vui_send(win, WM_KEY, 29, 0, 0);
    vui_key(win, 45); // x
    vui_send(win, WM_KEY, 29, 1, 0);
    vui_key(win, 21);
    VCHECK(strcmp(vui_textbox_text(text), "abcx") == 0);
    vui_textbox_set_text(text, "set");
    vui_key(win, 44);
    VCHECK(strcmp(vui_textbox_text(text), "set") == 0);
    vui_textbox_set_password(text, true);
    vui_send(win, WM_KEY, 29, 0, 0);
    vui_key(win, 30);
    vui_send(win, WM_KEY, 29, 1, 0);
    vui_key(win, 44);
    vui_send(win, WM_KEY, 29, 0, 0);
    VCHECK(strcmp(vui_textbox_text(text), "seta") == 0);
    vui_textbox_set_password(text, false);

    vui_textbox_set_text(text, "hello");
    vui_focus(text);
    vui_send(win, WM_KEY, 29, 1, 0); // Ctrl+A, Ctrl+C
    vui_key(win, 30);
    vui_key(win, 46);
    vui_send(win, WM_KEY, 29, 0, 0);
    char *clip = vui_clipboard_get();
    VCHECK(strcmp(clip, "hello") == 0);
    free(clip);
    vui_key(win, 107); // End: the selection is gone, the cursor at the end
    vui_send(win, WM_KEY, 29, 1, 0); // Ctrl+V
    vui_key(win, 47);
    vui_send(win, WM_KEY, 29, 0, 0);
    VCHECK(strcmp(vui_textbox_text(text), "hellohello") == 0);
    vui_send(win, WM_KEY, 29, 1, 0); // Ctrl+A, Ctrl+X: cut, and the clipboard has it
    vui_key(win, 30);
    vui_key(win, 45);
    vui_send(win, WM_KEY, 29, 0, 0);
    VCHECK(strcmp(vui_textbox_text(text), "") == 0);

    // a double click takes a word, Ctrl with Left and Backspace too
    vui_textbox_set_text(text, "one two-three");
    vui_update(win);
    int word_x = text->x + 8 + vui_text_width("one t"), word_y = text->y + text->h / 2;
    for (int i = 0; i < 2; i++)
        vui_send(win, WM_POINTER, word_x, word_y, 1), vui_send(win, WM_POINTER, word_x, word_y, 0);
    vui_key(win, 45); // x
    VCHECK(strcmp(vui_textbox_text(text), "one x-three") == 0);
    vui_key(win, 107); // End
    vui_send(win, WM_KEY, 29, 1, 0);
    vui_key(win, 105);
    vui_key(win, 14); // before "three": "x-" goes
    vui_send(win, WM_KEY, 29, 0, 0);
    VCHECK(strcmp(vui_textbox_text(text), "one three") == 0);
    vui_textbox_set_text(text, "");

    // M28d: UTF-8 in a textbox: one key, two bytes, one character to delete
    strcpy(k.text, "ě"); // e with a caron
    k.a = 3;
    vui_handle_event(win, &k);
    VCHECK(strcmp(vui_textbox_text(text), "ě") == 0 && vui_text_width("ě") > 0);
    vui_key(win, VUI_KEY_BACKSPACE);
    VCHECK(strcmp(vui_textbox_text(text), "") == 0);
    // M32b: an image on the clipboard, file associations and the file dialog
    uint32_t pic[6] = { 1, 2, 3, 0xFF0000, 5, 6 };
    int iw = 0, ih = 0;
    vui_clipboard_set_image(pic, 3, 2);
    uint32_t *got = vui_clipboard_get_image(&iw, &ih);
    VCHECK(got && iw == 3 && ih == 2 && memcmp(got, pic, sizeof(pic)) == 0);
    free(got);
    VCHECK(strcmp(vui_association("/tmp/a.PNG"), "view") == 0 && strcmp(vui_association("/x/b.txt"), "edit") == 0
           && strcmp(vui_association("/x/noext"), "edit") == 0 && strcmp(vui_association("/a.d/noext"), "edit") == 0);
    // M32b: a message box blocks the other windows until it is closed; a confirm calls yes only on its action
    vui_textbox_set_text(text, "");
    vui_window *note = vui_message_box("note", "hello");
    VCHECK(note != NULL && vui_modal_window() == note);
    vui_key(win, 16);
    VCHECK(strcmp(vui_textbox_text(text), "") == 0); // blocked
    vui_quit(note);
    VCHECK(vui_modal_window() == NULL);
    vui_window_close(note);
    vui_key(win, 16);
    VCHECK(strcmp(vui_textbox_text(text), "q") == 0);
    vui_key(win, VUI_KEY_BACKSPACE);
    confirmed = 0;
    vui_window *ask = vui_confirm("ask", "sure?", "Delete", confirm_yes_cb, NULL);
    VCHECK(ask != NULL && vui_update(ask) == 0);
    vui_quit(ask); // closed: no call
    VCHECK(confirmed == 0 && vui_modal_window() == NULL);
    vui_window_close(ask);
    vui_window *ask2 = vui_confirm("ask", "sure?", "Delete", confirm_yes_cb, NULL);
    VCHECK(ask2 && vui_update(ask2) == 0);
    vui_key(ask2, VUI_KEY_ENTER); // Cancel has the focus
    VCHECK(confirmed == 0 && vui_modal_window() == NULL);
    vui_window_close(ask2);
    ask2 = vui_confirm("ask", "sure?", "Delete", confirm_yes_cb, NULL);
    VCHECK(ask2 && vui_update(ask2) == 0);
    vui_key(ask2, VUI_KEY_TAB); // to Delete
    vui_key(ask2, VUI_KEY_ENTER);
    VCHECK(confirmed == 1 && vui_modal_window() == NULL);
    vui_window_close(ask2);
    dialog_path[0] = '\0';
    close(creat("/tmp/q", 0600)); // Save As of a file that exists asks first
    vui_window *dlg = vui_file_dialog("Save As", true, "/tmp", NULL, dialog_done, NULL);
    VCHECK(dlg != NULL && vui_update(dlg) == 0);
    if (dlg)
    {
        vui_key(dlg, 16); // q
        vui_key(dlg, VUI_KEY_ENTER);
        VCHECK(dialog_path[0] == 0 && vui_modal_window() != NULL && vui_modal_window() != dlg); // the question
        vui_window *q = vui_modal_window();
        VCHECK(q && vui_update(q) == 0);
        if (q)
        {
            vui_key(q, VUI_KEY_ENTER); // Cancel: nothing is chosen
            vui_window_close(q);
            VCHECK(dialog_path[0] == 0 && vui_modal_window() == dlg);
            vui_key(dlg, VUI_KEY_ENTER);
            q = vui_modal_window();
            VCHECK(q && q != dlg && vui_update(q) == 0);
            vui_key(q, VUI_KEY_TAB); // to Replace
            vui_key(q, VUI_KEY_ENTER);
        }
        VCHECK(strcmp(dialog_path, "/tmp/q") == 0);
        vui_window_close(q);
        unlink("/tmp/q");
        vui_window_close(dlg);
    }
    // its path bar, and a folder in the name box: it goes there; a file that is there is named, a new one only to save
    mkdir("/tmp/dlg", 0755), mkdir("/tmp/dlg/in", 0755), close(creat("/tmp/dlg/in/old", 0600));
    for (int save = 0; save < 2; save++)
    {
        dialog_path[0] = 0;
        dlg = vui_file_dialog("Pick", save, "/tmp/dlg", NULL, dialog_done, NULL);
        VCHECK(dlg != NULL && vui_update(dlg) == 0);
        if (dlg == NULL)
            break;
        vui_widget *name = vui_root(dlg)->first->next->next->first, *listed = vui_root(dlg)->first->next->first->next;
        close(creat("/tmp/dlg/.secret", 0600)), close(creat("/tmp/dlg/b.txt", 0600));
        vui_widget *eye = vui_root(dlg)->first->last;
        vui_focus(eye);
        vui_key(dlg, VUI_KEY_ENTER); // folders first, and the hidden files only when asked for
        VCHECK(vui_list_count(listed) == 3 && strcmp(vui_list_item(listed, 0), "in") == 0 && strcmp(vui_list_item(listed, 1), ".secret") == 0);
        vui_key(dlg, VUI_KEY_ENTER);
        VCHECK(vui_list_count(listed) == 2 && strcmp(vui_list_item(listed, 1), "b.txt") == 0);
        vui_list_select(listed, -1), vui_focus(listed);
        vui_key(dlg, VUI_KEY_DOWN), vui_key(dlg, VUI_KEY_DOWN); // a file gives its name, a folder does not
        VCHECK(strcmp(vui_textbox_text(name), "b.txt") == 0);
        unlink("/tmp/dlg/.secret"), unlink("/tmp/dlg/b.txt");
        vui_focus(name);
        vui_textbox_set_text(name, "in");
        vui_key(dlg, VUI_KEY_ENTER);
        VCHECK(dialog_path[0] == 0 && vui_modal_window() == dlg && vui_textbox_text(name)[0] == 0);
        vui_widget *bar = vui_root(dlg)->first->first->next; // a click on a name suggested for the path, which the dialog does not block
        vui_send(dlg, WM_KEY, 29, 1, 0), vui_key(dlg, 38), vui_send(dlg, WM_KEY, 29, 0, 0);
        struct wm_event letter = { .type = WM_KEY, .b = 1, .c = 1, .text = "o" };
        vui_handle_event(dlg, &letter);
        vui_window *popup = vui_pathbar_popup(bar);
        VCHECK(popup && vui_update(popup) == 0 && strcmp(vui_pathbar_suggested(bar, 0), "old") == 0 && vui_modal_window() == dlg);
        if (popup)
            vui_send(popup, WM_POINTER, 40, 15, 1), vui_send(popup, WM_POINTER, 40, 15, 0);
        VCHECK(vui_pathbar_popup(bar) == NULL && strcmp(vui_textbox_text(name), "old") == 0);
        vui_type_path(dlg, "nothing/here");
        VCHECK(vui_modal_window() != NULL && vui_modal_window() != dlg); // no such folder
        vui_window_close(vui_modal_window());
        VCHECK(vui_modal_window() == dlg); // the dialog still blocks the others after that
        vui_type_path(dlg, "/tmp/dlg/in/new");
        VCHECK((vui_modal_window() == dlg) == save && (strcmp(vui_textbox_text(name), "new") == 0) == save);
        if (vui_modal_window() != dlg)
            vui_window_close(vui_modal_window());
        vui_type_path(dlg, "/tmp/dlg/in/old");
        VCHECK(strcmp(vui_textbox_text(name), "old") == 0 && dialog_path[0] == 0);
        vui_key(dlg, VUI_KEY_ENTER);
        if (save && vui_modal_window() && vui_modal_window() != dlg) // replace it?
        {
            vui_window *q = vui_modal_window();
            vui_update(q);
            vui_key(q, VUI_KEY_TAB); // to Replace
            vui_key(q, VUI_KEY_ENTER);
            vui_window_close(q);
        }
        VCHECK(strcmp(dialog_path, "/tmp/dlg/in/old") == 0);
        vui_window_close(dlg);
        VCHECK(vui_modal_window() == NULL);
    }
    unlink("/tmp/dlg/in/old"), rmdir("/tmp/dlg/in"), rmdir("/tmp/dlg");
    // M32b: the clipboard holds other types, a file dialog's filter
    size_t clen = 0;
    vui_clipboard_set_data("text/html", "<b>x</b>", 8);
    vui_clipboard_set_data("application/x-foo", "\0\1\2", 3);
    char *html = vui_clipboard_get_data("text/html", &clen);
    VCHECK(html && clen == 8 && memcmp(html, "<b>x</b>", 8) == 0 && html[8] == 0);
    free(html);
    char *bin = vui_clipboard_get_data("application/x-foo", &clen);
    VCHECK(bin && clen == 3 && bin[1] == 1);
    free(bin);
    VCHECK(vui_clipboard_get_data("text/none", &clen) == NULL && vui_clipboard_get_data("../etc", &clen) == NULL);
    VCHECK(vui_filter_match(NULL, "a.bin") && vui_filter_match(".png .jpg", "A.PNG") && vui_filter_match(".png .jpg", "b.jpg")
           && !vui_filter_match(".png .jpg", "c.txt") && !vui_filter_match(".png", "png"));
    // M32b: a menu: Down twice, Enter picks the second item once
    static const char *const menu_items[] = { "one", "two", "three" };
    menu_picked = -1;
    vui_window *menu = vui_menu("Menu", menu_items, 3, menu_done, NULL);
    VCHECK(menu != NULL && vui_update(menu) == 0);
    if (menu)
    {
        vui_key(menu, 108);
        vui_key(menu, 108);
        vui_key(menu, VUI_KEY_ENTER);
        VCHECK(menu_picked == 1);
        vui_window_close(menu);
    }
    // UI.md's menus: "-" puts a separator before an item, which Down skips; what follows a tab is its shortcut
    static const char *const rich[] = { "one\tCtrl O", "-two", "three" };
    struct vui_menu_item parsed[6];
    VCHECK(vui_menu_items(rich, 3, parsed) == 4 && strcmp(parsed[0].text, "one") == 0 && strcmp(parsed[0].keys, "Ctrl O") == 0
           && parsed[1].text == NULL && strcmp(parsed[2].text, "two") == 0 && parsed[2].id == 1);
    menu_picked = -1;
    menu = vui_menu("Menu", rich, 3, menu_done, NULL);
    VCHECK(menu != NULL && vui_update(menu) == 0);
    if (menu)
    {
        vui_key(menu, 108);
        vui_key(menu, 108);
        vui_key(menu, VUI_KEY_ENTER);
        VCHECK(menu_picked == 1);
        vui_window_close(menu);
    }
    VCHECK(vui_text_width_as(VUI_MONO, "iiii", 4) == vui_text_width_as(VUI_MONO, "WWWW", 4) && vui_icon(win, "files", 0, 0, 14, 0)
           && !vui_icon(win, "no such icon", 0, 0, 14, 0));
    vui_window *shown = vui_window_new("icons", 0, 0);
    VCHECK(shown != NULL);
    if (shown)
    {
        static const struct vui_ops ops = { .measure = app_icons_measure, .draw = app_icons_draw };
        vui_widget_init(calloc(1, sizeof(vui_widget)), vui_root(shown), &ops);
        bool coloured = false;
        for (int i = 0; i < 25 && !coloured; i++) // the terminal's own colour, and the grey of what has none
        {
            vui_update(shown);
            usleep(200000);
            coloured = count_near_on_screen(0x2F3742, 12) > 300 && count_near_on_screen(0x5F6B7C, 12) > 300; // from lighter to darker, down
        }
        VCHECK(coloured);
        vui_window_close(shown);
    }
    // M32b: a menu bar: a click on its button opens the menu; Down twice, Enter picks the second item
    vui_window *bw = vui_window_new("bar", 0, 0);
    VCHECK(bw != NULL);
    if (bw)
    {
        vui_widget *bar = vui_menubar(vui_root(bw));
        vui_widget *fb = vui_menubar_add(bar, "File", menu_items, 3, menu_done, NULL);
        VCHECK(vui_update(bw) == 0 && fb->w > 0);
        menu_picked = -1;
        vui_send(bw, WM_POINTER, fb->x + 3, fb->y + 3, 1);
        vui_send(bw, WM_POINTER, fb->x + 3, fb->y + 3, 0);
        vui_window *m = vui_menubar_menu();
        VCHECK(m != NULL && vui_update(m) == 0);
        if (m)
        {
            vui_key(m, 108);
            vui_key(m, 108);
            vui_key(m, VUI_KEY_ENTER);
            vui_window_close(m); // vui_run would: it is over the other windows
        }
        VCHECK(menu_picked == 1);
    }
    // M32b: a right click on a list row selects it and calls the context callback (not for the left button)
    vui_list_on_context(list, context_cb, NULL);
    vui_send(win, WM_POINTER, list->x + 10, list->y + 6, 2);
    vui_send(win, WM_POINTER, list->x + 10, list->y + 6, 0);
    VCHECK(context_count == 1 && vui_list_selected(list) >= 0);
    vui_send(win, WM_POINTER, list->x + 10, list->y + 6, 1);
    vui_send(win, WM_POINTER, list->x + 10, list->y + 6, 0);
    VCHECK(context_count == 1);
    // columns: the headings are no row, and a row's cells are read with a space between them
    vui_window *cw = vui_window_new("columns", 300, 0);
    if (cw)
    {
        static const struct vui_column columns[] = { { "Name", 0, false }, { "Size", 60, true } };
        char said[160];
        vui_widget *table = vui_list(vui_root(cw), 3, NULL, NULL);
        int plain = table->h;
        vui_list_columns(table, columns, 2);
        vui_list_add(table, "one\t1"), vui_list_add(table, "two\t2");
        VCHECK(vui_update(cw) == 0 && table->h > plain);
        vui_send(cw, WM_POINTER, table->x + 10, table->y + 6, 1);
        vui_send(cw, WM_POINTER, table->x + 10, table->y + 6, 0);
        VCHECK(vui_list_selected(table) == -1);
        vui_send(cw, WM_POINTER, table->x + 10, table->y + table->h - 1 - 18 - 6, 1); // the second of three rows
        vui_send(cw, WM_POINTER, table->x + 10, table->y + table->h - 1 - 18 - 6, 0);
        vui_describe(table, said, sizeof(said));
        VCHECK(vui_list_selected(table) == 1 && strncmp(said, "two 2", 5) == 0);
        vui_window_close(cw);
    }
    // M32b: tabs, a scroll area and a tooltip, in a window of their own
    vui_window *tw = vui_window_new("tabs", 0, 0);
    VCHECK(tw != NULL);
    if (tw)
    {
        vui_widget *troot = vui_root(tw);
        vui_widget *tabs = vui_tabs(troot);
        vui_widget *pa = vui_tabs_add(tabs, "One"), *pb = vui_tabs_add(tabs, "Two");
        vui_widget *la = vui_label(pa, "aaa"), *lb = vui_label(pb, "bbb");
        vui_widget *area = vui_scroll(troot, 40);
        for (int i = 0; i < 6; i++)
            vui_label(area, "row");
        vui_widget *tipped = vui_button(troot, "Tip", vui_click, NULL);
        vui_tooltip(tipped, "a tooltip");
        VCHECK(vui_update(tw) == 0);
        VCHECK(!(pa->flags & VUI_HIDDEN) && (pb->flags & VUI_HIDDEN) && la->w > 0 && lb->w == 0 && vui_tabs_selected(tabs) == 0);
        vui_tabs_select(tabs, 1);
        VCHECK(vui_update(tw) == 0 && (pa->flags & VUI_HIDDEN) && !(pb->flags & VUI_HIDDEN) && lb->w > 0 && vui_tabs_selected(tabs) == 1);
        VCHECK(vui_scroll_offset(area) == 0 && area->ph > area->parent->h);
        vui_send(tw, WM_SCROLL, -1, area->parent->x + 4, area->parent->y + 4); // the wheel down
        VCHECK(vui_update(tw) == 0 && vui_scroll_offset(area) > 0 && area->y < area->parent->y);
        for (int i = 0; i < 20; i++)
            vui_send(tw, WM_SCROLL, -1, area->parent->x + 4, area->parent->y + 4);
        VCHECK(vui_update(tw) == 0 && area->y + area->h == area->parent->y + area->parent->h); // stops at the end
        vui_send(tw, WM_POINTER, tipped->x + 3, tipped->y + 3, 0);
        VCHECK(vui_tooltip_shown(tw) == NULL); // not at once
        vui_timer(tw, 900, false, vui_stop_cb, NULL);
        VCHECK(vui_run(tw) == 0 && strcmp(vui_tooltip_shown(tw) ? vui_tooltip_shown(tw) : "", "a tooltip") == 0);
        vui_send(tw, WM_POINTER, 1, 1, 0); // the pointer moves off the button: it goes
        VCHECK(vui_tooltip_shown(tw) == NULL);
        char said[160]; // an icon in the place of the text, which stays its name and becomes its tooltip
        vui_button_icon(tipped, "up");
        vui_describe(tipped, said, sizeof(said));
        VCHECK(vui_update(tw) == 0 && tipped->pw == 31 && strcmp(tipped->tip, "Tip") == 0 && strncmp(said, "Tip", 3) == 0);
        int before = vui_clicks; // turned off: no click, and Tab passes it
        vui_focus(troot->first);
        vui_enable(tipped, false);
        vui_send(tw, WM_POINTER, tipped->x + 3, tipped->y + 3, 1), vui_send(tw, WM_POINTER, tipped->x + 3, tipped->y + 3, 0);
        vui_focus(tipped);
        vui_describe(tipped, said, sizeof(said));
        VCHECK(vui_clicks == before && !vui_has_focus(tipped) && strstr(said, "unavailable") != NULL);
        vui_enable(tipped, true);
        vui_send(tw, WM_POINTER, tipped->x + 3, tipped->y + 3, 1), vui_send(tw, WM_POINTER, tipped->x + 3, tipped->y + 3, 0);
        VCHECK(vui_clicks == before + 1);
        vui_window_close(tw);
    }
    // M32c: the scale: at 2 a 10x10 canvas shows as 20x20 pixels on the screen, and the pointer is halved
    {
        vui_window *sw = vui_window_new("scale", 0, 0);
        VCHECK(sw != NULL);
        if (sw)
        {
            int cw, ch;
            vui_widget *cv = vui_canvas(vui_root(sw), 10, 10, NULL, NULL);
            uint32_t *cp = vui_canvas_pixels(cv, &cw, &ch);
            for (int i = 0; i < 100; i++)
                cp[i] = 0x123499;
            char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
            char scale_home[] = "/tmp/schome";
            mkdir(scale_home, 0700);
            setenv("HOME", scale_home, 1);
            vui_scale_set(200);
            VCHECK(vui_scale() == 200 && vui_update(sw) == 0);
            long seen = 0;
            for (int i = 0; i < 20 && seen < 400; i++)
            {
                usleep(200000);
                seen = count_on_screen(0x123499);
            }
            if (seen != 400)
                bad++, printf("vui-client: scaled canvas: %ld pixels, expected 400\n", seen);
            vui_send(sw, WM_POINTER, (cv->x + 6) * 2, (cv->y + 6) * 2, 1); // the canvas gets (6, 6)
            // M37e: 150 %: each logical pixel 1.5 physical ones, so the canvas covers 15 x 15
            vui_scale_set(150);
            VCHECK(vui_scale() == 150 && vui_update(sw) == 0);
            seen = 0;
            for (int i = 0; i < 20 && seen != 225; i++)
            {
                usleep(200000);
                seen = count_on_screen(0x123499);
            }
            if (seen != 225)
                bad++, printf("vui-client: scaled canvas: %ld pixels, expected 225\n", seen);
            vui_window_screen_width(sw, 601); // the panel's way: 401 logical pixels are 601
            VCHECK(vui_update(sw) == 0 && vui_root(sw)->w == 401);
            vui_scale_set(1); // M32c's value still means 100 %
            VCHECK(vui_scale() == 100 && vui_update(sw) == 0);
            seen = 0;
            for (int i = 0; i < 20 && seen != 100; i++)
            {
                usleep(200000);
                seen = count_on_screen(0x123499);
            }
            if (seen != 100)
                bad++, printf("vui-client: scaled canvas: %ld pixels, expected 100\n", seen);
            vui_window_close(sw);
            if (old_home)
                setenv("HOME", old_home, 1);
            else
                unsetenv("HOME");
            free(old_home);
        }
    }
    // M37a: UI.md's widgets: the default button and a toggle that is on are ACCENT_ON, a slider moves by keys
    // shortcut: counts the theme's colours, not reference images (a wrong shape passes); add PNGs when the renderer changes
    vui_window *look = vui_window_new("vui look", 0, 0);
    if (look != NULL)
    {
        vui_widget *lr = vui_root(look);
        vui_button_set_default(vui_button(lr, "OK", NULL, NULL));
        vui_widget *toggle = vui_checkbox(lr, "Dark mode", true, NULL, NULL);
        vui_widget *slider = vui_slider(lr, 0, 100, 50, NULL, NULL);
        vui_update(look);
        usleep(300000);
        long on = count_on_screen(vel_theme_dark.accent_on); // the light one's too
        VCHECK(on > 400 && on < 4000);
        vui_focus(slider);
        vui_key(look, 106); // Right
        VCHECK(vui_slider_value(slider) == 55);
        vui_send(look, WM_POINTER, toggle->x + 2, toggle->y + 2, 1); // a click anywhere on the row flips it
        vui_send(look, WM_POINTER, toggle->x + 2, toggle->y + 2, 0);
        VCHECK(!vui_checkbox_checked(toggle));
        // M37b: the menubar's items go to wm; an item picked in the panel comes back as WM_MENU (c = 1)
        static const char *const look_items[] = { "Open", "Save" };
        look_pick = -1;
        vui_menubar_add(vui_menubar(lr), "File", look_items, 2, look_menu, NULL);
        vui_send(look, WM_MENU, 1, 0, 1);
        VCHECK(look_pick == 1);
        vui_window_close(look);
    }
    // M37e: dialogs by keys. Enter presses the default button, Esc presses Cancel, Tab goes from control to control in order
    {
        vui_window *mb = vui_message_box("keys", "first line\nsecond line");
        VCHECK(mb != NULL && vui_update(mb) == 0 && vui_root(mb)->first->ph > 2 * VUI_FONT_H);
        vui_key(mb, 28); // Enter: OK closes it
        look_pick = 0;
        vui_window *cf = vui_confirm("keys", "Sure?", "Erase", look_yes, NULL);
        vui_key(cf, 1); // Esc: Cancel
        VCHECK(look_pick == 0 && vui_modal_window() == NULL);
        cf = vui_confirm("keys", "Sure?", "Erase", look_yes, NULL);
        vui_update(cf);
        vui_key(cf, 28); // Enter: Cancel, the default
        VCHECK(look_pick == 0 && vui_modal_window() == NULL);
        cf = vui_confirm("keys", "Sure?", "Erase", look_yes, NULL);
        vui_update(cf);
        vui_key(cf, 15); // Tab and Enter: the action
        vui_key(cf, 28);
        VCHECK(look_pick == 7);
        vui_window *tw = vui_window_new("tab order", 0, 0);
        vui_widget *t1 = vui_textbox(vui_root(tw), 8), *t2 = vui_button(vui_root(tw), "Two", NULL, NULL),
                   *t3 = vui_checkbox(vui_root(tw), "Three", false, NULL, NULL);
        vui_update(tw);
        vui_focus(t1);
        vui_key(tw, 15);
        bool second = vui_has_focus(t2);
        vui_key(tw, 15);
        VCHECK(second && vui_has_focus(t3));
        vui_window_close(tw);
    }
    // M32c: the theme is saved (M37d: in ~/.config/vel/settings) and the window is drawn again
    setenv("HOME", "/tmp", 1);
    int before_theme = vui_presents(win);
    vui_theme_set("dark");
    char word[16] = "";
    vel_setting("theme", word, sizeof(word), "");
    VCHECK(vui_theme.bg == 0x24272D && strcmp(word, "dark") == 0 && vui_update(win) == 0 && vui_presents(win) == before_theme + 1);
    vui_theme_set("light");
    VCHECK(vui_theme.bg == 0xF7F8FA);
    // M39a: every script of the set has a font; Hebrew and Arabic go right to left, Latin left to right
    VCHECK(vui_text_covered("Příliš žluťoučký") && vui_text_covered("日本語のファイル") && vui_text_covered("مرحبا")
           && vui_text_covered("שלום") && vui_text_covered("नमस्ते") && vui_text_covered("Привет"));
    VCHECK(vui_text_x("ab", 0) < vui_text_x("ab", 1) && vui_text_x("\u05d0\u05d1", 0) > vui_text_x("\u05d0\u05d1", 2)
           && vui_text_x("\u0645\u0631", 0) > vui_text_x("\u0645\u0631", 2) && vui_text_width("日本") > vui_text_width("ab"));
    {
        vui_window *rw = vui_window_new("rtl", 0, 0);
        vui_widget *tb = vui_textbox(vui_root(rw), 20);
        vui_textbox_set_text(tb, "\u0645\u0631\u062d\u0628\u0627 abc");
        vui_label(vui_root(rw), "\u0645\u0631\u062d\u0628\u0627");
        VCHECK(vui_update(rw) == 0);
        vui_window_close(rw);
    }
    // M37e: the high-contrast palette
    vui_theme_set("contrast");
    VCHECK(vui_theme.bg == 0x000000 && vui_theme.fg == 0xFFFFFF && vui_palette()->dot == 0xFFFF00);
    printf(bad == 0 ? "vui-client: ok\n" : "vui-client: %d failed\n", bad);
    return bad != 0;
}

// M37d: the settings file (M32c's files move into it once) and passwd
static void test_settings(void)
{
    unlink("/tmp/mighome/.config/vel/settings"); // (a second run of the tests)
    rmdir("/tmp/mighome/.config/vel");
    mkdir("/tmp/mighome", 0700);
    mkdir("/tmp/mighome/.config", 0700);
    write_file("/tmp/mighome/.config/theme", "light\n");
    write_file("/tmp/mighome/.config/timezone", "UTC0\n");
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    setenv("HOME", "/tmp/mighome", 1);
    char theme[16], zone[16];
    vel_setting("theme", theme, sizeof(theme), "dark");
    vel_setting("timezone", zone, sizeof(zone), "");
    check(strcmp(theme, "light") == 0 && strcmp(zone, "UTC0") == 0 && access("/tmp/mighome/.config/theme", F_OK) != 0
          && access("/tmp/mighome/.config/vel/settings", R_OK) == 0, "settings: M32c's files move into ~/.config/vel/settings");
    vel_setting_set("key-delay", "300");
    vel_setting_set("theme", "dark");
    vel_setting("theme", theme, sizeof(theme), "");
    vel_setting("timezone", zone, sizeof(zone), "");
    check(vel_setting_int("key-delay", 0) == 300 && strcmp(theme, "dark") == 0 && strcmp(zone, "UTC0") == 0,
          "settings: a key is set, changed and kept beside the others");
    if (old_home)
        setenv("HOME", old_home, 1), free(old_home);
    else
        unsetenv("HOME");

    // passwd: the user changes their password (the current one first) and full name; root's copies are put back after
    static char shadow[4096], passwd_file[4096];
    char out[256];
    if (read_file("/etc/shadow", shadow, sizeof(shadow)) < 0 || read_file("/etc/passwd", passwd_file, sizeof(passwd_file)) < 0)
        return check(false, "passwd: /etc/shadow and /etc/passwd read");
    char *pw[] = { "/bin/passwd", NULL };
    capture_uid = 1000;
    capture_input = "wrong\nnew-pw\nnew-pw\n";
    int bad = run_capture(pw, out, sizeof(out));
    capture_input = "user\nnew-pw\nnew-pw\n";
    int good = run_capture(pw, out, sizeof(out));
    char *gecos[] = { "/bin/passwd", "-f", "Vel User", NULL };
    capture_input = NULL;
    int named = run_capture(gecos, out, sizeof(out));
    char *broken[] = { "/bin/passwd", "-f", "a:b", NULL };
    int refused = run_capture(broken, out, sizeof(out));
    capture_uid = -1;
    struct spwd *sp = getspnam("user");
    char hash[SHA512_CRYPT_MAX];
    bool changed = sp != NULL && sha512_crypt("new-pw", sp->sp_pwdp, hash) != NULL && strcmp(hash, sp->sp_pwdp) == 0;
    struct passwd *pwd = getpwnam("user");
    bool full = pwd != NULL && pwd->pw_gecos && strcmp(pwd->pw_gecos, "Vel User") == 0;
    struct stat st;
    check(!exited_with(bad, 0) && exited_with(good, 0) && changed, "passwd: the current password is needed, then the new one is stored hashed");
    check(exited_with(named, 0) && full && !exited_with(refused, 0), "passwd -f: the full name is stored, a colon is refused");
    check(stat("/etc/shadow", &st) == 0 && (st.st_mode & 07777) == 0600 && st.st_uid == 0, "passwd: /etc/shadow stays root's, 0600");
    write_file("/etc/shadow", shadow);
    write_file("/etc/passwd", passwd_file);
}

static void test_graphics(void)
{
    // shared memory: one buffer, the same pages in parent and child
    check(RAW1(SYS_SHM, 0) == -EINVAL && RAW1(SYS_SHM, (64ULL << 20) + 1) == -EINVAL, "shm: size 0 or over 64 MiB is EINVAL");
    int fd = RAW1(SYS_SHM, 8192);
    struct stat st;
    check(fd >= 0 && fstat(fd, &st) == 0 && st.st_size == 8192, "shm: fstat gives the size");
    check(mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EINVAL
          && mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 8192) == MAP_FAILED, "shm: only MAP_SHARED, only inside");
    volatile uint32_t *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check(p != MAP_FAILED && p[0] == 0 && p[2047] == 0, "shm: mmap MAP_SHARED, zeroed");
    if (p != MAP_FAILED)
    {
        int pid = fork();
        if (pid == 0)
        {
            p[0] = 0xC0FFEE; // not copy-on-write: the parent sees it
            p[2047] = 7;
            _exit(0);
        }
        waitpid(pid, NULL, 0);
        p[1] = 1;
        check(p[0] == 0xC0FFEE && p[2047] == 7 && mprotect((void *)p, 8192, PROT_READ | PROT_WRITE) == 0 && p[1] == 1,
              "shm: a forked child's writes reach the parent");
        munmap((void *)p, 8192);
    }
    close(fd);

    // nonblocking pipes (how wm talks to its clients)
    int fds[2];
    char buf[512] = { 0 };
    check(pipe2(fds, O_NONBLOCK) == 0 && read(fds[0], buf, 1) == -1 && errno == EAGAIN, "pipe2 O_NONBLOCK: empty read is EAGAIN");
    long total = 0, n;
    while ((n = write(fds[1], buf, sizeof(buf))) > 0)
        total += n;
    check(n == -1 && errno == EAGAIN && total == 65536, "O_NONBLOCK: a full pipe's write is EAGAIN, small writes whole; it holds 64 KiB");
    close(fds[0]);
    close(fds[1]);
    // the buffer grows with something in it that wraps around
    static unsigned char many[23000], back[23000];
    for (size_t i = 0; i < sizeof(many); i++)
        many[i] = (unsigned char)(i * 7 + i / 256);
    check(pipe(fds) == 0 && write(fds[1], many, 3000) == 3000 && read(fds[0], back, 2500) == 2500 && write(fds[1], many + 3000, 3000) == 3000
          && write(fds[1], many + 6000, 17000) == 17000 && read(fds[0], back + 2500, sizeof(back)) == 20500 && memcmp(many, back, sizeof(many)) == 0,
          "a pipe grows without losing or mixing up what is in it");
    close(fds[0]);
    close(fds[1]);
    check(pipe(fds) == 0 && fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0 && (fcntl(fds[0], F_GETFL) & O_NONBLOCK)
          && read(fds[0], buf, 1) == -1 && errno == EAGAIN, "fcntl F_SETFL O_NONBLOCK on a pipe");
    close(fds[0]);
    close(fds[1]);

    // poll sleeps until a pipe is ready (wm waits for its clients and /dev/input like this)
    struct pollfd pf[2];
    check(pipe(fds) == 0, "pipe for poll");
    pf[0] = (struct pollfd){ .fd = fds[0], .events = POLLIN };
    pf[1] = (struct pollfd){ .fd = fds[1], .events = POLLOUT };
    check(poll(pf, 2, 0) == 1 && pf[0].revents == 0 && pf[1].revents == POLLOUT, "poll: an empty pipe is writable, not readable");
    int pid = fork();
    if (pid == 0)
    {
        usleep(100000);
        write(fds[1], "x", 1);
        _exit(0);
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int r = poll(pf, 1, 5000);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    check(r == 1 && pf[0].revents == POLLIN && ms >= 50 && ms < 2000, "poll: sleeps until a pipe has data");
    waitpid(pid, NULL, 0);
    close(fds[1]);
    check(read(fds[0], buf, 1) == 1 && poll(pf, 1, 0) == 1 && (pf[0].revents & POLLHUP), "poll: POLLHUP once the writers are gone");
    close(fds[0]);
    fd = open("/dev/input", O_RDONLY);
    pf[0] = (struct pollfd){ .fd = fd, .events = POLLIN };
    check(fd >= 0 && poll(pf, 1, 50) == 0, "poll: /dev/input with nothing typed times out");
    close(fd);

    // the window server, with clients of ours and with an SDL program
    char out[256];
    char *wm[] = { "/bin/wm", "/bin/test", "--wm-client", "0", NULL };
    int status = run_capture(wm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-client: ok\n") == 0, "wm: a client's window shows on the screen");
    printf("%s", out);
    char *two[] = { "/bin/wm", "/bin/test", "--wm-client", "1", "+", "/bin/test", "--wm-client", "2", NULL };
    status = run_capture(two, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-client: ok\nwm-client: ok\n") == 0, "wm: two windows side by side");
    printf("%s", out);
    char *mode[] = { "/bin/wm", "/bin/test", "--wm-mode", NULL };
    status = run_capture(mode, out, sizeof(out));
    char after[48];
    usleep(300000); // the kernel puts the boot mode back when wm closes the screen
    read_fbmode(after, sizeof(after));
    check(exited_with(status, 0) && strcmp(out, "wm-mode: ok\n") == 0 && strncmp(after, "1024x768 ", 9) != 0,
          "wm: a smaller screen mode (virtio-gpu), and the boot mode back when wm ends");
    printf("%s", out);
    char *twoin[] = { "/bin/wm", "/bin/test", "--wm-two", NULL };
    status = run_capture(twoin, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-two: ok\n") == 0, "wm: a program opens a second window (descriptors over AF_UNIX)");
    char *childwm[] = { "/bin/wm", "/bin/test", "--wm-child", NULL };
    status = run_capture(childwm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-child: ok\n") == 0, "wm: a program started from a terminal gets its own window, not the terminal's");
    if (strcmp(out, "wm-child: ok\n") != 0)
        printf("%s", out);
    char *killwm[] = { "/bin/wm", "/bin/test", "--wm-kill", NULL };
    status = run_capture(killwm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-kill: ok\n") == 0, "wm: the panel's Force quit kills a program, also one that opened its window itself, and its window goes (WM_REQ_KILL); never the panel");
    printf("%s", out);
    printf("%s", out);
    char *menuwm[] = { "/bin/wm", "/bin/test", "--wm-menu", NULL };
    status = run_capture(menuwm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-menu: ok\n") == 0, "wm: a window a program opened itself gets its menu picks from the panel, and is told a log out from its close box");
    printf("%s", out);
    char *old_home = strdup(getenv("HOME") ? getenv("HOME") : "/");
    mkdir("/tmp/zonehome", 0700);
    setenv("HOME", "/tmp/zonehome", 1);
    vel_setting_set("timezone", "EST5EDT,M3.2.0,M11.1.0");
    char *zonewm[] = { "/bin/wm", "/bin/test", "--wm-zone", NULL };
    status = run_capture(zonewm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-zone: ok\n") == 0, "the time zone in the settings: what wm starts has it, a window that is open gets a new one; a close callback knows a log out");
    printf("%s", out);
    unlink("/tmp/zonehome/.config/vel/settings"), rmdir("/tmp/zonehome/.config/vel"), rmdir("/tmp/zonehome/.config"), rmdir("/tmp/zonehome");
    setenv("HOME", old_home, 1);
    free(old_home);
    char *spawnwm[] = { "/bin/wm", "/bin/test", "--wm-spawn", NULL };
    status = run_capture(spawnwm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-spawn: ok\n") == 0, "wm: starts a program with a long path with spaces, and a folder opens in Files");
    if (strcmp(out, "wm-spawn: ok\n") != 0)
        printf("%s", out);
    char *max[] = { "/bin/wm", "/bin/test", "--wm-max", NULL };
    status = run_capture(max, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-max: ok\n") == 0, "wm: a window can ask to be maximized and restored (WM_RESIZE)");
    printf("%s", out);
    char *imewm[] = { "/bin/wm", "/bin/test", "--wm-ime", "+", "/bin/ime", NULL };
    status = run_capture(imewm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-ime: ok\n") == 0,
          "wm: the input method: pinyin as pre-edit text, committed by Space; a character by its code; Ctrl+Space off");
    printf("%s", out);
    char *lockwm[] = { "/bin/wm", "/bin/test", "--wm-lock", NULL };
    status = run_capture(lockwm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-lock: ok\n") == 0, "wm: Ctrl+Alt+L locks, only the right password unlocks (/bin/lock)");
    printf("%s", out);
    mkdir("/tmp/lockhome", 0700);
    setenv("HOME", "/tmp/lockhome", 1);
    vel_setting_set("lock-idle", "2");
    char *idlewm[] = { "/bin/wm", "/bin/test", "--wm-idle", NULL };
    status = run_capture(idlewm, out, sizeof(out));
    unsetenv("HOME");
    check(exited_with(status, 0) && strcmp(out, "wm-idle: ok\n") == 0, "wm: the screen locks after the idle time in the settings (lock-idle)");
    printf("%s", out);
    mkdir("/tmp/confhome", 0700);
    setenv("HOME", "/tmp/confhome", 1);
    vel_setting_set("wallpaper", "123456");
    vel_setting_set("wallpaper-image", ""); // (a second run of the tests)
    FILE *conf = fopen("/tmp/confhome/.config/autostart", "w");
    if (conf)
        fputs("# a comment\n/bin/test --autostarted\n", conf), fclose(conf);
    setenv("HOME", "/tmp/confhome", 1);
    char *confwm[] = { "/bin/wm", "/bin/test", "--wm-conf", NULL };
    status = run_capture(confwm, out, sizeof(out));
    unsetenv("HOME");
    check(exited_with(status, 0) && strcmp(out, "wm-conf: ok\n") == 0, "wm: the desktop has the colour in the settings; ~/.config/autostart programs start");
    printf("%s", out);
    // a picture over the colour: a 2x2 PPM covers the screen with its one colour
    FILE *pic = fopen("/tmp/confhome/pic.ppm", "w");
    if (pic)
    {
        fputs("P6\n2 2\n255\n", pic);
        for (int i = 0; i < 4; i++)
            fwrite("\x65\x43\x21", 1, 3, pic);
        fclose(pic);
    }
    setenv("HOME", "/tmp/confhome", 1);
    vel_setting_set("wallpaper-image", "/tmp/confhome/pic.ppm");
    char *picwm[] = { "/bin/wm", "/bin/test", "--wm-pic", NULL };
    status = run_capture(picwm, out, sizeof(out));
    unsetenv("HOME");
    check(exited_with(status, 0) && strcmp(out, "wm-conf: ok\n") == 0, "wm: the desktop shows the picture named in the settings");
    printf("%s", out);
    unlink(DESK_CRASHED);
    setenv("HOME", "/tmp/confhome", 1);
    char *deskwm[] = { "/bin/wm", "/bin/test", "--wm-desk-seen", "+", "/bin/test", "--wm-desk", NULL };
    status = run_capture(deskwm, out, sizeof(out));
    unsetenv("HOME");
    unlink(DESK_CRASHED);
    check(exited_with(status, 0) && strstr(out, "wm-desk: ok\n") != NULL, "wm: a desktop program draws the wallpaper, is started again after a crash, follows the screen's size, and does not keep wm going");
    printf("%s", out);
    char *desktop[] = { "/bin/wm", "/bin/test", "--wm-desktop", NULL };
    status = run_capture(desktop, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-desktop: ok\n") == 0, "wm: the desktop's window is under the others, gets the clicks and drops beside them, and the keys until Alt+Tab; Alt+F4 leaves it");
    printf("%s", out);
    char *barwm[] = { "/bin/wm", "/bin/test", "--wm-toolbar", NULL };
    status = run_capture(barwm, out, sizeof(out));
    printf("%s", out);
    check(exited_with(status, 0) && strcmp(out, "wm-toolbar: ok\n") == 0, "wm: a toolbar in the place of the title bar drags and maximizes the window, and has the close control and its own button");
    char *dndwm[] = { "/bin/wm", "/bin/test", "--wm-dnd", NULL };
    status = run_capture(dndwm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-dnd: ok\n") == 0, "wm: a drag drops on another window, its own or the dock; the arrows with Super and a drag to an edge fill half of the screen; a popup is at the pointer and closes on a click elsewhere or Escape, one that fills the screen is under the dock; the focused window has UI.md's title bar");
    printf("%s", out);
    char *bannerwm[] = { "/bin/wm", "/bin/test", "--wm-banner", NULL };
    status = run_capture(bannerwm, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-banner: ok\n") == 0, "wm: the panel's notifications are under its right end, get the clicks there, and stay after one elsewhere");
    printf("%s", out);
    char *welcome[] = { "/bin/wm", "/bin/welcome", "--selftest", NULL };
    status = run_capture(welcome, out, sizeof(out));
    fputs(out, stdout);
    check(exited_with(status, 0) && strstr(out, "welcome-selftest: ok\n") != NULL, "Welcome assistant: no text cut off, and the account page takes only a good name and matching passwords");
    // a new user (M61b): the account, its home and its first settings
    char newbie[16] = "newbie", home[80]; // make test runs this twice on one disk
    for (int i = 2; getpwnam(newbie) != NULL; i++)
        snprintf(newbie, sizeof(newbie), "newbie%d", i);
    char *adduser[] = { "/bin/passwd", "-a", newbie, NULL };
    capture_input = "pw-of-newbie\npw-of-newbie\n";
    status = run_capture(adduser, out, sizeof(out));
    int twice = run_capture(adduser, out, sizeof(out));
    capture_input = NULL;
    struct stat nh, ns;
    struct passwd *np = getpwnam(newbie);
    snprintf(home, sizeof(home), "/home/%s", newbie);
    check(exited_with(status, 0) && !exited_with(twice, 0) && np && np->pw_uid > 1000 && stat(home, &nh) == 0 && nh.st_uid == np->pw_uid && (nh.st_mode & 0777) == 0700
              && stat(strcat(home, "/.config/vel/settings"), &ns) == 0 && ns.st_uid == np->pw_uid,
          "passwd -a: a new user with a home and settings of their own; a taken name is refused");
    char *readerwm[] = { "/bin/wm", "/bin/test", "--wm-reader", NULL };
    status = run_capture(readerwm, out, sizeof(out));
    fputs(out, stdout);
    check(exited_with(status, 0) && strstr(out, "wm-reader: ok\n") != NULL, "screen reader: each widget has a name and a role; the focus, keys and changes are said, a password never");
    char *espeak[] = { "/bin/dash", "-c", "/usr/bin/espeak-ng -v cs --stdout ahoj | /usr/bin/wc -c", NULL };
    status = run_capture(espeak, out, sizeof(out));
    check(exited_with(status, 0) && atoi(out) > 8000, "espeak-ng: Czech speech as a WAV");

    char *vui[] = { "/bin/wm", "/bin/test", "--vui-client", NULL };
    status = run_capture(vui, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "vui-client: ok\n") == 0, "libvui: a click, typed keys, Tab and only the changed rows presented");
    printf("%s", out);
    // M37d: the Editor opens three files in tabs, colours C, finds text and undoes past a paste (it checks itself)
    write_file("/tmp/e1.txt", "first file\n");
    write_file("/tmp/e2.txt", "second file\n");
    write_file("/tmp/hello.c", "#include <stdio.h>\nint main(void)\n{\n    printf(\"hello\\n\");\n    return 0;\n}\n");
    static const struct { const char *lang, *want, *plurals; } langs[] = { // M63
        { "C.UTF-8", "settings-selftest: ok, Display, sidebar on the left\n", "Save changes to 1 file?|Save changes to 2 files?|Save changes to 5 files?\n" },
        { "cs_CZ.UTF-8", "settings-selftest: ok, Obrazovka, sidebar on the left\n", "Uložit změny v 1 souboru?|Uložit změny ve 2 souborech?|Uložit změny v 5 souborech?\n" },
        // no texts of its own: English, in a layout mirrored for a right-to-left language
        { "ar_EG.UTF-8", "settings-selftest: ok, Display, sidebar on the right\n", "Save changes to 1 file?|Save changes to 2 files?|Save changes to 5 files?\n" } };
    bool no_key = access("/run/ssh-fingerprint", F_OK) != 0; // the longest text on the Sharing page
    if (no_key)
        write_file("/run/ssh-fingerprint", "Fingerprint: SHA256:WmWmWmWmWmWmWmWmWmWmWmWmWmWmWmWmWmWmWmWmWmW\n");
    for (int i = 0; i < 3; i++)
    {
        char *setwm[] = { "/bin/wm", "/bin/settings", "--selftest", NULL }, *plurals[] = { "/bin/test", "--plurals", NULL };
        setenv("LANG", langs[i].lang, 1);
        status = run_capture(setwm, out, sizeof(out));
        bool ok = exited_with(status, 0) && strstr(out, langs[i].want) != NULL;
        if (!ok)
            fputs(out, stdout);
        check(ok, "settings: no text cut off, in English, Czech and mirrored for a right-to-left language");
        status = run_capture(plurals, out, sizeof(out));
        check(exited_with(status, 0) && strcmp(out, langs[i].plurals) == 0, "translations: the plural forms of English and Czech, and English for a language without texts");
    }
    unsetenv("LANG");
    if (no_key)
        unlink("/run/ssh-fingerprint");

    char *viewwm[] = { "/bin/wm", "/bin/view", "--selftest", "/tmp/pics/a.png", NULL };
    works("mkdir -p /tmp/pics; cp /usr/share/images/gradient.png /tmp/pics/a.png; cp /tmp/pics/a.png /tmp/pics/b.PNG; echo no > /tmp/pics/c.jpg; echo no > /tmp/pics/n.txt");
    status = run_capture(viewwm, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "view-selftest: ok\n") != NULL, "view: the folder's pictures in turn, zoom at the pointer, dragging, averages when smaller");
    if (strstr(out, "view-selftest: ok\n") == NULL)
        printf("%s", out);
    works("rm -r /tmp/pics");

    char *editwm[] = { "/bin/wm", "/bin/edit", "--selftest", "/tmp/e1.txt", "/tmp/e2.txt", "/tmp/hello.c", NULL };
    status = run_capture(editwm, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "edit-selftest: ok\n") != NULL, "edit: three files in tabs, C colours, find, replace, long lines on several rows, undo past a paste, cut and paste");
    printf("%s", out);
    // M37f: the new apps check themselves under wm
    {
        char *paint[] = { "/bin/wm", "/bin/paint", "--selftest", NULL };
        status = run_capture(paint, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "paint-selftest: ok\n") != NULL, "paint: strokes without gaps, a marker that covers once, the eraser, colours, undo and redo");
        printf("%s", out);
        char *calc[] = { "/bin/wm", "/bin/calc", "--selftest", NULL };
        status = run_capture(calc, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "calc-selftest: ok\n") != NULL, "calc: precedence, brackets, powers, roots, functions, errors; = again repeats the last operation; the scientific keypad fits");
        printf("%s", out);
        char *timer[] = { "/bin/wm", "/bin/timer", "--selftest", NULL };
        sh("mkdir -p /tmp/timerhome");
        char *was_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
        setenv("HOME", "/tmp/timerhome", 1);
        status = run_capture(timer, out, sizeof(out));
        was_home ? setenv("HOME", was_home, 1) : unsetenv("HOME");
        free(was_home);
        sh("rm -rf /tmp/timerhome");
        check(exited_with(status, 0) && strstr(out, "timer-selftest: ok\n") != NULL, "timer: lengths typed and remembered, five at once, pause, ringing; closing it minimizes it while one runs, and a log out asks");
        printf("%s", out);
        char *cal[] = { "/bin/wm", "/bin/calendar", "--selftest", NULL };
        sh("mkdir -p /tmp/calhome");
        was_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
        setenv("HOME", "/tmp/calhome", 1);
        status = run_capture(cal, out, sizeof(out));
        was_home ? setenv("HOME", was_home, 1) : unsetenv("HOME");
        free(was_home);
        sh("rm -rf /tmp/calhome");
        check(exited_with(status, 0) && strstr(out, "calendar-selftest: ok\n") != NULL, "calendar: weekdays, leap years, moving across months; events that repeat, their file, adding, changing and deleting one; mktime");
        printf("%s", out);
        char *store[] = { "/bin/wm", "/bin/store", "--selftest", NULL };
        status = run_capture(store, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "store-selftest: ok\n") != NULL, "store: what is installed, what has another version, the search, and only the buttons that can work");
        printf("%s", out);
        char *logs[] = { "/bin/wm", "/bin/logs", "--selftest", NULL };
        status = run_capture(logs, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "logs-selftest: ok\n") != NULL, "logs: the kernel log from /dev/kmsg, filtered");
        mkdir("/tmp/du", 0755);
        mkdir("/tmp/du/sub", 0755);
        char big[9000];
        memset(big, 'x', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        write_file("/tmp/du/big", big);
        write_file("/tmp/du/sub/small", "tiny\n");
        char *du[] = { "/bin/diskuse", "--selftest", "/tmp/du", NULL };
        status = run_capture(du, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "diskuse-selftest: ok\n") != NULL, "diskuse: folders summed, largest first");
        mkdir("/tmp/arcsrc", 0755);
        write_file("/tmp/arcsrc/inside.txt", "packed\n");
        sh("rm -rf /tmp/pack"); // from the first pass
        char *pack[] = { "/usr/bin/tar", "--zstd", "-cf", "/tmp/pack.tar.zst", "-C", "/tmp", "arcsrc", NULL };
        char *arc[] = { "/bin/wm", "/bin/archive", "--selftest", "/tmp/pack.tar.zst", NULL };
        bool packed = exited_with(run_capture(pack, out, sizeof(out)), 0);
        status = run_capture(arc, out, sizeof(out));
        char unpacked[32] = "";
        int ufd = open("/tmp/pack/arcsrc/inside.txt", O_RDONLY);
        if (ufd >= 0)
            unpacked[read(ufd, unpacked, sizeof(unpacked) - 1) > 0 ? 7 : 0] = '\0', close(ufd);
        check(packed && exited_with(status, 0) && strstr(out, "archive-selftest: 2 entries, extract 0, into /tmp/pack\n") != NULL
              && strcmp(unpacked, "packed\n") == 0 && strcmp(vui_association("/x/a.tar.zst"), "archive") == 0,
              "archive: a .tar.zst listed and extracted, and the file manager opens it there");
        printf("%s", out);
        // ZIP archives as others make them: a name in UTF-8, a path that leads out of the folder, and a password
        sh("rm -rf /tmp/zip && mkdir /tmp/zip && cd /tmp/zip && python3 -c '"
           "import zipfile, io\n"
           "z = zipfile.ZipFile(\"good.zip\", \"w\", zipfile.ZIP_DEFLATED); z.writestr(\"sub/P\u0159\u00edli\u0161.txt\", \"packed\"); z.close()\n"
           "z = zipfile.ZipFile(\"evil.zip\", \"w\"); z.writestr(\"../out.txt\", \"x\"); z.close()\n"
           "b = io.BytesIO(); z = zipfile.ZipFile(b, \"w\"); z.writestr(\"secret.txt\", \"0123456789abcdef\"); z.close(); b = bytearray(b.getvalue())\n"
           "b[6] |= 1; b[b.index(b\"PK\\x01\\x02\") + 8] |= 1; open(\"locked.zip\", \"wb\").write(b)'");
        char *zip[] = { "/bin/wm", "/bin/archive", "--selftest", "/tmp/zip/good.zip", NULL };
        status = run_capture(zip, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "archive-selftest: 1 entries, extract 0, into /tmp/zip/good\n") != NULL
              && access("/tmp/zip/good/sub/P\u0159\u00edli\u0161.txt", F_OK) == 0, "archive: a ZIP archive listed and extracted, its names in UTF-8");
        printf("%s", out);
        char *evil[] = { "/bin/archive", "--extract", "/tmp/zip/evil.zip", NULL }, *secret[] = { "/bin/dash", "-c", "/bin/archive --extract /tmp/zip/locked.zip 2>&1", NULL };
        status = run_capture(evil, out, sizeof(out));
        check(exited_with(status, 1) && access("/tmp/zip/out.txt", F_OK) != 0 && access("/tmp/zip/evil", F_OK) != 0, "archive: a ZIP archive can't write outside its folder");
        printf("%s", out);
        status = run_capture(secret, out, sizeof(out));
        check(exited_with(status, 1) && strstr(out, "has a password") != NULL && access("/tmp/zip/locked", F_OK) != 0, "archive: one with a password says so");
        printf("%s", out);
        mkdir("/tmp/thumbs", 0755);
        char *cpimg[] = { "/usr/bin/cp", "/usr/share/images/gradient.png", "/tmp/thumbs/good.png", NULL };
        run_capture(cpimg, out, sizeof(out));
        write_file("/tmp/thumbs/bad.png", "this is not a png at all");
        write_file("/tmp/thumbs/\u65e5\u672c\u8a9e.txt", "M39a\n");
        sh("mkdir -p /tmp/thumbs/.config/vsvc /tmp/thumbs-backup/2027-01-15-080000 && echo back > /tmp/thumbs-backup/2027-01-15-080000/lost.txt");
        write_file("/tmp/thumbs/.config/vsvc/backup", "command=/bin/backup /tmp/thumbs-backup\nevery=1h\n");
        char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
        sh("mkdir -p /tmp/dockhome; rm -f /var/cache/vupdate-check/result"); // the first run's update tests left it: the panel would tell of an update
        setenv("HOME", "/tmp/dockhome", 1);
        char *docktest[] = { "/bin/wm", "/bin/panel", "--selftest", NULL };
        status = run_capture(docktest, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "panel-selftest: ok\n") != NULL, "dock: tiles dragged along it change places, off it they are unpinned, but not on the desktop, apps dropped on it are pinned, a mark shows where; a long path stays whole");
        printf("%s", out);
        old_home ? setenv("HOME", old_home, 1) : unsetenv("HOME");
        free(old_home);
        sh("rm -rf /tmp/dockhome");
        char *files[] = { "/bin/wm", "/bin/files", "--selftest", "/tmp/thumbs", NULL };
        status = run_capture(files, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "files-selftest: ok\n") != NULL, "files: a thumbnail from the sandboxed child, none for a bad image, places, names suggested for a typed path, favorite folders added, removed, renamed and deleted, a net over rows and tiles, a Japanese name, a file back from the backup; copies, moves and taken names, a selection, a name with spaces opened; the programs in Applications, and a bundle dropped there installed");
        printf("%s", out);
        old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
        sh("rm -rf /tmp/deskhome; mkdir -p /tmp/deskhome");
        setenv("HOME", "/tmp/deskhome", 1);
        char *deskicons[] = { "/bin/wm", "/bin/files", "--desktop", "--selftest", "+", "/bin/files", "--desktop-wait", NULL };
        status = run_capture(deskicons, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "desktop-selftest: ok\n") != NULL, "desktop: icons keep their cells when others come, go and are renamed; a net selects them; dragged to another, into a folder, from elsewhere, to the trash; a smaller screen, and more than fit; apps dropped there become links to them");
        printf("%s", out);
        old_home ? setenv("HOME", old_home, 1) : unsetenv("HOME");
        free(old_home);
        sh("rm -rf /tmp/deskhome");
        char *term[] = { "/bin/wm", "/bin/term", "--selftest", NULL };
        status = run_capture(term, out, sizeof(out));
        check(exited_with(status, 0) && strstr(out, "term-selftest: ok\n") != NULL, "term: two tabs, find in each, a profile's colours, Japanese kept for drawing");
        printf("%s", out);
    }
    char *sdlime[] = { "/bin/wm", "sdltest", "--ime", "+", "/bin/ime", NULL };
    status = run_capture(sdlime, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "sdltest-ime: ok\n") == 0, "SDL: pinyin through the input method as text editing and input");
    printf("%s", out);
    char *sdl[] = { "/bin/wm", "sdltest", NULL };
    status = run_capture(sdl, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "sdltest: ok\n") == 0, "SDL: a window through the SDL port's renderer, and sound");
    printf("%s", out);
}

// ---- M24: audio ----

// ms since t0, by CLOCK_MONOTONIC
static long ms_since(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (t1.tv_sec - t0->tv_sec) * 1000 + (t1.tv_nsec - t0->tv_nsec) / 1000000;
}

// /dev/dsp: the first sound card, 48 kHz 16-bit stereo. QEMU records it to a wav file (Makefile)
static void test_audio(void)
{
    static int16_t tone[24000]; // 6000 frames, 125 ms of a 375 Hz square wave
    for (int i = 0; i < 24000; i++)
        tone[i] = i / 2 % 128 < 64 ? 6000 : -6000;
    struct stat st;
    check(stat("/dev/dsp", &st) == 0 && S_ISCHR(st.st_mode) && (st.st_mode & 07777) == 0600 && st.st_uid == 0,
          "/dev/dsp is root's, 0600");

    // nonblocking: fills the ring (8 periods of 4 KiB), then EAGAIN; first the last program's sound plays out
    usleep(250000);
    int fd = open("/dev/dsp", O_WRONLY | O_NONBLOCK);
    long total = 0, n;
    while (fd >= 0 && (n = write(fd, tone, 4096)) > 0)
        total += n;
    check(fd >= 0 && n == -1 && errno == EAGAIN && total >= 7 * 4096 && total < 16 * 4096,
          "/dev/dsp O_NONBLOCK: writes until the ring is full, then EAGAIN");
    check(write(fd, (void *)8, 4096) == -1 && errno == EFAULT, "/dev/dsp: a bad buffer is EFAULT");
    close(fd);

    // blocking: a second of sound takes about a second, less the ring's 171 ms played ahead
    fd = open("/dev/dsp", O_WRONLY);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    total = 0;
    for (int i = 0; i < 8 && fd >= 0; i++)
        total += write(fd, tone, sizeof(tone));
    long ms = ms_since(&t0);
    check(total == 8 * (long)sizeof(tone) && ms >= 600 && ms < 5000, "/dev/dsp: writes wait for the card to play");
    close(fd);

    // a signal ends a write that waits (Ctrl-C stops a player)
    int pid = fork();
    if (pid == 0)
    {
        fd = open("/dev/dsp", O_WRONLY);
        for (;;)
            write(fd, tone, sizeof(tone));
    }
    usleep(200000);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    kill(pid, SIGINT);
    int status;
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGINT) && ms_since(&t0) < 1000, "/dev/dsp: a signal ends a waiting write");
}

// n clients of soundd each play 8 x 125 ms; the milliseconds they take, or -1 if one failed
static long soundd_clients(const int16_t *tone, int n, uint32_t rate)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int kids[2];
    for (int k = 0; k < n; k++)
    {
        kids[k] = fork();
        if (kids[k] == 0)
        {
            int fd = sound_connect();
            if (fd < 0 || sound_control(fd, SOUND_CLIENT_VOLUME, k ? 50 : 100) < 0 || (rate != 48000 && sound_control(fd, SOUND_RATE, rate) < 0))
                _exit(1);
            uint32_t header[2] = { SOUND_PCM, 48000 };
            for (int i = 0; i < 8; i++)
                if (write(fd, header, 8) != 8 || write(fd, tone, 48000) != 48000)
                    _exit(1);
            _exit(0);
        }
    }
    int ok = 1;
    for (int k = 0; k < n; k++)
    {
        int status;
        waitpid(kids[k], &status, 0);
        ok &= exited_with(status, 0);
    }
    return ok ? ms_since(&t0) : -1;
}

// the sound server (M32a): the streams of two clients are mixed, not interleaved
static void test_soundd(void)
{
    static int16_t tone[24000]; // 125 ms
    for (int i = 0; i < 24000; i++)
        tone[i] = i / 2 % 128 < 64 ? 6000 : -6000;
    unlink(SOUND_SOCKET);
    int srv = fork();
    if (srv == 0)
    {
        execl("/bin/soundd", "soundd", (char *)NULL);
        _exit(127);
    }
    int ctl = -1;
    for (int i = 0; i < 50 && (ctl = sound_connect()) < 0; i++)
        usleep(100000);
    check(ctl >= 0, "soundd: listens on /tmp/sound");

    // two clients playing a second each at once take about as long as one (interleaved, twice as long; the limit is 1.6 times)
    long one = soundd_clients(tone, 1, 48000), two = soundd_clients(tone, 2, 48000);
    long half = soundd_clients(tone, 1, 24000); // the same bytes at half the rate make twice the frames
    check(one >= 300 && two >= 0 && two < one * 16 / 10, "soundd: two clients play at once, mixed");
    check(one >= 300 && half > one * 16 / 10 && half < one * 34 / 10, "soundd: a client at 24 kHz is resampled to the card's rate");

    // a bad frame ends the connection; the server and the master volume are unharmed
    int bad = sound_connect();
    uint32_t junk[2] = { 99, 0 };
    char c;
    check(bad >= 0 && write(bad, junk, 8) == 8 && read(bad, &c, 1) == 0, "soundd: a frame of an unknown type ends the connection");
    close(bad);
    check(sound_control(ctl, SOUND_MASTER_VOLUME, 50) == 0 && sound_control(ctl, SOUND_MASTER_VOLUME, 100) == 0 && kill(srv, 0) == 0,
          "soundd: sets the master volume");
    uint32_t now = 0; // ctl's frames are handled once it has an answer; before that its 100 could come after the 40
    check(sound_control(ctl, SOUND_GET_MASTER, 0) == 0 && read(ctl, &now, 4) == 4 && now == 100, "soundd: the volume just set");
    int q40 = sound_set_master(40), q100 = sound_set_master(100);
    check(q40 == 40 && q100 == 100,
          "soundd: answers a query of the master volume");
    close(ctl);
    kill(srv, SIGTERM);
    waitpid(srv, NULL, 0);
    unlink(SOUND_SOCKET);
}

// the PNG writer of wm's screenshots (M32c): the layout of a 3x2 file (the decoder check was done on the host)
static void test_png(void)
{
    static const uint32_t px[6] = { 0xFF0000, 0x00FF00, 0x0000FF, 1, 2, 3 };
    struct stat st;
    uint8_t file[128];
    check(png_write("/tmp/t.png", px, 3, 2) == 0 && stat("/tmp/t.png", &st) == 0 && st.st_size == 88, "png: a 3x2 picture is 88 bytes");
    int fd = open("/tmp/t.png", O_RDONLY);
    long n = fd >= 0 ? read(fd, file, sizeof(file)) : 0;
    check(n == 88 && memcmp(file, "\x89PNG\r\n\x1a\n", 8) == 0 && memcmp(file + 12, "IHDR", 4) == 0 && file[19] == 3 && file[23] == 2
              && memcmp(file + 80, "IEND", 4) == 0 && file[8 + 25 + 8 + 2 + 5 + 1] == 0xFF && file[8 + 25 + 8 + 2 + 5 + 3] == 0,
          "png: signature, IHDR, the first pixel, IEND");
    close(fd);
    unlink("/tmp/t.png");
}

// a child that blocks reading a pipe nobody writes to; *unblock_fd lets it go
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
    usleep(50000); // give an ignored signal the chance to do something wrong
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
    check(signal(SIGKILL, SIG_IGN) == SIG_ERR && errno == EINVAL, "SIGKILL can't be ignored");

    pid = fork();
    if (pid == 0)
    {
        sleep(60);
        _exit(0);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGKILL), "a signal cuts a sleep short");
}

// /proc/PID/status's State letter, or '?'
static char proc_state(int pid)
{
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    int fd = open(path, O_RDONLY);
    long n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
    if (fd >= 0)
        close(fd);
    if (n <= 0)
        return '?';
    buf[n] = '\0';
    char *s = strstr(buf, "State:\t");
    return s != NULL ? s[7] : '?';
}

// M45a: stopped processes, SIGCONT, waitpid's WUNTRACED and WCONTINUED, and the shell's jobs on a pty
static int pty_expect(int m, char *acc, size_t size, size_t *len, const char *want);
static void test_jobs(void)
{
    int status = 0;
    int pid = fork();
    if (pid == 0)
    {
        for (;;)
            pause();
    }
    check(kill(pid, SIGSTOP) == 0 && waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status)
          && WSTOPSIG(status) == SIGSTOP, "SIGSTOP stops a process; waitpid(WUNTRACED) reports it");
    check(proc_state(pid) == 'T', "/proc shows a stopped process as T");
    check(waitpid(pid, &status, WNOHANG | WUNTRACED) == 0, "a stop is reported once");
    check(kill(pid, SIGCONT) == 0 && waitpid(pid, &status, WCONTINUED) == pid && WIFCONTINUED(status),
          "SIGCONT continues it; waitpid(WCONTINUED) reports it");
    check(proc_state(pid) == 'R', "and it runs again");
    kill(pid, SIGTSTP);
    check(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTSTP,
          "SIGTSTP's default action stops");
    check(kill(pid, SIGKILL) == 0 && waitpid(pid, &status, 0) == pid && killed_by(status, SIGKILL),
          "SIGKILL ends a stopped process");

    // the shell on a pty: sleep 100, Ctrl-Z, jobs, bg, fg, Ctrl-C
    static char acc[8192];
    size_t len = 0;
    acc[0] = '\0';
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    char *name = m >= 0 && grantpt(m) == 0 && unlockpt(m) == 0 ? ptsname(m) : NULL;
    if (name == NULL)
    {
        check(0, "a pty for the shell");
        return;
    }
    int sh = fork();
    if (sh == 0)
    {
        setsid();
        int s = open(name, O_RDWR);
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        close(s);
        close(m);
        execl("/bin/sh", "sh", (char *)NULL);
        _exit(12);
    }
    int ok = pty_expect(m, acc, sizeof(acc), &len, "$ ");
    write(m, "sleep 100\r", 10);
    usleep(300000);
    write(m, "\x1a", 1); // Ctrl-Z
    ok = ok && pty_expect(m, acc, sizeof(acc), &len, "[1] + SIGTSTP");
    check(ok, "Ctrl-Z stops the shell's foreground job");
    len = 0;
    acc[0] = '\0';
    write(m, "jobs\r", 5);
    check(pty_expect(m, acc, sizeof(acc), &len, "[1] + SIGTSTP"), "jobs lists it as stopped");
    write(m, "bg\r", 3);
    check(pty_expect(m, acc, sizeof(acc), &len, "[1] sleep 100"), "bg continues it in the background");
    len = 0;
    acc[0] = '\0';
    write(m, "jobs\r", 5);
    check(pty_expect(m, acc, sizeof(acc), &len, "[1] + Running"), "jobs lists it as running");
    write(m, "fg\r", 3);
    ok = pty_expect(m, acc, sizeof(acc), &len, "fg\r\nsleep 100\r\n");
    usleep(300000);
    write(m, "\x03", 1); // Ctrl-C ends it in the foreground
    ok = ok && pty_expect(m, acc, sizeof(acc), &len, "^C");
    write(m, "jobs\r", 5);
    write(m, "echo end\r", 9);
    ok = ok && pty_expect(m, acc, sizeof(acc), &len, "end\r\n");
    char *after = strstr(acc, "^C");
    check(ok && after != NULL && strstr(after, "[1]") == NULL, "fg brings it back; Ctrl-C ends it");
    // what is typed is a POSIX shell's: the home directory, variables, two commands, one in the background, cd
    len = 0;
    acc[0] = '\0';
    static const char line[] = "cd /tmp; x=a.b; echo \"<$x>\" ~root & wait; pwd\r";
    write(m, line, sizeof(line) - 1);
    check(pty_expect(m, acc, sizeof(acc), &len, "<a.b> /root\r\n") && pty_expect(m, acc, sizeof(acc), &len, "\r\n/tmp\r\n")
          && pty_expect(m, acc, sizeof(acc), &len, "\r\n/tmp $ "),
          "the shell knows ~, ;, &, $VAR and cd, and says where it is");
    if (strstr(acc, "\r\n/tmp $ ") == NULL)
        printf("test: shell output: %s\n", acc);
    write(m, "exit\r", 5);
    waitpid(sh, &status, 0);
    check(exited_with(status, 0), "the shell exits");
    if (!exited_with(status, 0))
        printf("test: shell output: %s\n", acc);
    close(m);
}

static volatile sig_atomic_t got_signal;
static volatile double handler_result;

static void handler(int sig)
{
    double x = 1.5;
    for (int i = 0; i < 10; i++)
        x = x * 1.25 + 0.5; // uses the SSE registers the interrupted code may be using
    handler_result = x;
    got_signal = sig;
}

static int handler_interrupts_read(void)
{
    int fds[2];
    pipe(fds);
    char c;
    long n = read(fds[0], &c, 1); // the parent's SIGINT runs the handler, then read fails
    return n == -1 && errno == EINTR && got_signal == SIGINT ? 0 : 1;
}

static void *segv_page;
static volatile int segv_seen;
static volatile uint64_t segv_pc;

// SIGSEGV with SA_SIGINFO: checks the address, makes the page writable and returns, so the write is retried
static void on_segv(int sig, siginfo_t *info, void *ctx)
{
    ucontext_t *uc = ctx;
    if (sig == SIGSEGV && info->si_addr == segv_page && uc != NULL)
    {
        segv_seen++;
        segv_pc = UC_PC(uc);
        mprotect(segv_page, 4096, PROT_READ | PROT_WRITE);
    }
}

// M45a: a program catches its own SIGSEGV and goes on
static void test_fault_handlers(void)
{
    segv_page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
    sigaction(SIGSEGV, &sa, NULL);
    *(volatile int *)segv_page = 42; // faults once; the handler fixes it
    check(segv_seen == 1 && *(volatile int *)segv_page == 42 && segv_pc != 0,
          "a SIGSEGV handler gets si_addr and a ucontext, and the faulting write goes on after it");
    signal(SIGSEGV, SIG_DFL);
    munmap(segv_page, 4096);

    int pid = fork();
    if (pid == 0)
    {
        *(volatile int *)8 = 1; // no handler: killed
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGSEGV), "without a handler SIGSEGV still kills");

    // read() into an address another thread unmaps is beyond reach here; a bad pointer gives EFAULT
    check(RAW2(SYS_FSTAT, 0, 8) == -EFAULT, "a bad pointer to a system call: EFAULT"); // raw: mlibc's fstat writes the buffer itself
}

static void test_signal_handlers(void)
{
    struct sigaction sa = { .sa_handler = handler };
    check(sigaction(SIGINT, &sa, NULL) == 0, "sigaction installs a handler");

    volatile double before = 2.0 / 3.0;
    raise(SIGINT);
    volatile double after = 2.0 / 3.0;
    check(got_signal == SIGINT && handler_result > 1.0, "the handler runs and returns");
    check(before == after, "the interrupted code's FPU state is back afterwards");

    // blocked: waits until unblocked
    got_signal = 0;
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigprocmask(SIG_BLOCK, &set, NULL);
    raise(SIGINT);
    int while_blocked = got_signal;
    sigprocmask(SIG_UNBLOCK, &set, &old);
    check(while_blocked == 0 && got_signal == SIGINT && sigismember(&old, SIGINT), "a blocked signal arrives when unblocked");

    // a handled signal interrupts a blocking call
    got_signal = 0;
    int pid = fork();
    if (pid == 0)
        _exit(handler_interrupts_read());
    usleep(50000);
    kill(pid, SIGINT);
    int status;
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "a handled signal interrupts read with EINTR");

    // ... unless the handler has SA_RESTART: then the read goes on and gets what comes later (libuv relies on it)
    int rfd[2];
    pipe(rfd);
    struct sigaction rs = { .sa_handler = handler, .sa_flags = SA_RESTART }, dfl = { .sa_handler = SIG_DFL };
    got_signal = 0;
    sigaction(SIGUSR1, &rs, NULL); // before the fork: the child has it from its first instruction
    pid = fork();
    if (pid == 0)
    {
        char c = 0;
        long n = read(rfd[0], &c, 1);
        _exit(n == 1 && c == 'r' && got_signal == SIGUSR1 ? 0 : 1);
    }
    usleep(50000);
    kill(pid, SIGUSR1);
    usleep(50000);
    write(rfd[1], "r", 1);
    waitpid(pid, &status, 0);
    close(rfd[0]);
    close(rfd[1]);
    sigaction(SIGUSR1, &dfl, NULL);
    check(exited_with(status, 0), "SA_RESTART: a read interrupted by the handler goes on");

    struct sigaction now;
    sigaction(SIGINT, NULL, &now);
    check(now.sa_handler == handler, "sigaction reports the old handler");
    sa.sa_handler = SIG_DFL;
    sigaction(SIGINT, &sa, NULL);

    // a handler survives fork, not exec (sh -c ... gets SIGINT's default action)
    sa.sa_handler = handler;
    sigaction(SIGINT, &sa, NULL);
    char *sleeper[] = { "/bin/hello", NULL };
    pid = fork();
    if (pid == 0)
    {
        execv(sleeper[0], sleeper);
        _exit(127);
    }
    usleep(100000);
    kill(pid, SIGINT);
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGINT), "exec resets handlers to the default");
    sa.sa_handler = SIG_DFL;
    sigaction(SIGINT, &sa, NULL);
}

// ---- memory ----

static double spin_math(int seed)
{
    double x = seed;
    for (int i = 0; i < 3000000; i++)
        x = x * 0.999999 + 1.0;
    return x;
}

// NX: code in writable memory never runs
static int stack_code(void)
{
    volatile unsigned char code[] = { 0xC3 }; // ret
    ((void (*)(void))(uintptr_t)code)();
    return 0;
}

#ifdef __aarch64__
static const unsigned char ret_code[] = { 0xC0, 0x03, 0x5F, 0xD6 };
#else
static const unsigned char ret_code[] = { 0xC3 };
#endif

static int mmap_code(void)
{
    unsigned char *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memcpy(code, ret_code, sizeof(ret_code));
    ((void (*)(void))code)();
    return 0;
}

// mprotect: what ld.so does to each library segment after loading it
static char *prot_page;

static int write_prot_page(void)
{
    prot_page[0] = 1;
    return 0;
}

static int read_prot_page(void)
{
    return prot_page[0];
}

static int cow_prot_page(void)
{
    // shared read-only with the parent since the fork: writable again must still mean a private copy
    if (mprotect(prot_page, 4096, PROT_READ | PROT_WRITE) != 0)
        return 1;
    prot_page[0] = 'c';
    return prot_page[0] == 'c' ? 0 : 1;
}

static int mprotect_code(void)
{
    unsigned char *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memcpy(code, ret_code, sizeof(ret_code));
    if (mprotect(code, 4096, PROT_READ | PROT_EXEC) != 0)
        return 1;
    ((void (*)(void))code)();
    return 0;
}

static void test_mprotect(void)
{
    char *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int null = open("/dev/null", O_WRONLY);
    prot_page = p;
    p[0] = 'a';
    check(mprotect(p, 8192, PROT_READ) == 0 && p[0] == 'a' && killed_by(in_child(write_prot_page), SIGSEGV)
          && read(STDIN_FILENO, p, 1) == -1 && errno == EFAULT,
          "mprotect read-only: writes fault, the kernel's too");
    check(exited_with(in_child(cow_prot_page), 0) && p[0] == 'a',
          "mprotect writable after fork: the child writes its own copy");
    check(mprotect(p, 4096, PROT_NONE) == 0 && killed_by(in_child(read_prot_page), SIGSEGV)
          && write(null, p, 1) == -1 && errno == EFAULT, "mprotect PROT_NONE: no reads either");
    check(mprotect(p, 8192, PROT_READ | PROT_WRITE) == 0 && p[0] == 'a' && (p[1] = 'b') == 'b',
          "mprotect back to read-write keeps the data");
    check(exited_with(in_child(mprotect_code), 0), "mprotect to executable: the code runs");
    check(mprotect(p + 1, 4096, PROT_READ) == -1 && errno == EINVAL
          && mprotect(p, 4096, 0x80) == -1 && errno == EINVAL
          && mprotect((void *)0x7000000000, 4096, PROT_READ) == -1 && errno == ENOMEM,
          "mprotect: bad arguments and unmapped pages");
    munmap(p, 8192);
    close(null);
}

static int fpu_child(void)
{
    return spin_math(7) == spin_math(7) ? 0 : 1;
}

static int stack_child(void)
{
    // 2 MiB of stack in one go: only the top page exists when the program starts
    volatile char big[2 << 20];
    big[0] = 1;
    big[sizeof(big) - 1] = 2;
    return big[0] + big[sizeof(big) - 1] == 3 ? 0 : 1;
}

static char *unmapped;

static int touch_unmapped(void)
{
    return unmapped[100];
}

static int greedy_child(void)
{
    size_t len = 64ULL << 30; // far more than the machine has; pages come only when touched
    char *big = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (big == MAP_FAILED)
        return 2;
    for (size_t off = 0; off < len; off += 4096)
        big[off] = 1;
    return 0;
}

static __thread int tls_counter = 5;

static int tls_child(void)
{
    tls_counter += 10; // the child's copy
    return tls_counter == 17 ? 0 : 1; // the parent set 7 before forking
}

static void test_memory(void)
{
    fork_leaves_nothing();
    // SSE registers are per process: two computing at once both get exact results
    double expect = spin_math(3);
    int pid = fork();
    if (pid == 0)
        _exit(fpu_child());
    double mine = spin_math(3);
    int status;
    waitpid(pid, &status, 0);
    check(mine == expect && exited_with(status, 0), "FPU/SSE state survives task switches");

    check(exited_with(in_child(stack_child), 0), "the stack grows on demand");

    char *m = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(m != MAP_FAILED && m[0] == 0 && m[(1 << 20) - 1] == 0, "mmap gives zeroed memory");
    m[12345] = 'z';
    int fds[2];
    pipe(fds);
    check(write(fds[1], m + 12345, 1) == 1, "the kernel reads from mmap'd memory");
    check(munmap(m, 1 << 20) == 0, "munmap");
    unmapped = m;
    check(killed_by(in_child(touch_unmapped), SIGSEGV), "touching unmapped memory: SIGSEGV");
    check(read(fds[0], m, 1) == -1 && errno == EFAULT, "read into unmapped memory: EFAULT");
    close(fds[0]);
    close(fds[1]);

    char *fixed = mmap((void *)0x500000000, 8192, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    check(fixed == (char *)0x500000000 && fixed[4096] == 0, "mmap MAP_FIXED, read-only");
    check(read(STDIN_FILENO, fixed, 1) == -1 && errno == EFAULT, "the kernel won't write to read-only memory");
    munmap(fixed, 8192);

    uint64_t b0 = RAW1(SYS_BRK, 0);
    uint64_t b1 = RAW1(SYS_BRK, b0 + 100000);
    ((char *)b0)[99999] = 1;
    uint64_t b2 = RAW1(SYS_BRK, b0);
    check(b0 != 0 && b1 == b0 + 100000 && b2 == b0, "brk grows and shrinks the heap");

    char *big = malloc(10 << 20);
    check(big != NULL, "malloc 10 MiB");
    if (big != NULL)
    {
        memset(big, 'x', 10 << 20);
        check(big[(10 << 20) - 1] == 'x', "and use it");
        free(big);
    }

    check(killed_by(in_child(greedy_child), SIGKILL), "out of memory kills the greedy process, not the kernel");
    check(killed_by(in_child(stack_code), SIGSEGV), "NX: code on the stack doesn't run");
    check(killed_by(in_child(mmap_code), SIGSEGV), "NX: nor in writable mmap memory");

    // ASLR: each run of a program gets its stack, mmap area and heap somewhere else (16+ random
    // bits each, so this fails by chance about once in 30000 runs)
    char *where[] = { "/bin/test", "--addresses", NULL };
    char a[128], b[128];
    unsigned long sa = 0, ma = 0, ha = 0, sb = 0, mb = 0, hb = 0;
    int sta = run_capture(where, a, sizeof(a)), stb = run_capture(where, b, sizeof(b));
    check(exited_with(sta, 0) && exited_with(stb, 0) && sscanf(a, "%lx %lx %lx", &sa, &ma, &ha) == 3
          && sscanf(b, "%lx %lx %lx", &sb, &mb, &hb) == 3 && sa != sb && ma != mb && ha != hb,
          "ASLR: stack, mmap and heap move between runs");

    tls_counter = 7;
    check(exited_with(in_child(tls_child), 0) && tls_counter == 7, "thread-local variables (FS base), per process");
}

static long elapsed_ns(const struct timespec *a, const struct timespec *b)
{
    return (b->tv_sec - a->tv_sec) * 1000000000L + (b->tv_nsec - a->tv_nsec);
}

static int handler_interrupts_nanosleep(void)
{
    struct timespec req = { 2, 0 }, left = { 0, 0 };
    int r = nanosleep(&req, &left); // the parent's SIGINT comes after ~50 ms
    return r == -1 && errno == EINTR && got_signal == SIGINT && left.tv_sec == 1 ? 0 : 1;
}

static volatile sig_atomic_t alarms;
static void count_alarm(int sig) { alarms += sig == SIGALRM; }

static void test_timers(void)
{
    struct sigaction old, act = { .sa_handler = count_alarm };
    struct itimerval every = { { 0, 20000 }, { 0, 20000 } }, left;
    sigaction(SIGALRM, &act, &old);
    alarms = 0;
    check(setitimer(ITIMER_REAL, &every, NULL) == 0 && getitimer(ITIMER_REAL, &left) == 0 && left.it_interval.tv_usec == 20000
          && left.it_value.tv_sec == 0 && left.it_value.tv_usec <= 20000, "setitimer and getitimer");
    for (int i = 0; i < 100 && alarms < 3; i++)
        usleep(20000);
    memset(&every, 0, sizeof(every));
    check(alarms >= 3 && setitimer(ITIMER_REAL, &every, NULL) == 0, "the timer's signal comes again and again");
    check(alarm(100) == 0 && alarm(0) >= 99, "alarm says how long was left");
    check(setitimer(ITIMER_VIRTUAL, &every, NULL) == -1 && errno == EINVAL, "no timer counts processor time");
    sigaction(SIGALRM, &old, NULL);
    write_file("/tmp/shorter", "hello");
    char text[16];
    check(truncate("/tmp/shorter", 2) == 0 && read_file("/tmp/shorter", text, sizeof(text)) == 2 && truncate("/tmp/none", 2) == -1 && errno == ENOENT, "truncate");
    unlink("/tmp/shorter");
}

static void test_time(void)
{
    test_timers();
    struct timespec real, a, b;
    check(clock_gettime(CLOCK_REALTIME, &real) == 0 && real.tv_sec > 1735689600, // 2025-01-01
          "CLOCK_REALTIME comes from the RTC");

    clock_gettime(CLOCK_MONOTONIC, &a);
    do
        clock_gettime(CLOCK_MONOTONIC, &b);
    while (elapsed_ns(&a, &b) == 0);
    check(elapsed_ns(&a, &b) > 0 && elapsed_ns(&a, &b) < 1000000, "CLOCK_MONOTONIC is finer than a timer tick");

    struct timespec req = { 0, 30000000 };
    clock_gettime(CLOCK_MONOTONIC, &a);
    int r = nanosleep(&req, NULL);
    clock_gettime(CLOCK_MONOTONIC, &b);
    check(r == 0 && elapsed_ns(&a, &b) >= 30000000 && elapsed_ns(&a, &b) < 500000000, "nanosleep sleeps 30 ms");

    struct timespec bad = { 0, 1000000000 };
    check(nanosleep(&bad, NULL) == -1 && errno == EINVAL, "nanosleep rejects tv_nsec >= 1e9");
    check(RAW2(SYS_NANOSLEEP, 1000, 0xffff800000000000ULL) == -EFAULT, "nanosleep checks the time-left pointer");
    check(reboot(0) == -1 && errno == EINVAL, "reboot rejects an unknown command");

    struct sigaction sa = { .sa_handler = handler };
    sigaction(SIGINT, &sa, NULL);
    got_signal = 0;
    int pid = fork();
    if (pid == 0)
        _exit(handler_interrupts_nanosleep());
    usleep(50000);
    kill(pid, SIGINT);
    int status;
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "an interrupted nanosleep reports the time left");
    sa.sa_handler = SIG_DFL;
    sigaction(SIGINT, &sa, NULL);

    char out[128];
    char *date[] = { "/bin/date", NULL };
    status = run_capture(date, out, sizeof(out));
    check(exited_with(status, 0) && (strstr(out, " CET 20") != NULL || strstr(out, " CEST 20") != NULL),
          "date prints the local time (Europe/Prague, /etc/localtime)");
    printf("%s", out);
    // a POSIX TZ string (what ~/.config/timezone holds, M32c): 1 July 2024 12:00 UTC in New York and Prague
    time_t noon = 1719835200;
    struct tm tzm;
    setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1);
    tzset();
    localtime_r(&noon, &tzm);
    int ny = tzm.tm_hour;
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    localtime_r(&noon, &tzm);
    int cz = tzm.tm_hour;
    printf("tz: new york %d prague %d\n", ny, cz);
    check(ny == 8 && cz == 14, "TZ as a POSIX string sets the zone with its summer time rules");
    unsetenv("TZ");
    tzset();
}

// ---- threads (M26b) ----

static pthread_mutex_t count_lock = PTHREAD_MUTEX_INITIALIZER;
static long count;

static void *add_many(void *arg)
{
    for (int i = 0; i < 20000; i++)
    {
        pthread_mutex_lock(&count_lock);
        count++;
        pthread_mutex_unlock(&count_lock);
    }
    return arg;
}

static pthread_cond_t queue_cond = PTHREAD_COND_INITIALIZER;
static int queue_items, queue_done;

static void *consume(void *arg)
{
    (void)arg;
    long taken = 0;
    pthread_mutex_lock(&count_lock);
    while (!queue_done || queue_items > 0)
    {
        while (queue_items == 0 && !queue_done)
            pthread_cond_wait(&queue_cond, &count_lock);
        taken += queue_items;
        queue_items = 0;
    }
    pthread_mutex_unlock(&count_lock);
    return (void *)taken;
}

static void *report_tid(void *arg)
{
    *(long *)arg = gettid();
    return NULL;
}

static volatile long handler_tid;

static void record_tid(int sig)
{
    (void)sig;
    handler_tid = gettid();
}

static volatile int go;

static void *wait_for_signal(void *arg)
{
    *(long *)arg = gettid();
    while (handler_tid == 0)
        ;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &set, NULL); // this thread's mask only
    go = 1;
    return NULL;
}

static void *spin(void *arg)
{
    for (;;)
        __asm__ volatile ("" ::: "memory");
    return arg;
}

static void *exit_7(void *arg)
{
    usleep(10000);
    exit(7); // ends the process, with main asleep
    return arg;
}

static int exit_from_thread(void)
{
    pthread_t t, s;
    pthread_create(&s, NULL, spin, NULL);
    pthread_create(&t, NULL, exit_7, NULL);
    for (;;)
        sleep(1);
}

static int exec_from_thread(void)
{
    pthread_t t;
    pthread_create(&t, NULL, spin, NULL);
    pthread_create(&t, NULL, spin, NULL);
    char *argv[] = { "/bin/test", "--getenv", "NOTHING", NULL };
    execv(argv[0], argv); // the spinning threads go; the new program has one
    return 99;
}

static void *exit_thread(void *arg)
{
    pthread_exit(arg);
}

// M46a: a thread that recurses without end hits the guard page below its stack (SIGSEGV)
static volatile int stop_recursing; // never set: it keeps the compiler from calling the recursion a mistake
static void *recurse(void *arg)
{
    volatile char buf[512];
    buf[0] = (char)(long)arg;
    if (stop_recursing)
        return arg;
    return (char *)recurse((void *)(long)(buf[0] + 1)) + buf[1]; // not a tail call: each call keeps its frame
}

static int thread_overflows(void)
{
    pthread_t t;
    pthread_create(&t, NULL, recurse, NULL);
    pthread_join(t, NULL);
    return 0;
}

static int main_thread_exits(void)
{
    pthread_t t;
    pthread_create(&t, NULL, exit_7, NULL);
    pthread_exit(NULL); // the process goes on with the other thread, which exits with 7
}

// M30a: a thread asleep in read() keeps its file when another thread closes or dup2s over the fd
static void *read_one(void *arg)
{
    char c = 0;
    long n = read((int)(long)arg, &c, 1);
    return (void *)(n == 1 && c == 'x' ? 1L : 0L);
}

static void test_fd_lifetime(void)
{
    int round_ok = 0;
    for (int round = 0; round < 50; round++)
    {
        int p[2];
        pthread_t t;
        void *ret = NULL;
        if (pipe(p) < 0 || pthread_create(&t, NULL, read_one, (void *)(long)p[0]) != 0)
            break;
        usleep(2000); // the thread is asleep in read
        int null = open("/dev/null", O_RDONLY);
        if (round % 2)
            dup2(null, p[0]); // drops the fd's reference to the pipe's read end
        else
            close(p[0]);
        close(null);
        usleep(2000);
        write(p[1], "x", 1); // the pipe must still be alive for the reader
        pthread_join(t, &ret);
        close(p[1]);
        if (round % 2)
            close(p[0]);
        round_ok += ret == (void *)1;
    }
    check(round_ok == 50, "a read asleep in one thread survives close and dup2 of its fd in another");
}

// M30b: epoll, eventfd, poll on more than 64 fds, setsockopt
static void *epoll_waiter(void *ep)
{
    struct epoll_event out;
    return (void *)(long)(epoll_wait((int)(long)ep, &out, 1, 3000) == 1 ? out.data.u32 : 0);
}

static void test_epoll(void)
{
    int p[2], ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = 7 }, out[4];
    check(ep >= 0 && pipe(p) == 0 && epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) == 0, "epoll_create1 and EPOLL_CTL_ADD");
    check(epoll_wait(ep, out, 4, 30) == 0, "epoll_wait times out with nothing ready");
    write(p[1], "x", 1);
    int n = epoll_wait(ep, out, 4, 1000);
    check(n == 1 && out[0].data.u32 == 7 && (out[0].events & EPOLLIN), "epoll_wait reports a readable pipe with its data");

    int efd = eventfd(0, EFD_NONBLOCK);
    uint64_t v = 5;
    ev = (struct epoll_event){ .events = EPOLLIN, .data.u32 = 9 };
    check(efd >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev) == 0, "eventfd in epoll");
    uint64_t got = 0;
    check(read(efd, &got, 8) < 0 && errno == EAGAIN, "a non-blocking eventfd read with a zero counter is EAGAIN");
    check(write(efd, &v, 8) == 8, "eventfd write");
    char c;
    read(p[0], &c, 1); // the pipe is empty again
    n = epoll_wait(ep, out, 4, 1000);
    check(n == 1 && out[0].data.u32 == 9, "epoll_wait: only the eventfd is ready");
    check(read(efd, &got, 8) == 8 && got == 5, "eventfd read returns the sum and resets it");

    epoll_ctl(ep, EPOLL_CTL_DEL, efd, NULL);
    close(efd);
    close(p[0]); // closed without EPOLL_CTL_DEL: epoll forgets it
    check(epoll_wait(ep, out, 4, 30) == 0, "a closed fd is dropped from the epoll set");

    // EPOLLONESHOT: once, until EPOLL_CTL_MOD, which a thread asleep in epoll_wait hears of
    int q[2];
    pthread_t waiter;
    void *told = NULL;
    ev = (struct epoll_event){ .events = EPOLLIN | EPOLLONESHOT, .data.u32 = 11 };
    check(pipe(q) == 0 && epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &ev) == 0 && write(q[1], "x", 1) == 1 && epoll_wait(ep, out, 4, 1000) == 1
          && epoll_wait(ep, out, 4, 30) == 0, "EPOLLONESHOT: an fd is reported once");
    pthread_create(&waiter, NULL, epoll_waiter, (void *)(long)ep);
    usleep(50000);
    ev.data.u32 = 12;
    struct pollfd nested = { .fd = ep, .events = POLLIN };
    check(poll(&nested, 1, 0) == 0, "poll on an epoll with nothing ready");
    epoll_ctl(ep, EPOLL_CTL_MOD, q[0], &ev);
    pthread_join(waiter, &told);
    check((long)told == 12, "EPOLL_CTL_MOD wakes a thread that waits in epoll_wait");
    close(q[0]);
    close(q[1]);
    close(ep);
    close(p[1]);

    struct pollfd many[100];
    int pipes[100][2], made = 0;
    for (; made < 100; made++)
        if (pipe(pipes[made]) < 0)
            break;
    for (int i = 0; i < made; i++)
        many[i] = (struct pollfd){ .fd = pipes[i][0], .events = POLLIN };
    write(pipes[made - 1][1], "z", 1);
    n = poll(many, made, 100);
    check(made == 100 && n == 1 && (many[99].revents & POLLIN), "poll on 100 fds (more than 64)");
    for (int i = 0; i < made; i++)
        close(pipes[i][0]), close(pipes[i][1]);

    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1, err = -1;
    socklen_t len = sizeof(err);
    check(s >= 0 && setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0
              && setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0
              && getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0,
          "setsockopt TCP_NODELAY and SO_REUSEADDR, getsockopt SO_ERROR");
    close(s);
}

// inotify (M50a's, pulled forward for search and app bundles): create, write, rename and delete in a watched directory
static int inotify_next(int fd, char *buf, int *pos, int *len, struct inotify_event **ev)
{
    if (*pos >= *len)
    {
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        if (poll(&pf, 1, 1000) != 1 || (*len = (int)read(fd, buf, 4096)) <= 0)
            return 0;
        *pos = 0;
    }
    *ev = (struct inotify_event *)(buf + *pos);
    *pos += (int)sizeof(**ev) + (int)(*ev)->len;
    return 1;
}

static void test_inotify(void)
{
    mkdir("/tmp/inw", 0755);
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int wd = inotify_add_watch(fd, "/tmp/inw", IN_CREATE | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE);
    check(fd >= 0 && wd > 0, "inotify_init1 and inotify_add_watch");
    char buf[4096] __attribute__((aligned(8)));
    check(read(fd, buf, sizeof(buf)) < 0 && errno == EAGAIN, "an empty inotify queue reads EAGAIN");

    int f = open("/tmp/inw/a", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    write(f, "x", 1);
    close(f);
    rename("/tmp/inw/a", "/tmp/inw/b");
    unlink("/tmp/inw/b");
    mkdir("/tmp/inw/d", 0755);

    const uint32_t want[] = { IN_CREATE, IN_CLOSE_WRITE, IN_MOVED_FROM, IN_MOVED_TO, IN_DELETE, IN_CREATE | IN_ISDIR };
    const char *names[] = { "a", "a", "a", "b", "b", "d" };
    int pos = 0, len = 0, good = 0;
    uint32_t cookie = 0;
    struct inotify_event *ev;
    for (int i = 0; i < 6 && inotify_next(fd, buf, &pos, &len, &ev); i++)
    {
        if (ev->wd == wd && ev->mask == want[i] && strcmp(ev->name, names[i]) == 0)
            good++;
        else
            printf("test: inotify event %d: wd %d mask %x name %s\n", i, ev->wd, ev->mask, ev->len ? ev->name : "");
        if (ev->mask == IN_MOVED_FROM)
            cookie = ev->cookie;
        else if (ev->mask == IN_MOVED_TO && ev->cookie != cookie)
            good--;
    }
    check(good == 6, "inotify reports create, close-write, a paired move and delete, with names");

    check(inotify_rm_watch(fd, wd) == 0 && inotify_next(fd, buf, &pos, &len, &ev) && ev->mask == IN_IGNORED,
          "inotify_rm_watch queues IN_IGNORED");
    mkdir("/tmp/inw/e", 0755);
    check(read(fd, buf, sizeof(buf)) < 0 && errno == EAGAIN, "a removed watch reports nothing");
    check(inotify_add_watch(fd, "/tmp/nope-inw", IN_CREATE) < 0 && errno == ENOENT, "a watch on a missing path is ENOENT");
    close(fd);
    rmdir("/tmp/inw/d");
    rmdir("/tmp/inw/e");
    rmdir("/tmp/inw");
}

static void *futex_sleeper(void *word)
{
    return (void *)RAW4(SYS_FUTEX, word, SYS_FUTEX_WAIT, 0, 2000000000ULL);
}

static void test_threads(void)
{
    test_epoll();
    test_inotify();
    test_fd_lifetime();
    pthread_t t[4];
    void *ret = NULL;
    check(pthread_create(&t[0], NULL, add_many, (void *)42) == 0 && pthread_join(t[0], &ret) == 0 && ret == (void *)42,
          "pthread_create and pthread_join");

    count = 0;
    for (int i = 0; i < 4; i++)
        pthread_create(&t[i], NULL, add_many, NULL);
    for (int i = 0; i < 4; i++)
        pthread_join(t[i], NULL);
    check(count == 80000, "4 threads add to one counter under a mutex (futexes)");
    pthread_mutex_lock(&count_lock);
    uint32_t in_lock[sizeof(count_lock) / 4], waited_for = 0; // bit 31 of one of mlibc's words says that someone waits
    memcpy(in_lock, &count_lock, sizeof(in_lock));
    for (size_t i = 0; i < sizeof(in_lock) / 4; i++)
        waited_for |= in_lock[i] >> 31;
    check(!waited_for, "a mutex nobody waits for is unlocked without a system call");
    pthread_mutex_unlock(&count_lock);

    // a fork while a thread sleeps on a futex: the write that follows moves the word to another page
    static uint32_t word;
    pthread_t sleeper;
    void *slept = NULL;
    pthread_create(&sleeper, NULL, futex_sleeper, &word);
    usleep(50000);
    int child = fork();
    if (child == 0)
    {
        usleep(300000);
        _exit(0);
    }
    word = 1;
    RAW3(SYS_FUTEX, &word, SYS_FUTEX_WAKE, 1);
    pthread_join(sleeper, &slept);
    waitpid(child, NULL, 0);
    check((long)slept == 0, "a futex wake after a fork reaches the thread that slept before it");

    // 1000 other words share the kernel's 64 queues with it
    static uint32_t others[1000];
    word = 0;
    pthread_create(&sleeper, NULL, futex_sleeper, &word);
    usleep(50000);
    for (int i = 0; i < 1000; i++)
        RAW3(SYS_FUTEX, &others[i], SYS_FUTEX_WAKE, 1);
    pthread_join(sleeper, &slept);
    check((long)slept == -ETIMEDOUT, "a futex wake leaves those who wait for other words asleep");

    pthread_create(&t[0], NULL, consume, NULL);
    for (int i = 0; i < 1000; i++)
    {
        pthread_mutex_lock(&count_lock);
        queue_items++;
        pthread_cond_signal(&queue_cond);
        pthread_mutex_unlock(&count_lock);
    }
    pthread_mutex_lock(&count_lock);
    queue_done = 1;
    pthread_cond_broadcast(&queue_cond);
    pthread_mutex_unlock(&count_lock);
    pthread_join(t[0], &ret);
    check(ret == (void *)1000, "a condition variable hands 1000 items to another thread");

    long tid = 0;
    pthread_create(&t[0], NULL, report_tid, &tid);
    pthread_join(t[0], NULL);
    check(gettid() == getpid() && tid > 0 && tid != getpid(), "gettid: the first thread's is the pid, others differ");

    int ok = 1;
    for (int i = 0; i < 100 && ok; i++)
        ok = pthread_create(&t[0], NULL, exit_thread, (void *)(long)i) == 0 && pthread_join(t[0], &ret) == 0
             && ret == (void *)(long)i;
    check(ok, "100 threads one after another, each ending with pthread_exit");

    struct sigaction sa = { .sa_handler = record_tid };
    sigaction(SIGUSR1, &sa, NULL);
    handler_tid = 0;
    go = 0;
    tid = 0;
    pthread_create(&t[0], NULL, wait_for_signal, &tid);
    while (__atomic_load_n(&tid, __ATOMIC_RELAXED) == 0)
        sched_yield();
    pthread_kill(t[0], SIGUSR1);
    while (!go)
        sched_yield();
    pthread_join(t[0], NULL);
    sigset_t mine;
    pthread_sigmask(SIG_BLOCK, NULL, &mine);
    check(handler_tid == tid && !sigismember(&mine, SIGUSR2), "pthread_kill runs the handler in that thread; masks are per thread");
    sa.sa_handler = SIG_DFL;
    sigaction(SIGUSR1, &sa, NULL);

    check(exited_with(in_child(exit_from_thread), 7), "exit in one thread ends the others");
    check(exited_with(in_child(main_thread_exits), 7), "the first thread may pthread_exit; the process goes on");
    check(killed_by(in_child(thread_overflows), SIGSEGV), "a thread's stack overflow faults on its guard page");
    check(exited_with(in_child(exec_from_thread), 0), "execve with other threads running ends them");

    int pid = fork();
    if (pid == 0)
    {
        pthread_create(&t[0], NULL, spin, NULL);
        for (;;)
            sleep(1);
    }
    usleep(50000);
    kill(pid, SIGKILL);
    int status = -1;
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGKILL), "SIGKILL ends a process with a thread spinning on another cpu");

    // high-resolution timers: a sleep no longer rounds up to the 10 ms tick
    struct timespec a, b, ms = { 0, 1000000 };
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 20; i++)
        nanosleep(&ms, NULL);
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ns = elapsed_ns(&a, &b);
    printf("test: 20 sleeps of 1 ms took %ld us\n", ns / 1000);
    check(ns >= 20000000 && ns < 60000000, "nanosleep of 1 ms takes about 1 ms");
}

// a socket bound to 127.0.0.1 on a port the kernel picks; *addr gets its address
static int bound_socket(int type, struct sockaddr_in *addr)
{
    int s = socket(AF_INET, type, 0);
    *addr = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t len = sizeof(*addr);
    if (s < 0 || bind(s, (struct sockaddr *)addr, sizeof(*addr)) < 0
        || getsockname(s, (struct sockaddr *)addr, &len) < 0 || len != sizeof(*addr))
        return -1;
    return s;
}

static int blocked_accept(void)
{
    struct sockaddr_in a;
    int s = bound_socket(SOCK_STREAM, &a);
    listen(s, 1);
    accept(s, NULL, NULL); // nobody connects: only a signal ends this
    return 0;
}

// starts /bin/dynpage with pipes on its stdin and stdout
static int start_dynpage(int *in, int *out)
{
    int i[2], o[2];
    if (pipe(i) < 0 || pipe(o) < 0)
        return -1;
    int pid = fork();
    if (pid == 0)
    {
        dup2(i[0], STDIN_FILENO);
        dup2(o[1], STDOUT_FILENO);
        close(i[0]); close(i[1]); close(o[0]); close(o[1]);
        execl("/bin/dynpage", "dynpage", (char *)NULL);
        _exit(127);
    }
    close(i[0]);
    close(o[1]);
    *in = i[1];
    *out = o[0];
    return pid;
}

static void test_links(void)
{
    char buf[256], out[256];
    struct stat st, st2;

    unlink("/tmp/velos-ln"); unlink("/tmp/velos-hard"); unlink("/tmp/velos-sym"); unlink("/tmp/velos-loop");
    write_file("/tmp/velos-ln", "linked\n");
    char *hard[] = { "/bin/ln", "/tmp/velos-ln", "/tmp/velos-hard", NULL };
    char *sym[] = { "/bin/ln", "-s", "velos-ln", "/tmp/velos-sym", NULL };
    check(exited_with(run_capture(hard, out, sizeof(out)), 0) && read_file("/tmp/velos-hard", buf, sizeof(buf)) > 0
          && strcmp(buf, "linked\n") == 0, "ln: a hard link reads the same file");
    check(stat("/tmp/velos-ln", &st) == 0 && st.st_nlink == 2 && stat("/tmp/velos-hard", &st2) == 0
          && st.st_ino == st2.st_ino, "a hard link: same inode, 2 links");
    check(exited_with(run_capture(sym, out, sizeof(out)), 0) && read_file("/tmp/velos-sym", buf, sizeof(buf)) > 0
          && strcmp(buf, "linked\n") == 0, "ln -s: a relative symlink reads its target");
    ssize_t n = readlink("/tmp/velos-sym", buf, sizeof(buf));
    check(n == 8 && memcmp(buf, "velos-ln", 8) == 0, "readlink");
    check(lstat("/tmp/velos-sym", &st) == 0 && S_ISLNK(st.st_mode) && stat("/tmp/velos-sym", &st2) == 0
          && S_ISREG(st2.st_mode), "lstat sees the link, stat its target");
    check(readlink("/tmp/velos-ln", buf, sizeof(buf)) == -1 && errno == EINVAL, "readlink of a file: EINVAL");
    check(link("/tmp/velos-ln", "/tmp/velos-hard") == -1 && errno == EEXIST, "link over an existing name: EEXIST");
    check(link("/tmp", "/tmp/velos-dirlink") == -1 && errno == EPERM, "a hard link to a directory: EPERM");
    check(link("/tmp/velos-ln", "/boot/velos-hard") == -1 && errno == EXDEV, "a hard link across filesystems: EXDEV");

    // a long target (in blocks, not the inode), and a symlink to a directory in the middle of a path
    static char longpath[200];
    memset(longpath, 'x', sizeof(longpath) - 1);
    longpath[0] = '/';
    check(symlink(longpath, "/tmp/velos-loop") == 0 && readlink("/tmp/velos-loop", buf, sizeof(buf)) == sizeof(longpath) - 1
          && memcmp(buf, longpath, sizeof(longpath) - 1) == 0, "a long symlink target reads back");
    unlink("/tmp/velos-loop");
    check(symlink("/bin", "/tmp/velos-loop") == 0 && stat("/tmp/velos-loop/sh", &st) == 0 && S_ISREG(st.st_mode),
          "a symlink to a directory inside a path");
    unlink("/tmp/velos-loop");
    check(symlink("velos-loop", "/tmp/velos-loop") == 0 && open("/tmp/velos-loop", O_RDONLY) == -1,
          "a symlink loop doesn't open");
    unlink("/tmp/velos-loop");

    // the dangling link stays; unlinking a name leaves the other
    check(unlink("/tmp/velos-ln") == 0 && read_file("/tmp/velos-hard", buf, sizeof(buf)) > 0
          && stat("/tmp/velos-hard", &st) == 0 && st.st_nlink == 1, "unlink one name: the other still reads");
    check(stat("/tmp/velos-sym", &st) == -1 && lstat("/tmp/velos-sym", &st) == 0, "a dangling symlink");
    check(unlink("/tmp/velos-sym") == 0 && unlink("/tmp/velos-hard") == 0, "unlink the links");

    // M26c: ld.so maps libc.so from the page cache: two processes have printf in the same page
    int in1, out1, in2, out2;
    int pid1 = start_dynpage(&in1, &out1), pid2 = start_dynpage(&in2, &out2);
    char a[32] = "", b[32] = "";
    long la = pid1 > 0 ? read(out1, a, sizeof(a) - 1) : -1, lb = pid2 > 0 ? read(out2, b, sizeof(b) - 1) : -1;
    if (la > 0) a[la] = '\0';
    if (lb > 0) b[lb] = '\0';
    close(in1); close(in2); close(out1); close(out2);
    int s1 = -1, s2 = -1;
    waitpid(pid1, &s1, 0);
    waitpid(pid2, &s2, 0);
    check(la > 1 && lb > 1 && a[0] != '-' && strcmp(a, b) == 0 && exited_with(s1, 0) && exited_with(s2, 0),
          "two processes map the same libc.so page");
}

// /bin/test --pty-child: run by test_pty on a pty's slave, as a session leader
static volatile sig_atomic_t pty_got_int;
static void pty_on_int(int sig)
{
    (void)sig;
    pty_got_int = 1;
}

static int pty_child(void)
{
    struct winsize ws;
    char buf[64];
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) < 0)
        return 1;
    int fd = open("/dev/tty", O_RDWR); // the controlling terminal: this pty
    printf("size %d %d tty %d leader %d\n", ws.ws_row, ws.ws_col, fd >= 0 && isatty(fd), getsid(0) == getpid());
    fflush(stdout);

    long n = read(STDIN_FILENO, buf, sizeof(buf) - 1); // canonical: one edited line
    buf[n > 0 ? n : 0] = '\0';
    printf("line %s", buf);
    fflush(stdout);

    struct termios t;
    tcgetattr(STDIN_FILENO, &t);
    t.c_lflag &= ~(ICANON | ECHO); // raw, but Ctrl-C still signals
    t.c_cc[VMIN] = 1;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
    printf("raw\n");
    fflush(stdout);
    n = read(STDIN_FILENO, buf, 1);
    printf("got %c\n", n == 1 ? buf[0] : '?');

    struct sigaction sa = { .sa_handler = pty_on_int }; // no SA_RESTART: the read ends
    sigaction(SIGINT, &sa, NULL);
    printf("ready\n");
    fflush(stdout);
    n = read(STDIN_FILENO, buf, 1);
    printf("%s\n", n < 0 && errno == EINTR && pty_got_int ? "SIGINT" : "no signal");
    fflush(stdout);
    return 0;
}

static int setsid_leader(void)
{
    setpgid(0, 0);
    return setsid() == -1 && errno == EPERM ? 0 : 1;
}

// reads the master into acc until want shows up (or 5 s without output)
static int pty_expect(int m, char *acc, size_t size, size_t *len, const char *want)
{
    while (strstr(acc, want) == NULL)
    {
        struct pollfd p = { .fd = m, .events = POLLIN };
        if (poll(&p, 1, 5000) <= 0 || *len >= size - 1)
            return 0;
        long n = read(m, acc + *len, size - 1 - *len);
        if (n <= 0)
            return 0;
        *len += n;
        acc[*len] = '\0';
    }
    return 1;
}

static void test_pty(void)
{
    static char acc[4096];
    size_t len = 0;
    acc[0] = '\0';

    int m = posix_openpt(O_RDWR | O_NOCTTY);
    char *name = m >= 0 && grantpt(m) == 0 && unlockpt(m) == 0 ? ptsname(m) : NULL;
    check(name != NULL && strncmp(name, "/dev/pts/", 9) == 0, "posix_openpt, unlockpt, ptsname");
    if (name == NULL)
        return;
    struct winsize ws = { .ws_row = 30, .ws_col = 100 };
    check(ioctl(m, TIOCSWINSZ, &ws) == 0, "TIOCSWINSZ on the master");
    check(exited_with(in_child(setsid_leader), 0), "setsid in a group leader: EPERM");

    int pid = fork();
    if (pid == 0)
    {
        if (setsid() < 0)
            _exit(10);
        int s = open(name, O_RDWR); // a session leader's first terminal: its controlling terminal
        if (s < 0)
            _exit(11);
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        close(s);
        close(m);
        execl("/bin/test", "test", "--pty-child", (char *)NULL);
        _exit(12);
    }
    check(pty_expect(m, acc, sizeof(acc), &len, "leader 1\r\n") && strstr(acc, "size 30 100 tty 1") != NULL,
          "a program on a pty sees its window size and controlling terminal");
    write(m, "ab\x7f" "c\r", 5); // DEL erases; Enter is CR, made a newline (ICRNL)
    check(pty_expect(m, acc, sizeof(acc), &len, "line ac\r\n") && strstr(acc, "ab\b \bc\r\n") != NULL,
          "canonical mode: line editing, echo, CR to NL and NL to CR NL");
    check(pty_expect(m, acc, sizeof(acc), &len, "raw\r\n"), "tcsetattr: raw mode");
    write(m, "x", 1);
    check(pty_expect(m, acc, sizeof(acc), &len, "got x\r\n") && strstr(acc, "raw\r\nx") == NULL,
          "raw mode: a byte at once, without echo");
    check(pty_expect(m, acc, sizeof(acc), &len, "ready\r\n"), "the child waits for Ctrl-C");
    write(m, "\x03", 1);
    check(pty_expect(m, acc, sizeof(acc), &len, "SIGINT\r\n"), "Ctrl-C on a pty: SIGINT to its foreground group");
    int status = -1;
    waitpid(pid, &status, 0);
    char c;
    check(exited_with(status, 0) && read(m, &c, 1) == -1 && errno == EIO, "the slave closed: the master reads EIO");
    close(m);
    if (!exited_with(status, 0))
        printf("test: pty output: %s\n", acc);
}

// sends one byte and fd with it (SCM_RIGHTS)
static int send_fd(int s, int fd)
{
    char byte = 'F';
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &fd, sizeof(int));
    return sendmsg(s, &msg, 0) == 1 ? 0 : -1;
}

// receives one byte and the fd that came with it; -1 if none did
static int recv_fd(int s)
{
    char byte = 0;
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
    if (recvmsg(s, &msg, 0) != 1 || byte != 'F' || (msg.msg_flags & MSG_CTRUNC))
        return -1;
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    if (h == NULL || h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS || h->cmsg_len != CMSG_LEN(sizeof(int)))
        return -1;
    int fd;
    memcpy(&fd, CMSG_DATA(h), sizeof(int));
    return fd;
}

static void test_unix(void)
{
    const char *path = "/tmp/velos-sock";
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, path);
    unlink(path);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    check(srv >= 0 && bind(srv, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(srv, 4) == 0,
          "AF_UNIX: socket, bind, listen");
    struct stat st;
    check(lstat(path, &st) == 0 && S_ISSOCK(st.st_mode), "bind makes a socket node in the VFS");
    int other = socket(AF_UNIX, SOCK_STREAM, 0);
    check(bind(other, (struct sockaddr *)&a, sizeof(a)) == -1 && errno == EADDRINUSE, "bind to a used path: EADDRINUSE");
    close(other);
    check(open(path, O_RDWR) == -1 && errno == ENXIO, "open on a socket node: ENXIO");

    int pid = fork();
    if (pid == 0) // the server: hands its client shared memory holding a greeting
    {
        int c = accept(srv, NULL, NULL);
        int shm = RAW1(SYS_SHM, 4096);
        char *p = shm >= 0 ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0) : MAP_FAILED;
        if (c < 0 || p == MAP_FAILED)
            _exit(2);
        strcpy(p, "from the server");
        if (send_fd(c, shm) < 0)
            _exit(3);
        close(shm); // the client's copy keeps it
        char ack;
        if (read(c, &ack, 1) != 1 || strcmp(p, "from the client") != 0)
            _exit(4);
        _exit(0);
    }
    close(srv);
    int cl = socket(AF_UNIX, SOCK_STREAM, 0);
    check(cl >= 0 && connect(cl, (struct sockaddr *)&a, sizeof(a)) == 0, "connect to a running server");
    struct sockaddr_un peer;
    socklen_t plen = sizeof(peer);
    check(getpeername(cl, (struct sockaddr *)&peer, &plen) == 0 && peer.sun_family == AF_UNIX
          && strcmp(peer.sun_path, path) == 0, "getpeername: the server's path");
    struct { int pid; unsigned uid, gid; } who = { 0 };
    int type = 0;
    socklen_t wlen = sizeof(who), tlen = sizeof(type);
    check(getsockopt(cl, SOL_SOCKET, 17, &who, &wlen) == 0 && wlen == 12 && who.pid == getpid() && who.uid == geteuid() && who.gid == getegid()
          && getsockopt(cl, SOL_SOCKET, SO_TYPE, &type, &tlen) == 0 && type == SOCK_STREAM, "SO_PEERCRED says who the server is, SO_TYPE what it is");
    int fd = recv_fd(cl);
    char *p = fd >= 0 ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    check(p != MAP_FAILED && strcmp(p, "from the server") == 0, "the client receives an shm fd (SCM_RIGHTS) and maps it");
    if (p != MAP_FAILED)
        strcpy(p, "from the client");
    write(cl, "k", 1);
    int status = -1;
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "the server sees the client's write in the shared memory");
    char c;
    check(read(cl, &c, 1) == 0, "the server exited: the client reads the end");
    close(cl);
    close(fd);

    int sv[2];
    char buf[8] = { 0 };
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && write(sv[0], "ping", 4) == 4 && read(sv[1], buf, sizeof(buf)) == 4
          && memcmp(buf, "ping", 4) == 0, "socketpair: what one end writes the other reads");
    int sw[2], back;
    check(send_fd(sv[0], sv[1]) == -1 && errno == ETOOMANYREFS, "SCM_RIGHTS refuses a socket through itself (no cycles)");
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sw) == 0 && send_fd(sv[0], sw[1]) == 0 && send_fd(sw[0], sv[1]) == -1 && errno == ETOOMANYREFS,
          "... and through another that is on its way");
    close(sw[1]);
    check((back = recv_fd(sv[1])) >= 0 && write(sw[0], "ping", 4) == 4 && read(back, buf, sizeof(buf)) == 4 && send_fd(sw[0], sv[1]) == 0,
          "a socket sent over another works at the other end");
    close(sw[0]);
    close(back);
    close(sv[0]);
    signal(SIGPIPE, SIG_IGN); // the write would raise SIGPIPE (M45a)
    check(read(sv[1], buf, 1) == 0 && write(sv[1], "x", 1) == -1 && errno == EPIPE, "socketpair: a closed end is EOF and EPIPE");
    signal(SIGPIPE, SIG_DFL);
    close(sv[1]);
    unlink(path);
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    check(connect(s, (struct sockaddr *)&a, sizeof(a)) == -1 && errno == ENOENT, "connect to a missing path: ENOENT");
    close(s);
}

// SSH (M31b): Dropbear's server on 127.0.0.1 and ::1, and its client logging in with a key and with the
// password (checked against /etc/shadow through crypt.c), each running a command
static void test_ssh(void)
{
    char out[1024];
    unlink("/tmp/ssh-client-key"); // the second boot of make test finds the first one's
    unlink("/tmp/ssh-host-key");
    unlink("/tmp/ssh-client-key.pub");
    unlink("/tmp/ssh-host-key.pub");
    unlink("/root/.ssh/known_hosts"); // the new host key would not match
    char *keygen[] = { "/usr/bin/dropbearkey", "-t", "ed25519", "-f", "/tmp/ssh-client-key", NULL };
    int status = run_capture(keygen, out, sizeof(out));
    char *pub = strstr(out, "ssh-ed25519 ");
    char *hostkey[] = { "/usr/bin/dropbearkey", "-t", "ed25519", "-f", "/tmp/ssh-host-key", NULL };
    char hout[1024];
    check(exited_with(status, 0) && pub != NULL && exited_with(run_capture(hostkey, hout, sizeof(hout)), 0),
          "dropbearkey makes an ed25519 key");
    if (pub == NULL)
        return;
    pub[strcspn(pub, "\n")] = '\0';
    mkdir("/root/.ssh", 0700);
    char line[512];
    snprintf(line, sizeof(line), "%s\n", pub);
    check(write_file("/root/.ssh/authorized_keys", line) == 0 && chmod("/root/.ssh/authorized_keys", 0600) == 0,
          "authorized_keys written");

    int server = fork();
    if (server == 0)
    {
        close(STDIN_FILENO);
        char *argv[] = { "dropbear", "-F", "-r", "/tmp/ssh-host-key", "-p", "127.0.0.1:2222", "-p", "[::1]:2223", NULL };
        execv("/usr/bin/dropbear", argv);
        _exit(127);
    }
    usleep(1000000);
    char *key_login[] = { "/usr/bin/dbclient", "-y", "-i", "/tmp/ssh-client-key", "-p", "2222", "root@127.0.0.1", "echo hello-ssh", NULL };
    status = run_capture(key_login, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "hello-ssh") != NULL, "ssh with a key runs a command");
    char *key6[] = { "/usr/bin/dbclient", "-y", "-i", "/tmp/ssh-client-key", "-p", "2223", "root@::1", "echo hello-six", NULL };
    status = run_capture(key6, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "hello-six") != NULL, "ssh over IPv6 (::1)");
    setenv("DROPBEAR_PASSWORD", "root", 1);
    char *pw_login[] = { "/usr/bin/dbclient", "-y", "-p", "2222", "root@127.0.0.1", "echo hello-pw", NULL };
    rename("/root/.ssh/authorized_keys", "/root/.ssh/ak.off"); // so the key is not what lets us in
    status = run_capture(pw_login, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "hello-pw") != NULL, "ssh with the password from /etc/shadow");
    setenv("DROPBEAR_PASSWORD", "wrong", 1);
    status = run_capture(pw_login, out, sizeof(out));
    check(!exited_with(status, 0) && strstr(out, "hello-pw") == NULL, "ssh with a wrong password is refused");
    unsetenv("DROPBEAR_PASSWORD");
    kill(server, SIGTERM);
    waitpid(server, &status, 0);
}

static void test_net(void)
{
    check(socket(AF_APPLETALK, SOCK_STREAM, 0) == -1 && errno == EAFNOSUPPORT, "socket rejects other families");
    check(socket(AF_INET, 42, 0) == -1 && errno == EINVAL, "socket rejects unknown types");
    check(listen(STDIN_FILENO, 1) == -1 && errno == ENOTSOCK, "listen on a non-socket gives ENOTSOCK");
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    check(RAW6(SYS_SENDTO, u, 0xffff800000000000ULL, 10, 0, 0, 0) == -EFAULT, "sendto checks the buffer");
    check(RAW3(SYS_CONNECT, u, 16, 16) == -EFAULT, "connect checks the address");
    close(u);

    // two processes that get each other's socket numbers: a socket's end must not make the next one with its number readable
    pid_t churn = fork();
    int readable = 0;
    for (int i = 0; i < 20000; i++)
    {
        struct pollfd p = { .fd = socket(AF_INET, SOCK_DGRAM, 0), .events = POLLIN };
        readable += poll(&p, 1, 0) != 0;
        close(p.fd);
    }
    if (churn == 0)
        _exit(readable != 0);
    int churned = -1;
    waitpid(churn, &churned, 0);
    check(readable == 0 && exited_with(churned, 0), "a new socket has nothing to read, whatever had its number before");

    // TCP over the loopback interface
    struct sockaddr_in addr, peer;
    socklen_t len = sizeof(peer);
    int server = bound_socket(SOCK_STREAM, &addr);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    check(server >= 0 && addr.sin_port != 0 && listen(server, 4) == 0, "TCP socket bound to 127.0.0.1 and listening");
    check(connect(client, (struct sockaddr *)&addr, sizeof(addr)) == 0, "TCP connect to 127.0.0.1");
    int conn = accept(server, (struct sockaddr *)&peer, &len);
    struct sockaddr_in client_addr;
    socklen_t clen = sizeof(client_addr);
    getsockname(client, (struct sockaddr *)&client_addr, &clen);
    check(conn >= 0 && len == sizeof(peer) && peer.sin_port == client_addr.sin_port, "accept reports the client's address");

    char buf[64] = { 0 };
    check(write(client, "ping over tcp", 13) == 13 && read(conn, buf, sizeof(buf)) == 13
          && memcmp(buf, "ping over tcp", 13) == 0, "TCP data goes from client to server");
    check(send(conn, "pong", 4, 0) == 4 && recv(client, buf, sizeof(buf), 0) == 4 && memcmp(buf, "pong", 4) == 0,
          "and back");
    close(client);
    check(read(conn, buf, sizeof(buf)) == 0, "read gives end of file once the peer closes");
    close(conn);
    close(server);

    // IPv6 (M31b): TCP over ::1, then a link-local address that the card made itself
    struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT }, p6;
    int server6 = socket(AF_INET6, SOCK_STREAM, 0), client6 = socket(AF_INET6, SOCK_STREAM, 0);
    socklen_t len6 = sizeof(a6);
    check(server6 >= 0 && bind(server6, (struct sockaddr *)&a6, sizeof(a6)) == 0 && listen(server6, 4) == 0
          && getsockname(server6, (struct sockaddr *)&a6, &len6) == 0 && len6 == sizeof(a6) && a6.sin6_port != 0,
          "IPv6 TCP socket bound to ::1 and listening");
    check(connect(client6, (struct sockaddr *)&a6, sizeof(a6)) == 0, "TCP connect to ::1");
    len6 = sizeof(p6);
    int conn6 = accept(server6, (struct sockaddr *)&p6, &len6);
    char buf6[16] = { 0 };
    check(conn6 >= 0 && p6.sin6_family == AF_INET6 && memcmp(&p6.sin6_addr, &in6addr_loopback, 16) == 0
          && write(client6, "six", 3) == 3 && read(conn6, buf6, sizeof(buf6)) == 3 && memcmp(buf6, "six", 3) == 0,
          "IPv6 TCP accepts and carries data");
    close(client6);
    close(conn6);
    close(server6);
    struct addrinfo hints6 = { .ai_family = AF_INET6 }, *res6;
    check(getaddrinfo("localhost", NULL, &hints6, &res6) == 0 && res6->ai_family == AF_INET6, "localhost has an IPv6 address");
    freeaddrinfo(res6);

    // UDP, and poll
    struct sockaddr_in a_addr, b_addr, from;
    int a = bound_socket(SOCK_DGRAM, &a_addr), b = bound_socket(SOCK_DGRAM, &b_addr);
    struct pollfd p = { .fd = b, .events = POLLIN };
    check(poll(&p, 1, 0) == 0 && p.revents == 0, "poll: nothing to read yet");
    sendto(a, "datagram", 8, 0, (struct sockaddr *)&b_addr, sizeof(b_addr));
    check(poll(&p, 1, 1000) == 1 && p.revents == POLLIN, "poll: a datagram arrived");
    len = sizeof(from);
    check(recvfrom(b, buf, sizeof(buf), 0, (struct sockaddr *)&from, &len) == 8 && memcmp(buf, "datagram", 8) == 0
          && from.sin_port == a_addr.sin_port, "UDP recvfrom gets the data and the sender");
    check(recv(b, buf, sizeof(buf), MSG_DONTWAIT) == -1 && errno == EAGAIN, "MSG_DONTWAIT does not wait");
    close(a);
    close(b);

    int pid = fork();
    if (pid == 0)
        _exit(blocked_accept());
    usleep(200000);
    kill(pid, SIGINT);
    int status;
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGINT), "a signal ends a blocked accept");

    struct addrinfo hints = { .ai_family = AF_INET }, *res;
    check(getaddrinfo("localhost", NULL, &hints, &res) == 0
          && ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK), "localhost is in /etc/hosts");

    // QEMU's user network (Makefile): its gateway answers pings, and the three cards got
    // 10.0.2.15 to .17 over DHCP; the first pings the others across the network
    char out[1024];
    const char *hosts[] = { "10.0.2.2", "10.0.2.15", "10.0.2.16", "10.0.2.17" };
    for (int i = 0; i < 4; i++)
    {
        char *ping[] = { "/bin/ping", "-c", "1", (char *)hosts[i], NULL };
        status = run_capture(ping, out, sizeof(out));
        char what[64];
        snprintf(what, sizeof(what), "ping %s gets a reply", hosts[i]);
        check(exited_with(status, 0) && strstr(out, "64 bytes from") != NULL, what);
    }
    printf("%s", out);

    char *fetch[] = { "/bin/fetch", "http://10.0.2.100/", NULL };
    status = run_capture(fetch, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "hello from the host\n") == 0, "fetch gets a page over HTTP");
    char *moved[] = { "/bin/fetch", "http://10.0.2.100/moved", NULL };
    status = run_capture(moved, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "hello from the host\n") == 0, "fetch follows a redirect");
    char *loop[] = { "/bin/fetch", "http://10.0.2.100/loop", NULL };
    check(exited_with(run_capture(loop, out, sizeof(out)), 1), "fetch gives up on redirects without end");
    char *cut[] = { "/bin/fetch", "http://10.0.2.100/short", NULL };
    check(exited_with(run_capture(cut, out, sizeof(out)), 1), "fetch fails when the server sends less than it promised");
}

// ---- system services (M26f) ----

static void *stat_sleeper(void *tid)
{
    *(volatile int *)tid = gettid();
    sleep(30);
    return NULL;
}

static void test_services(void)
{
    // /proc and ps
    static char out[4096];
    char *ps[] = { "/bin/ps", NULL };
    int status = run_capture(ps, out, sizeof(out));
    char me[64];
    snprintf(me, sizeof(me), "%5d %5d root     R test\n", getpid(), getppid());
    check(exited_with(status, 0) && strstr(out, me) != NULL && strstr(out, " R ps\n") != NULL,
          "ps lists the processes from /proc");
    printf("%s", out);
    check(read_file("/proc/meminfo", out, sizeof(out)) > 0 && strncmp(out, "MemTotal: ", 10) == 0
          && strstr(out, "MemFree: ") != NULL && strstr(out, "MemAvailable: ") != NULL, "/proc/meminfo");
    // the busy time in /proc/stat never falls: not when a cpu that slept is woken, which one process does while another reads
    int wake[2], st = -1;
    check(pipe(wake) == 0, "a pipe to wake a cpu with");
    pid_t sleeper = fork();
    if (sleeper == 0) {
        close(wake[1]);
        while (read(wake[0], out, 1) == 1)
            ;
        _exit(0);
    }
    close(wake[0]);
    pid_t waker = fork();
    if (waker == 0) {
        struct timespec from, now;
        for (int i = 0; i < 50; i++) {
            clock_gettime(CLOCK_MONOTONIC, &from);
            do // not usleep: its timer would wake the other cpus too
                clock_gettime(CLOCK_MONOTONIC, &now);
            while (elapsed_ns(&from, &now) < 30000000);
            write(wake[1], "", 1);
        }
        _exit(0);
    }
    close(wake[1]);
    int statfd = open("/proc/stat", O_RDONLY), fell = 0, reads = 0;
    for (long last = 0, busy; waitpid(waker, &st, WNOHANG) == 0; last = busy, reads++) {
        ssize_t len = pread(statfd, out, sizeof(out) - 1, 0);
        out[len > 0 ? len : 0] = '\0';
        busy = -1;
        sscanf(out, "cpu %ld", &busy);
        fell += busy < last;
    }
    close(statfd);
    waitpid(sleeper, NULL, 0);
    if (fell > 0)
        printf("test: it fell %d times in %d reads\n", fell, reads);
    check(fell == 0 && reads > 100, "/proc/stat's busy time never falls");
    check(read_file("/proc/mounts", out, sizeof(out)) > 0 && strstr(out, " / ext2 rw") != NULL
          && strstr(out, "proc /proc proc rw") != NULL && strstr(out, " /boot vfat rw") != NULL, "/proc/mounts");
    char path[32], pidline[32];
    snprintf(path, sizeof(path), "/proc/%d/status", getpid());
    snprintf(pidline, sizeof(pidline), "\nPid:\t%d\n", getpid());
    check(read_file(path, out, sizeof(out)) > 0 && strstr(out, "Name:\ttest\n") != NULL && strstr(out, pidline) != NULL
          && read_file("/proc/self/status", out, sizeof(out)) > 0 && strstr(out, pidline) != NULL,
          "/proc/<pid>/status and /proc/self");
    char was[PATH_MAX], cwd[16] = "";
    check(getcwd(was, sizeof(was)) != NULL && chdir("/usr/share") == 0 && readlink("/proc/self/cwd", cwd, sizeof(cwd)) == 10 && strcmp(cwd, "/usr/share") == 0
          && access("/proc/self/cwd/associations", R_OK) == 0 && chdir(was) == 0, "/proc/self/cwd leads to the working directory");
    { // a thread that sleeps, and this one, which runs
        pthread_t sleeper;
        volatile int tid = 0;
        long number = 0;
        char state = 0, own = 0;
        check(pthread_create(&sleeper, NULL, stat_sleeper, (void *)&tid) == 0, "/proc/TID/stat: a thread");
        for (int i = 0; i < 100 && state != 'S'; i++)
        {
            usleep(10000);
            snprintf(path, sizeof(path), "/proc/%d/stat", tid);
            if (tid == 0 || read_file(path, out, sizeof(out)) <= 0 || sscanf(out, "%ld (%*[^)]) %c", &number, &state) != 2)
                state = 0;
        }
        check(state == 'S' && number == tid && read_file("/proc/self/stat", out, sizeof(out)) > 0 && sscanf(out, "%ld (%*[^)]) %c", &number, &own) == 2
              && number == getpid() && own == 'R', "/proc/TID/stat: asleep or running");
        pthread_cancel(sleeper);
        pthread_join(sleeper, NULL);
    }
    int pfd = open("/proc/meminfo", O_WRONLY); // root may open it, but nothing writes it
    check(open("/proc/99999/status", O_RDONLY) == -1 && errno == ENOENT && pfd >= 0 && write(pfd, "x", 1) == -1
          && errno == EROFS, "/proc: a missing pid; read only");
    close(pfd);

    // the DNS server from DHCP
    char target[64] = { 0 };
    check(readlink("/etc/resolv.conf", target, sizeof(target) - 1) > 0 && strcmp(target, "/proc/net/resolv.conf") == 0
          && read_file("/etc/resolv.conf", out, sizeof(out)) > 0 && strcmp(out, "nameserver 10.0.2.3\n") == 0,
          "resolv.conf holds the DNS server DHCP gave");

    // the card's address from DHCP, as the panel reads it
    check(read_file("/proc/net/status", out, sizeof(out)) > 0 && strncmp(out, "en1 10.0.2.15/24 10.0.2.2", 25) == 0,
          "/proc/net/status lists a card with its address and gateway");

    // netconf sets a fixed address on a card (en3 carries nothing else) and DHCP back
    char *fixed[] = { "/bin/netconf", "en3", "10.0.2.99/24", "10.0.2.2", NULL };
    status = run_capture(fixed, out, sizeof(out));
    check(exited_with(status, 0), "netconf sets a fixed address through /proc/net/config");
    check(read_file("/proc/net/status", out, sizeof(out)) > 0 && strstr(out, "en3 10.0.2.99/24 10.0.2.2\n") != NULL,
          "/proc/net/status shows the fixed address");
    // it is kept, with the DNS server in use, and set again as at boot
    struct stat kept;
    check(read_file("/etc/network", out, sizeof(out)) > 0 && strlen(out) > 17 && out[2] == ':' && strcmp(out + 17, " 10.0.2.99/24 10.0.2.2 10.0.2.3\n") == 0 && stat("/etc/network", &kept) == 0
          && (kept.st_mode & 0777) == 0644, "netconf keeps a fixed address in /etc/network, by the card's MAC");
    char *load[] = { "/bin/netconf", "load", NULL };
    write_file("/proc/net/config", "en3 10.0.2.98/24 10.0.2.2");
    status = run_capture(load, out, sizeof(out));
    check(exited_with(status, 0) && read_file("/proc/net/status", out, sizeof(out)) > 0 && strstr(out, "en3 10.0.2.99/24 10.0.2.2\n") != NULL
          && read_file("/etc/resolv.conf", out, sizeof(out)) > 0 && strcmp(out, "nameserver 10.0.2.3\n") == 0, "netconf load sets it again");
    // a line of an older netconf has the card's name: it works, and the next address takes its place
    write_file("/etc/network", "en3 10.0.2.96/24 10.0.2.2 10.0.2.3\n");
    status = run_capture(load, out, sizeof(out));
    bool named = exited_with(status, 0) && read_file("/proc/net/status", out, sizeof(out)) > 0 && strstr(out, "en3 10.0.2.96/24 10.0.2.2\n") != NULL;
    status = run_capture(fixed, out, sizeof(out));
    check(named && exited_with(status, 0) && read_file("/etc/network", out, sizeof(out)) > 0 && strstr(out, "en3") == NULL && strchr(out, '\n')[1] == '\0',
          "netconf load takes a card's name too, and one line a card is kept");
    char *two[] = { "/bin/netconf", "en3", "10.0.2.97/24\nen1", "10.0.2.2", NULL };
    status = run_capture(two, out, sizeof(out));
    check(exited_with(status, 1) && read_file("/etc/network", out, sizeof(out)) > 0 && strstr(out, "97") == NULL, "netconf takes one card at a time");
    char *bad[] = { "/bin/netconf", "en9", "dhcp", NULL };
    status = run_capture(bad, out, sizeof(out));
    char *worse[] = { "/bin/netconf", "en3", "10.0.2.99/40", "10.0.2.2", NULL };
    int status2 = run_capture(worse, out, sizeof(out));
    check(exited_with(status, 1) && exited_with(status2, 1), "netconf refuses an unknown card and a prefix that is not one");
    char *again[] = { "/bin/netconf", "en3", "dhcp", NULL };
    status = run_capture(again, out, sizeof(out));
    check(exited_with(status, 0) && read_file("/etc/network", out, sizeof(out)) == 0, "netconf gives a card back to DHCP, and forgets the address");
    unlink("/etc/network");

    // hashed passwords
    char hash[SHA512_CRYPT_MAX];
    check(sha512_crypt("Hello world!", "$6$saltstring", hash) != NULL
          && strcmp(hash, "$6$saltstring$svn8UoSVapNtMuq1ukKS4tPQd8iKwSMHWjl/O817G3uBnIFNjnQJuesI68u4OTLiBFdcbYEdFCoEOfaS35inz1") == 0
          && sha512_crypt("Hello world!", "$6$rounds=10000$saltstringsaltstring", hash) != NULL
          && strcmp(hash, "$6$rounds=10000$saltstringsaltst$OW1/O6BYHV6BcXZu8QVeXbDWra3Oeqh0sbHbbMCVNSnCM/UrjmM0Dp8vOuZeHBy/YTBmSK6H9qs/y3RnOaw5v.") == 0,
          "sha512-crypt gives the reference hashes");
    struct spwd *sp = getspnam("root");
    check(sp != NULL && strncmp(sp->sp_pwdp, "$6$", 3) == 0 && sha512_crypt("root", sp->sp_pwdp, hash) != NULL && strcmp(hash, sp->sp_pwdp) == 0,
          "/etc/shadow holds a sha512-crypt hash, not the password");

    // the clock: clock_settime, SNTP (tools/test-host.py serves 2030-07-01 10:00:00 UTC), the time zone
    struct timespec before, mono0, mono1;
    clock_gettime(CLOCK_REALTIME, &before);
    clock_gettime(CLOCK_MONOTONIC, &mono0);
    capture_uid = 1000;
    char *settime[] = { "/bin/ntpdate", "10.0.2.2", "12300", NULL };
    status = run_capture(settime, out, sizeof(out));
    capture_uid = -1;
    check(exited_with(status, 1) && time(NULL) < 1909130400, "ntpdate as a user: clock_settime refuses");
    status = run_capture(settime, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "clock set from 10.0.2.2") != NULL, "ntpdate syncs the clock over SNTP");
    // fetch over TLS (M31a): tools/https-test.py serves 10.0.2.100:443 with a certificate from the test CA
    char *https[] = { "/bin/fetch", "https://10.0.2.100/", NULL };
    status = run_capture(https, out, sizeof(out));
    check(!exited_with(status, 0) && strstr(out, "hello over TLS") == NULL, "fetch https refuses a certificate no trusted root signed");
    setenv("FETCH_CA", "/etc/ssl/test-ca.pem", 1);
    status = run_capture(https, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "hello over TLS") != NULL, "fetch https verifies the chain and the IP name, and gets the page");
    char *down[] = { "/bin/fetch", "https://10.0.2.100/down", NULL };
    status = run_capture(down, out, sizeof(out));
    check(exited_with(status, 1) && strstr(out, "hello") == NULL, "fetch refuses a redirect from https to http");
    unsetenv("FETCH_CA");
    char *date[] = { "/bin/date", NULL };
    status = run_capture(date, out, sizeof(out));
    check(exited_with(status, 0) && strncmp(out, "Mon Jul  1 12:00:0", 18) == 0 && strstr(out, " CEST 2030") != NULL,
          "date prints the local time after an SNTP sync");
    printf("test: %s", out);
    test_ssh(); // after date: its ten refused logins take more than the seconds date allows
    clock_gettime(CLOCK_MONOTONIC, &mono1);
    struct timespec back = { before.tv_sec + (mono1.tv_sec - mono0.tv_sec), before.tv_nsec };
    check(clock_settime(CLOCK_REALTIME, &back) == 0 && time(NULL) < 1909130400, "clock_settime sets the clock back");

    // USB hot plug: test-host.py plugs a mouse in and moves it
    int fd = open("/dev/input", O_RDONLY);
    struct { int64_t sec, usec; uint16_t type, code; int32_t value; } ev[16]; // struct sys_input_event
    while (fd >= 0 && read(fd, ev, sizeof(ev)) > 0)
        ; // what is left from other tests
    printf("test: plug a mouse in\n");
    fflush(stdout);
    int moved = 0;
    for (int t = 0; t < 300 && !moved && fd >= 0; t++) // up to 30 s
    {
        long n = read(fd, ev, sizeof(ev));
        for (long i = 0; i < n / (long)sizeof(ev[0]); i++)
            moved |= ev[i].type == 2; // EV_REL
        if (!moved)
            usleep(100000);
    }
    printf("test: mouse done\n");
    check(moved, "a mouse plugged in after boot works");
    close(fd);
}

static void test_shell(void)
{
    char out[256];

    char *pipeline[] = { "/bin/sh", "-c", "echo one two three | wc", NULL };
    int status = run_capture(pipeline, out, sizeof(out));
    long lines = 0, words = 0, chars = 0;
    check(exited_with(status, 0) && sscanf(out, "%ld %ld %ld", &lines, &words, &chars) == 3 && lines == 1 && words == 3
          && chars == 14, "sh -c 'echo one two three | wc'");

    char *three[] = { "/bin/sh", "-c", "cat /etc/motd | cat | wc", NULL };
    status = run_capture(three, out, sizeof(out));
    check(exited_with(status, 0) && sscanf(out, "%ld", &lines) == 1 && lines == 1, "three-stage pipeline");

    char *missing[] = { "/bin/sh", "-c", "nope", NULL };
    status = run_capture(missing, out, sizeof(out));
    check(exited_with(status, 127), "sh: unknown command exits 127");
}

// removes path and, if it is a directory, everything under it
static void remove_tree(const char *path)
{
    DIR *dir = opendir(path);
    struct dirent *d;
    while (dir != NULL && (d = readdir(dir)) != NULL)
    {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0)
            continue;
        char child[512];
        snprintf(child, sizeof(child), "%s/%s", path, d->d_name);
        remove_tree(child);
    }
    if (dir != NULL)
    {
        closedir(dir);
        rmdir(path);
    }
    else
        unlink(path);
}

static void test_ports(void)
{
    char out[256];
    char *lua[] = { "/bin/lua", "-e",
            "print(string.format('%d %.2f %s', 6 * 7, 1 / 4, ('x'):rep(3)))"
            " print(pcall(error, 'boom'))"
            " local t = {3, 1, 2} table.sort(t) print(table.concat(t, ','))"
            " local f = io.open('/tmp/lua', 'w') f:write('file') f:close()"
            " print(io.open('/tmp/lua'):read('a'), os.remove('/tmp/lua'))", NULL };
    int status = run_capture(lua, out, sizeof(out));

    check(exited_with(status, 0) && strcmp(out, "42 0.25 xxx\nfalse\tboom\n1,2,3\nfile\ttrue\n") == 0,
        "lua: floats, error (longjmp), tables, file I/O");

    // ports are PIE programs linked against /lib/libc.so: print lives in lua itself, io.stdout's
    // FILE in libc.so, and both move between runs (16+ random bits each)
    char *addrs[] = { "/bin/lua", "-e", "print(print) print(io.stdout)", NULL };
    char a[128], b[128];
    int sa = run_capture(addrs, a, sizeof(a)), sb = run_capture(addrs, b, sizeof(b));
    char *a2 = strchr(a, '\n'), *b2 = strchr(b, '\n');
    check(exited_with(sa, 0) && exited_with(sb, 0) && a2 != NULL && b2 != NULL
          && (a2 - a != b2 - b || strncmp(a, b, a2 - a) != 0) && strcmp(a2, b2) != 0,
          "dynamic linking: lua and libc.so load somewhere else each run");

    // git, run by dash: a repository with one commit
    remove_tree("/tmp/repo"); // left by an interrupted run
    char *git[] = { "/bin/dash", "-c", "mkdir /tmp/repo && cd /tmp/repo && git init -q && echo hi > f && git add f"
                    " && git -c user.name=t -c user.email=t@velos -c maintenance.auto=false -c gc.auto=0 commit -q -m first && git log --format=%s"
                    " && git clone -q /tmp/repo /tmp/repo/copy && cat copy/f", NULL };
    status = run_capture(git, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "first\nhi\n") == 0, "git: init, add, commit, log, a clone on this machine");
    remove_tree("/tmp/repo");

    // git over https (tools/https-test.py), with a certificate from the test CA
    remove_tree("/tmp/cloned");
    char *clone[] = { "/usr/bin/git", "clone", "-q", "https://10.0.2.100/git/repo.git", "/tmp/cloned", NULL };
    status = run_capture(clone, out, sizeof(out));
    check(!exited_with(status, 0) && access("/tmp/cloned/file", F_OK) != 0, "git clone over https refuses a certificate no trusted root signed");
    setenv("GIT_SSL_CAINFO", "/etc/ssl/test-ca.pem", 1);
    status = run_capture(clone, out, sizeof(out));
    char *cloned[] = { "/bin/dash", "-c", "cd /tmp/cloned && cat file && git log --format=%s && git fetch -q && echo fetched", NULL };
    check(exited_with(status, 0) && exited_with(run_capture(cloned, out, sizeof(out)), 0) && strcmp(out, "over TLS\nfirst\nfetched\n") == 0,
          "git clone and fetch over https");
    unsetenv("GIT_SSL_CAINFO");
    remove_tree("/tmp/cloned");

    // clang and ld.lld, as the kernel build uses them: freestanding, with clang's own headers
    char *cc[] = { "/bin/dash", "-c", "cd /tmp && clang --target=x86_64-unknown-none -ffreestanding -O2 -c cc.c"
                   " && ld.lld -e answer cc.o -o cc && echo ok", NULL };
    status = write_file("/tmp/cc.c", "#include <stdint.h>\nuint64_t answer(void) { return UINT64_C(42); }\n") == 0
             ? run_capture(cc, out, sizeof(out)) : -1;
    struct stat st;
    check(exited_with(status, 0) && strcmp(out, "ok\n") == 0 && stat("/tmp/cc", &st) == 0 && st.st_size > 0,
          "clang compiles and ld.lld links a freestanding C file");
    unlink("/tmp/cc.c");
    unlink("/tmp/cc.o");
    unlink("/tmp/cc");
}

// ---- packages (M25) ----

// M35a: the command-line ports run: each program round-trips or reports its version (dash runs the pipes)
static void cli_check(const char *script, const char *want, const char *name)
{
    char out[256];
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "exec 2>&1; %s", script);
    char *argv[] = { "/bin/dash", "-c", cmd, NULL };
    int status = run_capture(argv, out, sizeof(out));
    int ok = exited_with(status, 0) && strstr(out, want) != NULL;
    if (!ok)
        printf("  %s: status %d, got \"%s\"\n", name, status, out);
    check(ok, name);
}

// the biggest ports, each a group of its own: aarch64's test runs them, too (M44)
static void test_browser(void)
{
    static char out[16384];
    int status;
    char *web[] = { "/bin/wm", "/bin/test", "--wm-browser", NULL };
    status = run_capture(web, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "wm-browser: ok\n") == 0, "NetSurf: a page's title, style sheet and script, in a window");
}

static void test_qt(void)
{
    static char out[16384];
    int status;
    char *qtwm[] = { "/bin/wm", "/bin/test", "--qt-panel", "+", "qttest", "--selftest", NULL };
    mkdir("/tmp/qtsay", 0700); // M64: what the screen reader hears of Qt
    const char *run_dir = getenv("XDG_RUNTIME_DIR");
    char kept_dir[128];
    snprintf(kept_dir, sizeof(kept_dir), "%s", run_dir ? run_dir : "");
    setenv("XDG_RUNTIME_DIR", "/tmp/qtsay", 1);
    pid_t hears = fork();
    if (hears == 0)
    {
        dup2(open("/tmp/qtsay/said", O_WRONLY | O_CREAT | O_TRUNC, 0600), STDOUT_FILENO);
        execl("/bin/reader", "reader", "--print", (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 50 && access("/tmp/qtsay/reader", F_OK) < 0; i++)
        usleep(100000);
    status = run_capture(qtwm, out, sizeof(out));
    kill(hears, SIGTERM);
    waitpid(hears, NULL, 0);
    if (run_dir)
        setenv("XDG_RUNTIME_DIR", kept_dir, 1);
    else
        unsetenv("XDG_RUNTIME_DIR");
    static char said[4096];
    said[0] = '\0';
    read_file("/tmp/qtsay/said", said, sizeof(said));
    check(strstr(said, "Qt test\n") && strstr(said, "text field, from qt\n"), "screen reader: a Qt window's title, and the field with the keys");
    if (strstr(said, "text field, from qt\n") == NULL)
        printf("test: the reader heard: %s\n", said);
    sh("rm -rf /tmp/qtsay");
    check(exited_with(status, 0) && strstr(out, "qttest: themed\n") && strstr(out, "qttest: pasted from vel\n")
          && strstr(out, "qt-panel: ok\n"), "Qt: a Widgets window in the theme's colours, its menus in the panel, text copied both ways with libvui's clipboard");
    printf("%s", out);
}

static void test_python(void)
{
    cli_check("/usr/bin/python3 -c \"import json, re, os; print(json.dumps({'a': len(re.findall('o', 'foo'))}))\"", "{\"a\": 2}", "python runs a script that imports json, re and os");
    cli_check("/usr/bin/python3 -c \"import socket, select, struct, zlib, hashlib, subprocess, threading; t = threading.Thread(target=print, args=(zlib.crc32(b'a'),)); t.start(); t.join()\"", "3904355907", "python: socket, zlib, hashlib, subprocess and a thread");
}

// M35b: PHP's extensions that lean on a library or on the system, its programs, and php -S
static void test_php(void)
{
    sh("rm -rf /tmp/php; mkdir -p /tmp/php/www");
    write_file("/tmp/php/all.php",
               "<?php\n"
               "error_reporting(E_ALL);\n"
               "set_error_handler(function ($n, $text, $file, $line) { if (!(error_reporting() & $n)) return false; throw new ErrorException($text, 0, $n, $file, $line); });\n"
               "function same($got, $want, $what) { if ($got !== $want) { echo \"$what: \", var_export($got, true), \"\\n\"; exit(1); } }\n"
               "same(json_encode(['a' => preg_match_all('/\\pL/u', 'při')]), '{\"a\":3}', 'json, pcre');\n"
               "same(mb_strtoupper('při'), 'PŘI', 'mbstring');\n"
               "same(iconv('UTF-8', 'ISO-8859-2', 'při'), \"p\\xf8i\", 'iconv');\n"
               "same(gzdecode(gzencode('hello')), 'hello', 'zlib');\n"
               "$db = new PDO('sqlite:/tmp/php/t.db'); $db->exec('create table t(x); insert into t values (6)');\n"
               "same($db->query('select x * 7 from t')->fetchColumn(), 42, 'pdo_sqlite');\n"
               "$d = new DOMDocument(); $d->loadXML('<a><b n=\"1\">při</b><b n=\"2\"/></a>');\n"
               "same((new DOMXPath($d))->evaluate('string(//b[@n=1])'), 'při', 'dom, xpath');\n"
               "same((string)simplexml_import_dom($d)->b[1]['n'], '2', 'simplexml');\n"
               "$h = Dom\\HTMLDocument::createFromString('<!DOCTYPE html><p class=x>hi'); same($h->querySelector('p.x')->textContent, 'hi', 'html');\n"
               "$w = new XMLWriter(); $w->openMemory(); $w->writeElement('q', '<'); $xml = $w->outputMemory(); same($xml, '<q>&lt;</q>', 'xmlwriter');\n"
               "$r = XMLReader::XML($xml); $r->read(); same($r->readString(), '<', 'xmlreader');\n"
               "$x = xml_parser_create(); xml_set_character_data_handler($x, function ($p, $s) use (&$text) { $text .= $s; });\n"
               "xml_parse($x, \"<?xml version='1.0' encoding='ISO-8859-2'?><a>p\\xf8i</a>\", true); same($text, 'při', 'xml');\n"
               "$g = imagecreatetruecolor(64, 48); imagefill($g, 0, 0, 0x3060c0);\n"
               "imagettftext($g, 20, 0, 4, 40, 0xffffff, '/usr/share/fonts/noto/NotoSans-Regular.ttf', 'Ag');\n"
               "same(count(array_unique(array_map(fn($i) => imagecolorat($g, $i % 64, intdiv($i, 64)), range(0, 64 * 48 - 1)))) > 8, true, 'text in a picture');\n"
               "same(imagesx(imagescale($g, 32, 24)), 32, 'imagescale');\n"
               "foreach (['png', 'jpeg', 'webp', 'gif'] as $t) {\n"
               "    ob_start(); ('image' . $t)($g); $i = imagecreatefromstring(ob_get_clean());\n"
               "    $c = imagecolorsforindex($i, imagecolorat($i, 1, 1)); same([imagesx($i), abs($c['blue'] - 0xc0) < 12, abs($c['red'] - 0x30) < 12], [64, true, true], $t);\n"
               "}\n"
               "same(function_exists('exif_read_data'), true, 'exif');\n"
               "mysqli_report(MYSQLI_REPORT_OFF); $my = mysqli_init(); same([@$my->real_connect('127.0.0.1', 'me', '', '', 9), $my->connect_errno], [false, 2002], 'mysqli');\n" // no server in VEL OS to ask
               "same(array_diff(['mysql', 'pgsql', 'sqlite'], PDO::getAvailableDrivers()), [], 'pdo drivers');\n"
               "$key = random_bytes(32); $iv = random_bytes(12);\n"
               "$box = openssl_encrypt('secret', 'aes-256-gcm', $key, 0, $iv, $tag);\n"
               "same(openssl_decrypt($box, 'aes-256-gcm', $key, 0, $iv, $tag), 'secret', 'openssl');\n"
               "same(password_verify('pw', password_hash('pw', PASSWORD_BCRYPT, ['cost' => 4])), true, 'password_hash');\n"
               "same(password_verify('pw', crypt('pw', '$6$salt$')), true, 'crypt');\n"
               "$f = new Fiber(function ($x) { return Fiber::suspend($x + 1) * 2; });\n"
               "same($f->start(1), 2, 'fiber'); $f->resume(21); same($f->getReturn(), 42, 'fiber');\n"
               "function deep($n) { return $n ? deep($n - 1) + 1 : 0; } same(deep(50000), 50000, 'recursion');\n"
               "same(shell_exec('echo out | cat'), \"out\\n\", 'shell_exec');\n"
               "$p = proc_open(['cat'], [['pipe', 'r'], ['pipe', 'w']], $io);\n"
               "fwrite($io[0], 'through cat'); fclose($io[0]); same(stream_get_contents($io[1]), 'through cat', 'proc_open'); same(proc_close($p), 0, 'proc_close');\n"
               "$pid = pcntl_fork(); if ($pid === 0) exit(7); pcntl_waitpid($pid, $s); same(pcntl_wexitstatus($s), 7, 'pcntl');\n"
               "same((new DateTime('2026-07-01 12:00', new DateTimeZone('Europe/Prague')))->getTimestamp(), 1782900000, 'date');\n"
               "$a = new Phar('/tmp/php/a.phar'); $a['i.php'] = '<?php return 5;'; unset($a); same(include 'phar:///tmp/php/a.phar/i.php', 5, 'phar');\n"
               "echo \"all of it\\n\";\n");
    check(works("out=$(php -d phar.readonly=0 /tmp/php/all.php); [ \"$out\" = 'all of it' ] || { echo \"$out\"; exit 1; }"),
          "php: its extensions (XML and pictures among them), fibers, programs it starts, and a phar archive");
    write_file("/tmp/php/www/index.php", "<?php header('X-By: php'); echo strrev($_POST['q'] ?? 'none');\n");
    check(works("cd /tmp/php; php -S 127.0.0.1:8090 -t www > server.log 2>&1 & server=$!\n"
                "i=0; until [ \"$(curl -s -d q=olleh http://127.0.0.1:8090/)\" = hello ]; do i=$((i + 1)); [ $i -lt 50 ] || { cat /tmp/php/server.log; kill $server; exit 1; }; sleep 0.1; done\n"
                "[ \"$(php -r 'echo file_get_contents(\"http://127.0.0.1:8090/\"); $c = curl_init(\"http://127.0.0.1:8090/\"); curl_exec($c);')\" = enonenon ]; ok=$?\n"
                "kill $server; exit $ok"), "php -S serves a page, and php fetches it with its streams and with curl");
    sh("rm -rf /tmp/php");
}

static void test_cli_ports(void)
{
    write_file("/tmp/z.txt", "hello\n");
    cli_check("cd /tmp && /usr/bin/gzip -c z.txt > z.gz && /usr/bin/gzip -dc z.gz", "hello", "gzip packs and unpacks a file");
    cli_check("cd /tmp && /usr/bin/gzip -c z.txt | /usr/bin/gzip -dc", "hello", "gzip works through a pipe");
    cli_check("/usr/bin/xz --version", "xz (XZ Utils) 5.6.4", "xz reports its version");
    cli_check("cd /tmp && /usr/bin/zstd -q -c z.txt > z.zst && /usr/bin/zstd -q -dc z.zst", "hello", "zstd packs and unpacks a file");
    cli_check("cd /tmp && /usr/bin/tar cf z.tar z.txt && /usr/bin/tar tf z.tar", "z.txt", "tar writes and lists an archive");
    cli_check("cd /tmp && /usr/bin/less z.txt", "hello", "less pages a file to a pipe like cat");
    cli_check("/usr/bin/nano --version", "GNU nano", "nano reports its version");
    cli_check("/usr/bin/tmux -V", "tmux 3.5a", "tmux reports its version");
    cli_check("/usr/bin/curl --version", "mbedTLS", "curl reports its version and its TLS library");
    cli_check("/usr/bin/tree -L 1 /etc 2>/dev/null", "/etc", "tree lists a directory");
    cli_check("/usr/bin/wget --version >/tmp/w.txt 2>/dev/null; read l < /tmp/w.txt; echo $l", "GNU Wget 1.24.5", "wget reports its version");
    cli_check("/usr/bin/file /etc/motd 2>&1", "ASCII text", "file identifies a text file");
    cli_check("printf '.TH T 1\\n.SH NAME\\nt - a test\\n' > /tmp/t.1; /usr/bin/mandoc -T ascii /tmp/t.1 2>&1", "a test", "mandoc formats a man page");
    cli_check("unset LANG; exec /usr/bin/man -c umount", "take a mounted disk", "man shows VEL OS's own pages, without a LANG too");
    cli_check("/usr/bin/perl -Mstrict -Mwarnings -MList::Util=sum -e 'print sum(1..4), qq(\\n)' >/tmp/p.out 2>/tmp/p.err; exec 3</tmp/p.err; read e1 <&3; read e2 <&3; read o < /tmp/p.out; echo $o $e2", "10", "perl runs a script with strict, warnings and List::Util");
    cli_check("/usr/bin/rsync --version >/tmp/r.txt 2>/dev/null; read l < /tmp/r.txt; echo $l", "rsync version 3.3.0", "rsync reports its version");
    cli_check("/usr/bin/vim --version >/tmp/v.txt 2>/dev/null; read l < /tmp/v.txt; echo $l", "VIM", "vim reports its version");
    cli_check("cd /tmp && /usr/bin/vim -es -u NONE -c \"s/hello/vim/\" -c wq z.txt 2>/dev/null; cat z.txt", "vim", "vim edits a file in ex mode");
    unlink("/tmp/z.txt");
    unlink("/tmp/z.gz");
    unlink("/tmp/z.tar");
    unlink("/tmp/z.xz");
    unlink("/tmp/z.zst");
}

// M36: vupdate installs a signed kernel next to the old one, and puts the old one back when the new one never
// reaches the greeter
static void sign_update(const char *dir, const uint8_t secret[64], const char *version, const char *kernel, int tamper)
{
    char path[128], manifest[400], hex[129];
    uint8_t hash[64], sig[64];
    crypto_sha512(hash, (const uint8_t *)kernel, strlen(kernel));
    for (int i = 0; i < 64; i++)
        sprintf(hex + 2 * i, "%02x", hash[i]);
    snprintf(manifest, sizeof(manifest), "version %s\nkernel %s\n", version, hex);
    crypto_ed25519_sign(sig, secret, (const uint8_t *)manifest, strlen(manifest));
    if (tamper)
        manifest[0] = 'V';
    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/manifest", dir);
    write_file(path, manifest);
    snprintf(path, sizeof(path), "%s/kernel", dir);
    write_file(path, kernel);
    snprintf(path, sizeof(path), "%s/manifest.sig", dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, sig, 64);
    close(fd);
}

static void test_vupdate(void)
{
    char out[256], text[64];
    sh("rm -rf /tmp/vu"); // the suite runs twice
    uint8_t seed[32] = { 7 }, secret[64], pub[32];
    crypto_ed25519_key_pair(secret, pub, seed);
    mkdir("/tmp/vu", 0755);
    mkdir("/tmp/vu/boot", 0755);
    mkdir("/tmp/vu/boot/limine", 0755);
    char keyhex[65];
    for (int i = 0; i < 32; i++)
        sprintf(keyhex + 2 * i, "%02x", pub[i]);
    write_file("/tmp/vu/key", keyhex);
    write_file("/tmp/vu/boot/kernel", "OLDKERNEL");
    write_file("/tmp/vu/boot/version", "1\n");
    write_file("/tmp/vu/boot/limine/limine.conf", "timeout: 2\n");
    setenv("VUPDATE_BOOT", "/tmp/vu/boot", 1);
    setenv("VUPDATE_KEY", "/tmp/vu/key", 1);

    sign_update("/tmp/vu/bad", secret, "2", "NEWKERNEL", 1);
    char *bad[] = { "/bin/vupdate", "install", "/tmp/vu/bad", NULL };
    int status = run_capture(bad, out, sizeof(out));
    read_file("/tmp/vu/boot/kernel", text, sizeof(text));
    check(exited_with(status, 1) && strcmp(text, "OLDKERNEL") == 0, "vupdate refuses a manifest whose signature does not match");

    sign_update("/tmp/vu/u2", secret, "2", "NEWKERNEL", 0);
    write_file("/tmp/vu/u2/kernel", "SWAPPED!!");
    char *swapped[] = { "/bin/vupdate", "install", "/tmp/vu/u2", NULL };
    status = run_capture(swapped, out, sizeof(out));
    read_file("/tmp/vu/boot/kernel", text, sizeof(text));
    check(exited_with(status, 1) && strcmp(text, "OLDKERNEL") == 0, "vupdate refuses a kernel that is not the one the manifest hashes");

    write_file("/tmp/vu/u2/kernel", "NEWKERNEL");
    char *check_cmd[] = { "/bin/vupdate", "check", "/tmp/vu/u2", NULL };
    status = run_capture(check_cmd, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "update available: 2") != NULL, "vupdate check sees the newer version");
    char *install[] = { "/bin/vupdate", "install", "/tmp/vu/u2", NULL };
    status = run_capture(install, out, sizeof(out));
    char old[64], limine[256];
    read_file("/tmp/vu/boot/kernel", text, sizeof(text));
    read_file("/tmp/vu/boot/kernel.old", old, sizeof(old));
    read_file("/tmp/vu/boot/limine/limine.conf", limine, sizeof(limine));
    check(exited_with(status, 0) && strcmp(text, "NEWKERNEL") == 0 && strcmp(old, "OLDKERNEL") == 0
          && access("/tmp/vu/boot/trying", F_OK) == 0 && strstr(limine, "kernel.old") != NULL,
          "vupdate install keeps the old kernel, starts a trial and adds the previous-kernel entry");

    char *boot[] = { "/bin/vupdate", "boot", NULL };
    int first = run_capture(boot, out, sizeof(out)), second = run_capture(boot, out, sizeof(out));
    read_file("/tmp/vu/boot/kernel", text, sizeof(text));
    check(exited_with(first, 0) && exited_with(second, 0) && strcmp(text, "NEWKERNEL") == 0,
          "two unconfirmed boots leave the new kernel in place");
    int third = run_capture(boot, out, sizeof(out));
    read_file("/tmp/vu/boot/kernel", text, sizeof(text));
    read_file("/tmp/vu/boot/version", old, sizeof(old));
    check(exited_with(third, 3) && strcmp(text, "OLDKERNEL") == 0 && atoi(old) == 1 && access("/tmp/vu/boot/trying", F_OK) != 0,
          "the third boot without a confirmation puts the old kernel and version back");

    status = run_capture(install, out, sizeof(out));
    char *confirm[] = { "/bin/vupdate", "confirm", NULL };
    int confirmed = run_capture(confirm, out, sizeof(out));
    char *state[] = { "/bin/vupdate", "status", NULL };
    run_capture(state, out, sizeof(out));
    check(exited_with(status, 0) && exited_with(confirmed, 0) && strcmp(out, "version 2\n") == 0
          && access("/tmp/vu/boot/trying", F_OK) != 0, "vupdate confirm ends the trial and keeps the new kernel");
    // M36f: a machine with Secure Boot takes signed sets only, each in a folder of its own
    static const char *const files[] = { "limine.efi", "limine.conf", "kernel", "vboot.efi" };
    char manifest[1200] = "version 3\n", path[128], hex[129];
    uint8_t hash[64], sig[64];
    mkdir("/tmp/vu/EFI", 0755), mkdir("/tmp/vu/EFI/BOOT", 0755), mkdir("/tmp/vu/EFI/vel", 0755), mkdir("/tmp/vu/EFI/vel/v2", 0755), mkdir("/tmp/vu/u3", 0755);
    write_file("/tmp/vu/EFI/vel/current", "v2");
    write_file("/tmp/vu/EFI/BOOT/BOOTX64.EFI", "OLDVBOOT");
    sign_update("/tmp/vu/u4", secret, "4", "NEWKERNEL", 0);
    char *plain[] = { "/bin/vupdate", "install", "/tmp/vu/u4", NULL }, *set[] = { "/bin/vupdate", "install", "/tmp/vu/u3", NULL };
    status = run_capture(plain, out, sizeof(out));
    read_file("/tmp/vu/EFI/vel/current", text, sizeof(text));
    check(exited_with(status, 1) && strcmp(text, "v2") == 0, "vupdate: with Secure Boot an update without a signed set is refused");
    for (int i = 0; i < 4; i++)
    {
        snprintf(path, sizeof(path), "/tmp/vu/u3/set-3-%s", files[i]);
        write_file(path, files[i]);
        crypto_sha512(hash, (const uint8_t *)files[i], strlen(files[i]));
        for (int k = 0; k < 64; k++)
            sprintf(hex + 2 * k, "%02x", hash[k]);
        snprintf(manifest + strlen(manifest), sizeof(manifest) - strlen(manifest), "set %s %s\n", files[i], hex);
    }
    crypto_ed25519_sign(sig, secret, (const uint8_t *)manifest, strlen(manifest));
    write_file("/tmp/vu/u3/manifest", manifest);
    int fd = open("/tmp/vu/u3/manifest.sig", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, sig, 64);
    close(fd);
    write_file("/tmp/vu/u3/set-3-vboot.efi", "SWAPPED");
    status = run_capture(set, out, sizeof(out));
    read_file("/tmp/vu/EFI/vel/current", text, sizeof(text));
    check(exited_with(status, 1) && strcmp(text, "v2") == 0 && access("/tmp/vu/EFI/vel/v3", F_OK) != 0, "vupdate: a set with one other file is refused and leaves nothing");
    write_file("/tmp/vu/u3/set-3-vboot.efi", "vboot.efi");
    status = run_capture(set, out, sizeof(out));
    read_file("/tmp/vu/EFI/vel/current", text, sizeof(text));
    read_file("/tmp/vu/EFI/vel/previous", old, sizeof(old));
    read_file("/tmp/vu/EFI/BOOT/BOOTX64.EFI", limine, sizeof(limine));
    check(exited_with(status, 0) && strcmp(text, "v3") == 0 && strcmp(old, "v2") == 0 && access("/tmp/vu/EFI/vel/v3/kernel", F_OK) == 0 && access("/tmp/vu/boot/trying", F_OK) == 0
          && strcmp(limine, "OLDVBOOT") == 0, "vupdate: a signed set gets its own folder and is on trial; the firmware's file waits");
    confirmed = run_capture(confirm, out, sizeof(out));
    read_file("/tmp/vu/EFI/BOOT/BOOTX64.EFI", limine, sizeof(limine));
    check(exited_with(confirmed, 0) && strcmp(limine, "vboot.efi") == 0, "vupdate confirm then renews the file the firmware starts");
    unsetenv("VUPDATE_BOOT");
    unsetenv("VUPDATE_KEY");
}

// vpkg cmd [name]; returns its wait status, its stdout in out
static int vpkg(const char *cmd, const char *name, char *out, size_t size)
{
    char *argv[] = { "/bin/vpkg", (char *)cmd, (char *)name, NULL };
    return run_capture(argv, out, size);
}

// points /etc/vpkg.conf at one of make test's repositories (tools/test-repo.sh)
static void use_repo(const char *name)
{
    char conf[128];
    snprintf(conf, sizeof(conf), "repo = http://10.0.2.100/test-repo/%s\n", name);
    write_file("/etc/vpkg.conf", conf);
}

static void test_vpkg(void)
{
    char out[4096], conf[256], motd[512], motd_after[512];
    struct stat st;
    read_file("/etc/vpkg.conf", conf, sizeof(conf));

    check(exited_with(vpkg("list", NULL, out, sizeof(out)), 0) && strstr(out, "lua 5.4.7-1\n") != NULL
          && strstr(out, "zlib 1.3.1-1\n") != NULL, "vpkg list: the image's ports are installed packages");
    capture_uid = 1000;
    check(exited_with(vpkg("remove", "lua", out, sizeof(out)), 1) && stat("/bin/lua", &st) == 0,
          "vpkg remove needs root");
    capture_uid = -1;

    use_repo("good");
    check(exited_with(vpkg("remove", "lua", out, sizeof(out)), 0) && stat("/bin/lua", &st) == -1
          && exited_with(vpkg("list", NULL, out, sizeof(out)), 0) && strstr(out, "lua ") == NULL,
          "vpkg remove lua deletes its files");
    unlink("/var/cache/vpkg/index");
    check(exited_with(vpkg("index", NULL, out, sizeof(out)), 0) && stat("/var/cache/vpkg/index", &st) == 0 && stat("/bin/lua", &st) == -1, "vpkg index fetches the list and installs nothing");
    char *lua[] = { "/bin/lua", "-e", "print(6 * 7)", NULL };
    check(exited_with(vpkg("install", "lua", out, sizeof(out)), 0) && strstr(out, "installed lua 5.4.7-1\n") != NULL
          && exited_with(run_capture(lua, out, sizeof(out)), 0) && strcmp(out, "42\n") == 0
          && stat("/bin/lua", &st) == 0 && (st.st_mode & 07777) == 0755,
          "vpkg install lua downloads, verifies and installs it, and lua runs");
    check(exited_with(vpkg("install", "lua", out, sizeof(out)), 0) && strstr(out, "already installed") != NULL,
          "vpkg install leaves an installed package alone");

    check(exited_with(vpkg("install", "deptest", out, sizeof(out)), 0) && stat("/usr/share/deptest/data", &st) == 0
          && stat("/usr/share/deplib/data", &st) == 0 && (st.st_mode & 07777) == 0644,
          "vpkg install pulls in a dependency");
    check(exited_with(vpkg("remove", "deplib", out, sizeof(out)), 1) && stat("/usr/share/deplib/data", &st) == 0,
          "vpkg remove refuses a package another one needs");
    check(exited_with(vpkg("remove", "deptest", out, sizeof(out)), 0)
          && exited_with(vpkg("remove", "deplib", out, sizeof(out)), 0)
          && stat("/usr/share/deptest", &st) == -1 && stat("/usr/share/deplib", &st) == -1,
          "vpkg remove deletes the files and the directories it emptied");
    // M46b: files a power cut left behind are named in the package's journal, so the next install takes them over
    mkdir("/var/lib/vpkg/deplib", 0755);
    mkdir("/usr/share/deplib", 0755);
    write_file("/usr/share/deplib/data", "half\n");
    write_file("/var/lib/vpkg/deplib/journal", "/usr/share/deplib/data\n");
    char data[32] = "";
    check(exited_with(vpkg("install", "deplib", out, sizeof(out)), 0) && read_file("/usr/share/deplib/data", data, sizeof(data)) > 0
          && strcmp(data, "deplib\n") == 0 && access("/var/lib/vpkg/deplib/journal", F_OK) != 0,
          "vpkg: an install cut short is finished by the next one (its journal)");
    check(exited_with(vpkg("remove", "deplib", out, sizeof(out)), 0) && stat("/usr/share/deplib", &st) == -1, "vpkg: and removed again");
    check(exited_with(vpkg("install", "kinds", out, sizeof(out)), 0) && stat("/usr/sbin/kinds", &st) == 0 && (st.st_mode & 07777) == 0755
          && read_file("/usr/share/kinds/a", data, sizeof(data)) == 4 && read_file("/usr/share/kinds/b", data, sizeof(data)) == 4
          && stat("/var/cache/kinds", &st) == 0 && S_ISDIR(st.st_mode) && exited_with(vpkg("remove", "kinds", out, sizeof(out)), 0)
          && stat("/usr/share/kinds", &st) == -1, "vpkg: a package with a program in /usr/sbin, a file with two names and an empty folder");
    rmdir("/var/cache/kinds");

    read_file("/etc/motd", motd, sizeof(motd));
    check(exited_with(vpkg("install", "clash", out, sizeof(out)), 1) && read_file("/etc/motd", motd_after, sizeof(motd_after)) > 0
          && strcmp(motd, motd_after) == 0, "vpkg install refuses to overwrite a file of the system");

    // another root (vinstall's new disk), a set of packages, and what they would download
    char *rm[] = { "/usr/bin/rm", "-rf", "/tmp/vroot", NULL }, *plan[] = { "/bin/vpkg", "--root", "/tmp/vroot", "plan", "@some", NULL };
    char *into[] = { "/bin/vpkg", "--root", "/tmp/vroot", "install", "@some", NULL }, *from[] = { "/bin/vpkg", "--root", "/tmp/vroot", "remove", "deptest", "deplib", NULL };
    char *odd[] = { "/bin/vpkg", "--root", "/tmp/vroot", "install", "@../some", NULL };
    run_capture(rm, out, sizeof(out));
    mkdir("/tmp/vroot", 0755), mkdir("/tmp/vroot/usr", 0755), mkdir("/tmp/vroot/usr/share", 0755), mkdir("/tmp/vroot/usr/share/vpkg", 0755);
    write_file("/tmp/vroot/usr/share/vpkg/some", "deptest\n");
    check(exited_with(run_capture(plan, out, sizeof(out)), 0) && strstr(out, "to install: 2 packages, 1 MB") != NULL && access("/tmp/vroot/usr/share/deptest", F_OK) != 0,
          "vpkg --root plan: a set's packages and what they need, and nothing installed");
    check(exited_with(run_capture(into, out, sizeof(out)), 0) && read_file("/tmp/vroot/usr/share/deplib/data", data, sizeof(data)) > 0 && strcmp(data, "deplib\n") == 0
          && access("/tmp/vroot/var/lib/vpkg/deptest/files", F_OK) == 0 && access("/usr/share/deplib", F_OK) != 0 && access("/var/lib/vpkg/deptest", F_OK) != 0,
          "vpkg --root installs into that system and leaves the running one alone");
    check(exited_with(run_capture(plan, out, sizeof(out)), 0) && strstr(out, "to install: 0 packages, 0 MB") != NULL, "vpkg --root knows what that system has");
    check(exited_with(run_capture(odd, out, sizeof(out)), 1), "vpkg: a set's name can't lead elsewhere");
    check(exited_with(run_capture(from, out, sizeof(out)), 0) && access("/tmp/vroot/usr/share/deplib", F_OK) != 0 && access("/tmp/vroot/usr/share/vpkg/some", F_OK) == 0,
          "vpkg --root removes there too");
    run_capture(rm, out, sizeof(out));
    use_repo("bad-pkg");
    check(exited_with(vpkg("install", "deplib", out, sizeof(out)), 1) && stat("/usr/share/deplib", &st) == -1,
          "vpkg refuses a package changed on the server");
    use_repo("bad-index");
    check(exited_with(vpkg("install", "deplib", out, sizeof(out)), 1) && stat("/usr/share/deplib", &st) == -1,
          "vpkg refuses an index changed on the server");
    write_file("/etc/vpkg.conf", conf);
}

// the package base, the system itself: a made-up one (tools/test-repo.sh) over a record that owns two files of the test's
static void test_vpkg_base(void)
{
    char out[4096], conf[256], version[32] = "", text[32] = "";
    struct stat st;
    read_file("/etc/vpkg.conf", conf, sizeof(conf));
    read_file("/boot/boot/version", version, sizeof(version));
    check(exited_with(vpkg("list", NULL, out, sizeof(out)), 0) && strstr(out, "base ") != NULL && atoi(strstr(out, "base ") + 5) == atoi(version),
          "vpkg: the system is the package base, of the kernel's version");
    check(exited_with(vpkg("remove", "base", out, sizeof(out)), 1) && access("/bin/sh", F_OK) == 0, "vpkg refuses to remove base");

    check(rename("/var/lib/vpkg/base", "/var/lib/vpkg/.base-real") == 0, "vpkg base: the real record is put aside");
    mkdir("/var/lib/vpkg/base", 0755);
    mkdir("/usr/share/basetest", 0755);
    write_file("/usr/share/basetest/old", "old\n");
    write_file("/bin/basetest", "old\n");
    write_file("/var/lib/vpkg/base/PKGINFO", "name = base\nversion = 1\n");
    write_file("/var/lib/vpkg/base/files", "/bin/basetest\n/usr/share/basetest/old\n");
    use_repo("base");
    check(exited_with(vpkg("install", "deplib", out, sizeof(out)), 1) && access("/usr/share/deplib", F_OK) != 0
          && access("/usr/share/basetest/new", F_OK) != 0, "vpkg refuses a base newer than the kernel, and what was built with it");
    write_file("/boot/boot/version", "1000000\n");
    write_file("/boot/boot/trying", "0\n");
    check(exited_with(vpkg("update", NULL, out, sizeof(out)), 1) && access("/usr/share/basetest/new", F_OK) != 0,
          "vpkg refuses a base whose kernel is still on trial");
    unlink("/boot/boot/trying");
    int status = vpkg("install", "deplib", out, sizeof(out));
    char *base = strstr(out, "installed base 1000000\n"), *dep = strstr(out, "installed deplib ");
    check(exited_with(status, 0) && base != NULL && dep != NULL && base < dep && strstr(out, "restart") != NULL, "vpkg installs the new base before the package");
    read_file("/bin/basetest", text, sizeof(text));
    check(strcmp(text, "new\n") == 0 && stat("/bin/basetest", &st) == 0 && (st.st_mode & 07777) == 04755 && st.st_uid == 0
          && access("/usr/share/basetest/new", F_OK) == 0 && access("/usr/share/basetest/old", F_OK) != 0,
          "vpkg base: files are renewed, setuid ones stay so, and those that went are gone");
    write_file("/var/lib/vpkg/base/PKGINFO", "name = base\nversion = 1000001\n");
    check(exited_with(vpkg("update", NULL, out, sizeof(out)), 0) && strstr(out, "installed base") == NULL, "vpkg never goes back to an older base");

    vpkg("remove", "deplib", out, sizeof(out));
    write_file("/boot/boot/version", version);
    write_file("/etc/vpkg.conf", conf);
    unlink("/bin/basetest"), unlink("/usr/share/basetest/new"), rmdir("/usr/share/basetest");
    unlink("/var/lib/vpkg/base/PKGINFO"), unlink("/var/lib/vpkg/base/files"), rmdir("/var/lib/vpkg/base");
    check(rename("/var/lib/vpkg/.base-real", "/var/lib/vpkg/base") == 0, "vpkg base: the real record is back");
}

// M36b: vupdate fetch downloads the update the repository's signed manifest names, and checks it before it writes
static void test_vupdate_fetch(void)
{
    char out[256], text[64], old[64];
    mkdir("/tmp/vf", 0755);
    mkdir("/tmp/vf/boot", 0755);
    mkdir("/tmp/vf/boot/limine", 0755);
    write_file("/tmp/vf/boot/kernel", "OLDKERNEL");
    write_file("/tmp/vf/boot/version", "1\n");
    write_file("/tmp/vf/boot/limine/limine.conf", "timeout: 2\n");
    setenv("VUPDATE_BOOT", "/tmp/vf/boot", 1);

    char *bad[] = { "/bin/vupdate", "fetch", "http://10.0.2.100/test-repo/bad-pkg/update", NULL };
    int status = run_capture(bad, out, sizeof(out));
    read_file("/tmp/vf/boot/kernel", text, sizeof(text));
    check(exited_with(status, 1) && strcmp(text, "OLDKERNEL") == 0, "vupdate fetch refuses a kernel changed after the manifest was signed");

    char *look[] = { "/bin/vupdate", "check", "http://10.0.2.100/test-repo/good/update", NULL };
    status = run_capture(look, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "update available: 1000") != NULL, "vupdate check reads the repository's update manifest");

    use_repo("good"); // no argument: the repo line of /etc/vpkg.conf plus /update
    char *plain[] = { "/bin/vupdate", "check", NULL }; // M36c: what the vupdate-check service runs; the store reads its answer from the file
    char result[64];
    struct stat rst;
    status = run_capture(plain, out, sizeof(out));
    read_file("/var/cache/vupdate-check/result", result, sizeof(result));
    check(exited_with(status, 0) && stat("/var/cache/vupdate-check/result", &rst) == 0 && (rst.st_mode & 0777) == 0644 && strncmp(result, "update available: 1000\nsigned 1", 31) == 0, // M46b: and when it was signed
          "vupdate check with no argument asks the configured repository and leaves its answer for the panel and the store");
    char *good[] = { "/bin/vupdate", "fetch", NULL };
    status = run_capture(good, out, sizeof(out));
    read_file("/tmp/vf/boot/kernel", text, sizeof(text));
    read_file("/tmp/vf/boot/kernel.old", old, sizeof(old));
    check(exited_with(status, 0) && strcmp(text, "FETCHED KERNEL\n") == 0 && strcmp(old, "OLDKERNEL") == 0,
          "vupdate fetch installs the repository's kernel and keeps the old one");

    status = run_capture(good, out, sizeof(out));
    check(exited_with(status, 1), "vupdate fetch refuses a version that is not newer (a replayed manifest)");
    unsetenv("VUPDATE_BOOT");
}

// M46b: an update's key list, signed by the root key, revokes the package key: the repository that key signed is
// refused from then on, and neither an older list nor a forged one is taken. The image's list is put back afterwards.
static void test_key_revocation(void)
{
    char out[256], conf[256];
    read_file("/etc/vpkg.conf", conf, sizeof(conf));
    mkdir("/tmp/oldkeys", 0755);
    mkdir("/tmp/forged", 0755);
    check(copy_file("/etc/vpkg.keys", "/tmp/oldkeys/keys") == 0 && copy_file("/etc/vpkg.keys.sig", "/tmp/oldkeys/keys.sig") == 0,
          "keys: the image has a key list");
    use_repo("good");
    check(exited_with(vpkg("update", NULL, out, sizeof(out)), 0), "keys: the package key in the root key's list signs the index");
    char *take[] = { "/bin/vupdate", "keys", "http://10.0.2.100/test-repo/revoke", NULL };
    int status = run_capture(take, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "key list 2 installed") != NULL, "keys: vupdate installs a newer list the root key signed");
    check(exited_with(vpkg("update", NULL, out, sizeof(out)), 1), "keys: an index signed by the revoked key is refused");
    char *back[] = { "/bin/vupdate", "keys", "/tmp/oldkeys", NULL };
    check(exited_with(run_capture(back, out, sizeof(out)), 1), "keys: an older list is refused (no rolling back a revocation)");
    write_file("/tmp/forged/keys", "serial 9\n");
    copy_file("/tmp/oldkeys/keys.sig", "/tmp/forged/keys.sig");
    char *forged[] = { "/bin/vupdate", "keys", "/tmp/forged", NULL };
    check(exited_with(run_capture(forged, out, sizeof(out)), 1), "keys: a list the root key did not sign is refused");
    copy_file("/tmp/oldkeys/keys", "/etc/vpkg.keys");
    copy_file("/tmp/oldkeys/keys.sig", "/etc/vpkg.keys.sig");
    check(exited_with(vpkg("update", NULL, out, sizeof(out)), 0), "keys: the image's list is back");
    write_file("/etc/vpkg.conf", conf);
}

// a network with two printers, on the socket s: "Office 2.OG" (its address only when asked for) and "Old", which takes no PDF
static void mdns_printers(int s)
{
    static const uint8_t list[] =
        "\0\0\x84\0\0\0\0\2\0\0\0\2"
        "\4_ipp\4_tcp\5local\0" "\0\x0c\0\1\0\0\0\x78\0\x0e" "\x0bOffice 2.OG\xc0\x0c"          // at 12: PTR; its name at 39
        "\xc0\x0c" "\0\x0c\0\1\0\0\0\x78\0\6" "\3Old\xc0\x0c"                                       // PTR; its name at 65
        "\xc0\x27" "\0\x21\0\1\0\0\0\x78\0\x10" "\0\0\0\0\2\x77" "\7printer\xc0\x16"               // SRV: port 631, printer.local
        "\xc0\x27" "\0\x10\0\1\0\0\0\x78\0\x30" "\x0crp=ipp/print" "\x22pdl=image/urf,application/pdf,x/yy";
    static const uint8_t old[] =
        "\0\0\x84\0\0\0\0\3\0\0\0\0"
        "\3Old\4_ipp\4_tcp\5local\0" "\0\x21\0\1\0\0\0\x78\0\x0b" "\0\0\0\0\2\x77" "\2o1\xc0\x1a"  // SRV: o1.local
        "\xc0\x0c" "\0\x10\0\1\0\0\0\x78\0\x0e" "\x0dpdl=image/urf"
        "\2o1\xc0\x1a" "\0\1\0\1\0\0\0\x78\0\4" "\x0a\1\1\1";
    static const uint8_t address[] = "\0\0\x84\0\0\0\0\1\0\0\0\0" "\7printer\5local\0" "\0\1\0\1\0\0\0\x78\0\4" "\xc0\xa8\7\x09";
    for (uint8_t q[512];;)
    {
        struct sockaddr_in from;
        socklen_t len = sizeof(from);
        ssize_t n = recvfrom(s, q, sizeof(q), 0, (struct sockaddr *)&from, &len);
        if (n < 13)
            continue;
#define SAY(m) sendto(s, m, sizeof(m) - 1, 0, (struct sockaddr *)&from, len)
        sendto(s, "\0\0\x84\0\0\0\xff\xff\0\0\0\0\xc0\x0c", 14, 0, (struct sockaddr *)&from, len); // a name that is itself
        if (q[12] == 4)
            SAY(list);
        else if (q[12] == 3)
            SAY(old);
        else if (q[12] == 7)
            SAY(address);
#undef SAY
    }
}

// M43: printing to make test's IPP printer (tools/ipp-printer.py at 10.0.2.101:631): lp and lpstat, and Edit and the image
// viewer printing as their Print commands do. The printer keeps a job "processing" for 3 s; make test checks the PDFs after
static void test_print(void)
{
    const char *printer = "ipp://10.0.2.101:631/ipp/print";
    char out[512], want[64];
    char *lp[] = { "/bin/lp", "-d", (char *)printer, "/etc/motd", NULL };
    int status = run_capture(lp, out, sizeof(out));
    int job = 0;
    check(exited_with(status, 0) && sscanf(out, "request id is %d", &job) == 1 && job > 0, "lp: the printer takes a text file (as a PDF)");
    char *lpstat[] = { "/bin/lpstat", "-d", (char *)printer, NULL };
    status = run_capture(lpstat, out, sizeof(out));
    snprintf(want, sizeof(want), "%d processing motd\n", job);
    check(exited_with(status, 0) && strstr(out, want) != NULL, "lpstat: lists the job while it prints");
    sleep(4);
    status = run_capture(lpstat, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, want) == NULL, "lpstat: and not once it is done");
    char *edit[] = { "/bin/edit", "--print", (char *)printer, "/etc/motd", NULL };
    status = run_capture(edit, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "edit: printed job ") != NULL, "edit: File > Print sends the document");
    char *view[] = { "/bin/view", "--print", (char *)printer, "/usr/share/images/gradient.png", NULL };
    status = run_capture(view, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "view: printed job ") != NULL, "view: Ctrl+P sends the picture");
    // printers found: two answer, as real ones do (compressed names, the address asked for apart), one of them can't take a PDF; and rubbish
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(5354), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    bool bound = bind(s, (struct sockaddr *)&me, sizeof(me)) == 0;
    pid_t responder = fork();
    if (responder == 0)
        mdns_printers(s);
    close(s);
    setenv("MDNS_SERVER", "127.0.0.1:5354", 1);
    char *lpfind[] = { "/bin/lpfind", NULL };
    status = run_capture(lpfind, out, sizeof(out));
    unsetenv("MDNS_SERVER");
    kill(responder, SIGKILL);
    waitpid(responder, NULL, 0);
    check(bound && exited_with(status, 0) && strcmp(out, "ipp://192.168.7.9:631/ipp/print\tOffice 2.OG\n") == 0, "lpfind: finds the network's printer that takes PDF");
    if (!exited_with(status, 0) || strncmp(out, "ipp://192.168.7.9:631/", 22) != 0)
        printf("test: lpfind said: %s\n", out);
    char *nowhere[] = { "/bin/lp", "-d", "ipp://10.0.2.2:9/ipp/print", "/etc/motd", NULL };
    check(exited_with(run_capture(nowhere, out, sizeof(out)), 1), "lp: a printer that does not answer is an error");
}


// ---- M22: what compilers and make need ----

// prints "open" if fd is open in a freshly exec'd program, else "closed" (test --fd FD)
static int fd_state_after_exec(int fd)
{
    char out[32], num[16];
    snprintf(num, sizeof(num), "%d", fd);
    char *argv[] = { "/bin/test", "--fd", num, NULL };
    run_capture(argv, out, sizeof(out));
    return strcmp(out, "open\n") == 0;
}

static int access_as_user(void)
{
    if (setgid(1000) < 0 || setuid(1000) < 0)
        return 1;
    return access("/etc/shadow", R_OK) == -1 && errno == EACCES && access("/etc/motd", R_OK) == 0 ? 0 : 1;
}

// M45a: fcntl record locks, supplementary groups, SIGPIPE on sockets
// M45b: shared anonymous memory and System V segments are seen across fork
static void test_shared_memory(void)
{
    int *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap(MAP_SHARED | MAP_ANONYMOUS)");
    if (p == MAP_FAILED)
        return;
    *p = 1;
    pid_t pid = fork();
    if (pid == 0)
    {
        *p = 42;
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    check(*p == 42, "a child's write to shared anonymous memory reaches the parent");
    munmap(p, 4096);

    int id = shmget(IPC_PRIVATE, 10000, IPC_CREAT | 0600);
    check(id >= 0, "shmget(IPC_PRIVATE)");
    char *s = shmat(id, NULL, 0);
    check(s != (char *)-1, "shmat");
    if (id < 0 || s == (char *)-1)
        return;
    strcpy(s + 9000, "segment");
    struct shmid_ds ds;
    check(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_segsz == 10000 && (ds.shm_perm.mode & 0777) == 0600,
          "shmctl(IPC_STAT): size and mode");
    pid = fork();
    if (pid == 0)
    {
        char *c = shmat(id, NULL, SHM_RDONLY);
        _exit(c != (char *)-1 && strcmp(c + 9000, "segment") == 0 ? 0 : 1);
    }
    int status;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "another process attaches the segment by its id");
    check(shmctl(id, IPC_RMID, NULL) == 0 && strcmp(s + 9000, "segment") == 0,
          "IPC_RMID: the memory stays while attached");
    check(shmat(id, NULL, 0) == (void *)-1 && errno == EINVAL, "IPC_RMID: the id is gone");
    check(shmdt(s) == 0 && shmdt(s) == -1, "shmdt");
    check(shmget(0x5e11, 4096, 0600) == -1 && errno == ENOENT, "shmget of a missing key: ENOENT");
    id = shmget(0x5e11, 4096, IPC_CREAT | 0600);
    check(id >= 0 && shmget(0x5e11, 4096, 0) == id && shmget(0x5e11, 4096, IPC_CREAT | IPC_EXCL | 0600) == -1
          && errno == EEXIST, "shmget by key: the same segment; IPC_EXCL");
    shmctl(id, IPC_RMID, NULL);
}

// M45b: the profiler, and a program that takes all the memory is killed while the rest goes on
static void test_memory_pressure(void)
{
    char buf[256] = { 0 };
    int fd = open("/proc/profile", O_RDONLY);
    check(fd >= 0 && read(fd, buf, sizeof(buf) - 1) > 0 && strstr(buf, " samples\n") != NULL, "/proc/profile");
    close(fd);

    pid_t pid = fork();
    if (pid == 0)
    {
        for (;;) // touches a page at a time until it is killed
        {
            char *p = mmap(NULL, 64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED)
                _exit(2);
            for (long i = 0; i < 64 << 20; i += 4096)
                p[i] = 1;
        }
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "a program that takes all the memory is killed");
    pid = fork();
    if (pid == 0)
        _exit(7);
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 7, "processes still start after the OOM kill");
}

// M47a: a POSIX shell script that copies, finds, greps, sorts, edits and patches files, with
// toybox's commands, runs unchanged
static void test_userland(void)
{
    static const char script[] =
        "set -e\n"
        "PATH=/bin:/usr/bin\n"
        "d=/tmp/userland; rm -rf $d 2>/dev/null || true; mkdir -p $d/src/sub && cd $d\n"
        "printf 'pear\\napple\\nfig\\n' > src/fruit.txt\n"
        "printf 'carrot\\n' > src/sub/veg.txt\n"
        "cp -r src copy && mv copy/fruit.txt copy/f.txt\n"
        "find copy -name '*.txt' | sort | xargs cat > all.txt\n"
        "grep -c . all.txt > count\n"
        "sort src/fruit.txt | head -n 2 | tail -n 1 > second\n"
        "sed 's/fig/plum/' src/fruit.txt > edited.txt\n"
        "diff -u src/fruit.txt edited.txt > fix.patch || true\n"
        "cp src/fruit.txt patched.txt && patch patched.txt < fix.patch > /dev/null\n"
        "cmp -s patched.txt edited.txt\n"
        "awk '{ n += length($0) } END { print n }' all.txt > chars\n"
        "chmod 600 count && stat -c %a count > mode\n"
        "echo $(cat count) $(cat second) $(cat chars) $(cat mode) $(wc -l < all.txt | tr -d ' ')\n";
    char *argv[] = { "/bin/dash", "-c", (char *)script, NULL };
    char out[256] = { 0 };
    int status = run_capture(argv, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "4 fig 18 600 4\n") == 0,
          "a shell script with cp, mv, find, xargs, grep, sort, head, tail, sed, diff, patch, cmp, awk, chmod, stat, tr");
    if (strcmp(out, "4 fig 18 600 4\n") != 0)
        printf("test: the script printed \"%s\"\n", out);

    // every toybox link is a command toybox was built with (its configuration drops what a dependency lacks)
    static const char links[] =
        "cd /usr/bin; toybox | tr ' ' '\\n' > /tmp/toybox-has; for c in *; do [ \"$(readlink $c)\" = toybox ] || continue; "
        "grep -qx $c /tmp/toybox-has || echo $c; done; rm /tmp/toybox-has; echo checked\n";
    char *lv[] = { "/bin/dash", "-c", (char *)links, NULL };
    memset(out, 0, sizeof(out));
    run_capture(lv, out, sizeof(out));
    check(strcmp(out, "checked\n") == 0, "every toybox link in /usr/bin is a built-in command");
    if (strcmp(out, "checked\n") != 0)
        printf("test: toybox lacks \"%s\"\n", out);
}

// M47b: projects build on VEL OS itself, with its own cc, from their usual one-line recipes

// M51c, M35b: nginx serves a page over TLS with a certificate openssl made, python fetches it and checks the certificate
static void test_web_server(void)
{
    check(works("set -e; rm -rf /tmp/web; mkdir -p /tmp/web/html /tmp/web/logs; cd /tmp/web; echo 'a page over https' > html/index.html\n"
                "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 30 -subj /CN=localhost"
                " -addext subjectAltName=DNS:localhost -keyout key.pem -out cert.pem\n"
                "openssl verify -CAfile cert.pem cert.pem"), "openssl makes a key and a certificate");
    write_file("/tmp/web/nginx.conf", "pid /tmp/web/nginx.pid;\nerror_log /tmp/web/error.log;\nworker_processes 2;\nevents { worker_connections 64; }\n"
               "http {\n access_log /tmp/web/access.log;\n client_body_temp_path /tmp/web/body;\n proxy_temp_path /tmp/web/proxy;\n gzip on;\n"
               " server {\n  listen 127.0.0.1:8443 ssl;\n  ssl_certificate /tmp/web/cert.pem;\n  ssl_certificate_key /tmp/web/key.pem;\n"
               "  root /tmp/web/html;\n  location / { rewrite ^/hello/(\\w+)$ /hello.php?name=$1 last; }\n"
               "  location ~ \\.php$ { include /etc/nginx/fastcgi.conf; fastcgi_pass unix:/run/php-fpm.sock; }\n }\n}\n");
    check(works("/usr/sbin/nginx -c /tmp/web/nginx.conf && sleep 1 && kill -0 $(cat /tmp/web/nginx.pid) || { cat /tmp/web/error.log; exit 1; }"), "nginx starts, with two workers");
    check(works("cd /tmp/web && python3 -c \"\nimport ssl, urllib.request\nc = ssl.create_default_context(cafile='cert.pem')\n"
                "assert urllib.request.urlopen('https://localhost:8443/', context=c).read() == b'a page over https\\n'\n"
                "try:\n    urllib.request.urlopen('https://localhost:8443/')\n    raise SystemExit('an unknown certificate was taken')\n"
                "except urllib.error.URLError: pass\n\""), "python fetches a page over https from it, and not without knowing the certificate");
    check(works("cd /tmp/web && php -r '$get = fn($tls) => @file_get_contents(\"https://localhost:8443/\", false, stream_context_create([\"ssl\" => $tls]));"
                " exit($get([\"cafile\" => \"cert.pem\"]) === \"a page over https\\n\" && $get([]) === false ? 0 : 1);'"), "php does, too");
    write_file("/tmp/web/html/hello.php", "<?php session_save_path('/tmp'); session_start(); $n = $_SESSION['n'] = ($_SESSION['n'] ?? 0) + 1;\n"
               "echo \"$_GET[name] \", strlen($_POST['q'] ?? ''), \" $n \", posix_getuid(), ' ', $_SERVER['HTTPS'];\n");
    check(works("cd /tmp/web; php-fpm && head -c 200000 /dev/zero | tr '\\0' x > big\n"
                "get() { curl -s --cacert cert.pem -b jar -c jar \"$@\"; }\n"
                "a=$(get --data-urlencode q@big https://localhost:8443/hello/velos); b=$(get https://localhost:8443/hello/again)\n"
                "for i in 1 2 3 4 5 6 7 8 9 10 11 12; do curl -s --cacert cert.pem \"https://localhost:8443/hello/n$i\" > out$i & done; wait %2 %3 %4 %5 %6 %7 %8 %9 %10 %11 %12 %1\n"
                "[ \"$a|$b\" = 'velos 200000 1 65534 on|again 0 2 65534 on' ] && [ \"$(cat out1 out12)\" = 'n1 0 1 65534 onn12 0 1 65534 on' ]; ok=$?\n"
                "[ $ok = 0 ] || { echo \"$a|$b\"; cat out1 out12 /var/log/php-fpm.log error.log; }\n"
                "kill -QUIT $(cat /run/php-fpm.pid); i=0; while [ -e /run/php-fpm.pid ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done; rm -f /tmp/sess_*; [ $ok = 0 ] && [ ! -e /run/php-fpm.pid ]"),
          "php-fpm answers nginx: rewritten addresses, a big form, a session, twelve at once, as nobody");
    check(works("kill -QUIT $(cat /tmp/web/nginx.pid); i=0; while [ -e /tmp/web/nginx.pid ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done; [ ! -e /tmp/web/nginx.pid ]"),
          "nginx ends when told to");
    sh("rm -rf /tmp/web");
}

// M60a: resource groups, directories laid over each other, and vrun with an image from a registry
static int group_child(int fd, int what)
{
    if (RAW2(SYS_GROUP, SYS_GROUP_JOIN, fd) < 0)
        return 9;
    if (what == 0) // more memory than its group may have
    {
        size_t n = 64 << 20;
        char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (size_t i = 0; i < n; i += 4096)
            p[i] = 1;
        return 0;
    }
    if (what == 1) // more processes; how many it got
    {
        int n = 0;
        for (; n < 20; n++)
        {
            int pid = fork();
            if (pid == 0)
                pause(), _exit(0);
            if (pid < 0)
                break;
        }
        return errno == EAGAIN ? n : 99;
    }
    struct timespec a, b;
    volatile uint64_t x = 0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    do
    {
        for (int i = 0; i < 100000; i++)
            x++;
        clock_gettime(CLOCK_MONOTONIC, &b);
    } while (b.tv_sec * 1000 + b.tv_nsec / 1000000 - a.tv_sec * 1000 - a.tv_nsec / 1000000 < 1500);
    return 0;
}

static int in_group(int what, struct sys_group *g)
{
    int fd = (int)RAW3(SYS_GROUP, SYS_GROUP_NEW, 0, g), st = -1;
    if (fd < 0)
        return -1;
    int pid = fork();
    if (pid == 0)
        _exit(group_child(fd, what));
    waitpid(pid, &st, 0);
    RAW3(SYS_GROUP, SYS_GROUP_GET, fd, g);
    RAW4(SYS_GROUP, SYS_GROUP_KILL, fd, 0, SIGKILL);
    close(fd);
    return st;
}

static void test_containers(void)
{
    struct sys_group g = { .memory_max = 16 << 20 };
    int st = in_group(0, &g);
    check(killed_by(st, SIGKILL) && g.killed == 1 && g.tasks == 0 && g.memory == 0, "a group's memory limit ends the process that passes it");
    g = (struct sys_group){ .tasks_max = 6 };
    st = in_group(1, &g);
    check(exited_with(st, 5) && g.tasks == 5, "a group has no more processes than it may");
    g = (struct sys_group){ .cpu_max = 200 };
    st = in_group(2, &g);
    check(exited_with(st, 0) && g.cpu_ns > 150000000 && g.cpu_ns < 550000000, "a group at 0.2 processors gets about a fifth of one");
    if (g.cpu_ns <= 150000000 || g.cpu_ns >= 550000000)
        printf("test: it had %llu ms of 1500\n", (unsigned long long)g.cpu_ns / 1000000);

    // directories laid over each other: two layers and a top
    check(works("set -e; rm -rf /var/ov; mkdir -p /var/ov/top /var/ov/a/d /var/ov/b/d /var/ov/at; cd /var/ov; echo one > b/one; echo two > b/two; echo b > b/d/b; "
                "echo a > a/d/a; echo newer > a/one; touch a/.wh.two; ln -s one b/link; echo keep > b/keep; mkdir b/full; echo x > b/full/x"), "the layers are made");
    check(RAW3(SYS_OVERLAY, "/var/ov/top:/var/ov/a:/var/ov/b", "/var/ov/at", 0) == 0, "directories are laid over each other");
    check(works("cd /var/ov/at; set -e; [ \"$(cat one)\" = newer ]; [ ! -e two ]; [ \"$(cat d/a d/b | tr -d '\\n')\" = ab ]; [ \"$(cat link)\" = newer ]; [ \"$(ls | tr '\\n' ' ')\" = 'd full keep link one ' ]"),
          "what is on top hides what is below, and a layer's whiteout the file of its name");
    check(works("cd /var/ov/at; set -e; echo more >> keep; [ \"$(cat keep | tr '\\n' ' ')\" = 'keep more ' ]; [ \"$(cat ../b/keep)\" = keep ]; rm one; [ ! -e one ]; [ -e ../a/one ]; "
                "echo again > one; [ \"$(cat one)\" = again ]; rm -r d; [ ! -e d ]; mkdir d; [ -z \"$(ls d)\" ]; rm -r full; [ ! -e full ]; mv keep moved; [ ! -e keep ]; "
                "[ \"$(head -n1 moved)\" = keep ]; mkdir n; mv moved n/m; mv n o; cat o/m | grep -q more; chmod 600 link; echo two > two; ln two three; echo x >> three; grep -q x two; "
                "[ ! -e ../b/three ]; [ ! -e ../a/three ]; ! ls -a | grep -q '[.]wh[.]'"),
          "changes go to the top directory alone: appending, removing, making again, moving, linking");
    int fd = open("/var/ov/at/one", O_RDWR);
    char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m != MAP_FAILED)
        m[0] = 'A';
    check(m != MAP_FAILED && RAW1(SYS_UMOUNT, "/var/ov/at") == -EBUSY, "it stays while a file of it is open");
    munmap(m, 4096);
    close(fd);
    cli_check("cat /var/ov/top/one", "Again", "what a mapping changes is in the top directory");
    check(RAW1(SYS_UMOUNT, "/var/ov/at") == 0 && works("[ -z \"$(ls /var/ov/at)\" ]"), "it comes off again");
    check(RAW3(SYS_OVERLAY, "/var/ov/top:/var/ov/a", "/var/ov/at", SYS_OVERLAY_RDONLY) == 0 && works("cd /var/ov/at; ! echo x > one; ! rm two; ! mkdir x; [ ! -e x ]; [ -e two ]")
          && RAW1(SYS_UMOUNT, "/var/ov/at") == 0, "nothing changes in a read-only one");
    check(RAW2(SYS_BIND_DIR, "/etc/motd", "/var/ov/a/one") == 0 && works("cmp /etc/motd /var/ov/a/one") && RAW1(SYS_UMOUNT, "/var/ov/a/one") == 0
          && works("[ \"$(cat /var/ov/a/one)\" = newer ]"), "a file shows another while it is bound there");
    sh("rm -rf /var/ov");

    // an image in two layers behind a registry of our own, over HTTPS
    sh("rm -f /tmp/lt /tmp/ll; echo x > /tmp/lt; chmod 600 /tmp/lt; ln -s lt /tmp/ll");
    struct stat ls;
    check(fchmodat(AT_FDCWD, "/tmp/ll", 0777, AT_SYMLINK_NOFOLLOW) < 0 && errno == EOPNOTSUPP && lchown("/tmp/ll", 1000, 1000) == 0
          && stat("/tmp/lt", &ls) == 0 && ls.st_uid == 0 && (ls.st_mode & 07777) == 0600, "changing a link leaves what it points to alone");
    sh("rm -f /tmp/lt /tmp/ll");
    check(works("set -e; rm -rf /tmp/ct /var/lib/vrun; mkdir -p /tmp/ct/base/bin /tmp/ct/base/lib /tmp/ct/base/usr/bin /tmp/ct/base/etc /tmp/ct/base/tmp /tmp/ct/web/usr/sbin /tmp/ct/web/etc/nginx /tmp/ct/web/www"
                " /tmp/ct/web/var/log/nginx /tmp/ct/web/var/cache/nginx /tmp/ct/web/run; cd /tmp/ct; cp /lib/ld.so /lib/lib*.so base/lib/; cp /bin/dash base/bin/sh; cp /bin/fetch base/bin/; cp /usr/bin/toybox base/usr/bin/; "
                "for c in cat ls echo sleep head wc id kill grep dd touch rm mkdir ps seq; do if [ -e /bin/$c ]; then cp /bin/$c base/bin/; else ln -s toybox base/usr/bin/$c; fi; done; echo old > base/etc/old; cp /etc/passwd /etc/group base/etc/; cp /usr/sbin/nginx web/usr/sbin/; echo 'from the container' > web/www/index.html; touch web/etc/.wh.old; "
                "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 30 -subj /CN=localhost -addext subjectAltName=DNS:localhost -keyout key.pem -out cert.pem; "
                "tar -czf base.tgz -C base .; tar -czf web.tgz -C web ."), "two layers are packed");
    write_file("/tmp/ct/registry.py", "import hashlib, http.server, json, ssl\nblobs = {}\ndef add(b):\n    d = 'sha256:' + hashlib.sha256(b).hexdigest()\n    blobs[d] = b\n    return {'digest': d, 'size': len(b)}\n"
               "import platform\narch = 'arm64' if platform.machine() in ('aarch64', 'arm64') else 'amd64'\n"
               "base, web = (add(open('/tmp/ct/' + n, 'rb').read()) for n in ('base.tgz', 'web.tgz'))\n"
               "def image(os, layers, cmd):\n    c = add(json.dumps({'os': os, 'architecture': arch, 'config': {'Cmd': cmd, 'Env': ['WHO=image', 'PATH=/bin:/usr/bin:/usr/sbin'], 'WorkingDir': '/'}}).encode())\n"
               "    return add(json.dumps({'schemaVersion': 2, 'config': c, 'layers': layers}).encode())\n"
               "web = image('velos', [base, web], ['nginx', '-c', '/www/nginx.conf', '-g', 'daemon off;'])\nlinux = image('linux', [base], ['sh'])\n"
               "both = add(json.dumps({'schemaVersion': 2, 'manifests': [dict(linux, platform={'os': 'linux', 'architecture': arch}), dict(web, platform={'os': 'velos', 'architecture': arch})]}).encode())\n"
               "tags = {'web': both['digest'], 'linux': linux['digest'], 'broken': 'sha256:' + '0' * 64}\nblobs[tags['broken']] = b'{}'\n"
               "class H(http.server.BaseHTTPRequestHandler):\n    def do_GET(self):\n        kind, ref = self.path.split('/')[-2:]\n        b = blobs.get(tags.get(self.path.split('/')[2]) if kind == 'manifests' and ref == 'latest' else ref)\n"
               "        self.send_response(200 if b is not None else 404)\n        self.send_header('Content-Length', str(len(b or b'')))\n        self.end_headers()\n        self.wfile.write(b or b'')\n    def log_message(self, *a): pass\n"
               "s = http.server.ThreadingHTTPServer(('127.0.0.1', 5443), H)\nc = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)\nc.load_cert_chain('/tmp/ct/cert.pem', '/tmp/ct/key.pem')\n"
               "s.socket = c.wrap_socket(s.socket, server_side=True)\nopen('/tmp/ct/up', 'w').close()\ns.serve_forever()\n");
    int registry = fork();
    if (registry == 0)
    {
        execl("/usr/bin/python3", "python3", "/tmp/ct/registry.py", NULL);
        _exit(127);
    }
    setenv("CURL_CA_BUNDLE", "/tmp/ct/cert.pem", 1);
    check(works("i=0; while [ ! -e /tmp/ct/up ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i+1)); done; vrun pull localhost:5443/web && vrun images | grep -qx localhost:5443/web:latest"),
          "vrun gets an image from a registry over HTTPS");
    check(works("! vrun pull localhost:5443/linux 2> /tmp/ct/e; grep -q 'programs for linux' /tmp/ct/e; ! vrun pull localhost:5443/broken@sha256:$(printf '0%.0s' $(seq 64)) 2> /tmp/ct/e; grep -q 'is not sha256' /tmp/ct/e"),
          "it refuses a Linux image, and one that is not what its digest says");
    kill(registry, SIGKILL);
    waitpid(registry, NULL, 0);
    unsetenv("CURL_CA_BUNDLE");
    cli_check("vrun run --rm localhost:5443/web sh -c 'echo $WHO; [ ! -e /etc/old ] && ls / | grep -c .; ls /proc | grep -c \"^[0-9]\"'", "image\n", "a program runs in a container, with the image's environment");
    check(works("vrun run --rm -e A=b --name one localhost:5443/web sh -c 'set -e; [ $A = b ]; [ ! -e /var/lib/vrun ]; [ ! -e /dev/vda ]; echo x > /dev/null; echo y > /made; [ -c /dev/zero ]; "
                "! kill -0 1 2>/dev/null; ! echo off > /proc/net/firewall; grep -q one /etc/hosts; ! grep -q vrun /proc/mounts' && ! vrun ps | grep -q one"),
          "it sees its own tree and processes only, may not touch the machine's settings, and is gone when it ends");
    check(works("[ \"$(vrun run --rm --read-only localhost:5443/web sh -c 'touch /x 2>/dev/null || echo ro; echo t > /tmp/t && cat /tmp/t' | tr '\\n' ' ')\" = 'ro t ' ]"), "--read-only leaves it /tmp");
    mkdir("/tmp/ct/www", 0755);
    write_file("/tmp/ct/www/nginx.conf", "pid /run/nginx.pid;\nerror_log stderr;\nworker_processes 1;\nevents { worker_connections 64; }\nhttp {\n access_log off;\n server { listen 80; location / { root /www; } }\n}\n");
    sh("cp /tmp/ct/web/www/index.html /tmp/ct/www/");
    check(works("set -e; vrun run -d --name web1 -m 64m -p 127.0.0.1:8081:80 -v /tmp/ct/www:/www:ro localhost:5443/web; vrun run -d --name web2 -v /tmp/ct/www:/www localhost:5443/web; sleep 1; [ $(vrun ps | grep -c running) = 2 ]"),
          "two containers of the image run nginx, both on port 80");
    check(works("set -e; a=$(vrun ps | grep web1 | grep -o '10[.]88[.]0[.][0-9]*'); b=$(vrun ps | grep web2 | grep -o '10[.]88[.]0[.][0-9]*'); [ \"$a\" != \"$b\" ]; "
                "[ \"$(fetch http://$a/)\" = 'from the container' ]; [ \"$(fetch http://$b/)\" = 'from the container' ]; [ \"$(fetch http://127.0.0.1:8081/)\" = 'from the container' ]; "
                "! fetch http://127.0.0.1:80/ 2>/dev/null; vrun run --rm localhost:5443/web fetch http://$a/ | grep -q container; "
                "! vrun run --rm localhost:5443/web fetch http://127.0.0.1:8081/ 2>/dev/null; ! vrun run --rm --net none localhost:5443/web fetch http://$a/ 2>/dev/null"),
          "each has an address of its own; a published port leads there, and localhost inside is the container");
    check(works("[ $(ls /var/lib/vrun/layers | grep -c .) = 2 ] && [ ! -e /var/lib/vrun/containers/web1/changes/usr/sbin/nginx ] && ! vrun run --rm -v /tmp/ct/www:/www:ro localhost:5443/web sh -c 'echo x > /www/index.html' 2>/dev/null"),
          "they share the image's two layers; a read-only directory stays as it is");
    check(works("vrun run --name fat -m 32m localhost:5443/web sh -c 'sleep 30 & a=; while :; do a=$a$a$a$(seq 5000); done' > /tmp/ct/fat 2>&1; [ $? = 137 ] && grep -q 'over its memory limit' /tmp/ct/fat; "
                "a=$(vrun ps | grep web1 | grep -o '10[.]88[.]0[.][0-9]*'); [ \"$(fetch http://$a/)\" = 'from the container' ] && vrun ps | grep fat | grep -q 'ended 137'"),
          "a memory limit ends that container alone");
    check(works("set -e; vrun stats | grep -q web2; vrun stop web1 web2; ! vrun ps | grep -q running; vrun start web2; sleep 1; fetch http://$(vrun ps | grep web2 | grep -o '10[.]88[.]0[.][0-9]*')/ | grep -q container; "
                "vrun stop web2; vrun rm web1 web2 fat; vrun rmi localhost:5443/web; [ -z \"$(ls /var/lib/vrun/layers)\" ]; ! grep -q vrun /proc/mounts"),
          "containers stop, start again and are removed, and nothing stays mounted");
    write_file("/tmp/ct/config.json", "{\"ociVersion\":\"1.0.2\",\"root\":{\"path\":\"base\"},\"process\":{\"user\":{\"uid\":1000,\"gid\":1000},\"cwd\":\"/tmp\",\"env\":[\"PATH=/bin:/usr/bin\"],"
               "\"args\":[\"sh\",\"-c\",\"echo $$ > /mine/pid; exit $(id -u | grep -c 1000)7\"]},\"mounts\":[{\"type\":\"proc\",\"destination\":\"/proc\"},{\"type\":\"tmpfs\",\"destination\":\"/mine\"}],"
               "\"linux\":{\"resources\":{\"pids\":{\"limit\":8}}}}\n");
    check(works("vrun bundle /tmp/ct b1; [ $? = 17 ] && [ ! -e /tmp/ct/base/mine/pid ] && ! grep -q /tmp/ct /proc/mounts"), "an OCI runtime bundle runs as its config.json says");
    sh("rm -rf /tmp/ct /var/lib/vrun");
}

// M51c: Redis, and PostgreSQL as an ordinary user (it refuses root): shared memory, semaphores, many processes
static void test_databases(void)
{
    check(works("set -e; mkdir -p /tmp/rd; cd /tmp/rd; redis-server --port 6390 --dir /tmp/rd --save '' --daemonize yes --logfile /tmp/rd/log\n"
                "i=0; until redis-cli -p 6390 ping 2>/dev/null | grep -q PONG || [ $i -gt 50 ]; do sleep 0.1; i=$((i+1)); done\n"
                "redis-cli -p 6390 set colour green; [ \"$(redis-cli -p 6390 get colour)\" = green ]\n"
                "redis-cli -p 6390 save; [ -s /tmp/rd/dump.rdb ]\n"
                "redis-cli -p 6390 shutdown nosave; sleep 1; rm -rf /tmp/rd"), "redis keeps a value, saves its data and shuts down");
    pid_t pid = fork();
    if (pid == 0)
    {
        if (setgid(1000) != 0 || setuid(1000) != 0)
            _exit(1);
        setenv("HOME", "/tmp", 1), setenv("PATH", "/usr/bin:/bin", 1), setenv("PGDATA", "/tmp/pg", 1), setenv("PGHOST", "/tmp", 1), setenv("PGPORT", "5439", 1);
        _exit(works("set -e; initdb -A trust -U me --locale=C -E UTF8 > /tmp/pg.log 2>&1 || { grep -v '^mlibc\\|^In func\\|^__ensure' /tmp/pg.log | tail -n 20; exit 1; }\n"
                    "pg_ctl -w -t 60 -l /tmp/pg.log -o '-k /tmp -c listen_addresses=127.0.0.1' start || { grep -v '^mlibc\\|^In func\\|^__ensure' /tmp/pg.log | tail -n 20; exit 1; }\n"
                    "psql -U me -d postgres -v ON_ERROR_STOP=1 -c 'create table t (n int primary key, s text)'"
                    " -c \"insert into t select i, 'row ' || i from generate_series(1, 5000) i\"\n"
                    "[ \"$(psql -U me -d postgres -Atc \"select count(*), max(s) from t where n % 2 = 0\")\" = '2500|row 998' ]\n"
                    "pg_ctl -w -m immediate stop; pg_ctl -w -l /tmp/pg.log -o '-k /tmp' start\n" // a crash: the journal must bring it back
                    "[ \"$(psql -U me -h 127.0.0.1 -d postgres -Atc 'select sum(n) from t')\" = 12502500 ]\n"
                    // PHP's two drivers, over the socket and over TLS
                    "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 30 -subj /CN=localhost -keyout /tmp/pg/server.key -out /tmp/pg/server.crt 2> /dev/null; chmod 600 /tmp/pg/server.key\n"
                    "psql -U me -d postgres -c 'alter system set ssl = on'; pg_ctl reload; sleep 1\n"
                    "[ \"$(php -r '$p = new PDO(\"pgsql:host=/tmp;port=5439;dbname=postgres;user=me\"); $q = $p->prepare(\"select s from t where n = ?\"); $q->execute([7]); echo $q->fetchColumn();"
                    " $c = pg_connect(\"host=127.0.0.1 port=5439 dbname=postgres user=me sslmode=require\");"
                    " echo pg_fetch_result(pg_query($c, \"select ssl from pg_stat_ssl where pid = pg_backend_pid()\"), 0, 0);')\" = 'row 7t' ]\n"
                    "pg_ctl -w -m fast stop; rm -rf /tmp/pg /tmp/pg.log") ? 0 : 1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "postgresql: a table, an index and a query, also after a crash, and from php over TLS");
    if (!exited_with(status, 0))
        works("grep -v '^mlibc\\|^In func\\|^__ensure' /tmp/pg.log | tail -n 30; exit 1"), sh("kill $(head -n 1 /tmp/pg/postmaster.pid); sleep 2; rm -rf /tmp/pg /tmp/pg.log");
}

// M35a, M35c, M35d
// a photo with each of Exif's eight orientations is the same picture turned or mirrored
static void photo_turned(void)
{
    int w = 0, h = 0, tw, th, bad = 0;
    works("cd /tmp && ffmpeg -v error -i /usr/share/images/gradient.png -y t.jpg");
    uint32_t *plain = vui_thumbnail("/tmp/t.jpg", 0, &w, &h);
    for (int o = 1; plain && o <= 8; o++)
    {
        char cmd[400]; // big-endian for the odd ones, little-endian for the others
        snprintf(cmd, sizeof(cmd), "cd /tmp && { head -c 2 t.jpg; printf '\\377\\341\\0\\042Exif\\0\\0%s'; tail -c +3 t.jpg; } > o.jpg",
                 o % 2 ? "MM\\0\\052\\0\\0\\0\\010\\0\\001\\001\\022\\0\\003\\0\\0\\0\\001\\0\\00N\\0\\0\\0\\0\\0\\0" : "II\\052\\0\\010\\0\\0\\0\\001\\0\\022\\001\\003\\0\\001\\0\\0\\0\\00N\\0\\0\\0\\0\\0\\0\\0");
        char *digit = strchr(cmd, 'N'); // of the octal \00N
        digit[0] = (char)('0' + o % 8);
        digit[-1] = (char)('0' + o / 8);
        works(cmd);
        uint32_t *px = vui_thumbnail("/tmp/o.jpg", 0, &tw, &th);
        bool ok = px && tw == (o > 4 ? h : w) && th == (o > 4 ? w : h);
        for (int y = 0; ok && y < h; y++)
            for (int x = 0; x < w && ok; x++) // where the file's x, y is seen (Exif: where its first row and column are)
            {
                int rx = w - 1 - x, ry = h - 1 - y;
                int at[9][2] = { { 0 }, { x, y }, { rx, y }, { rx, ry }, { x, ry }, { y, x }, { ry, x }, { ry, rx }, { y, rx } };
                ok = px[at[o][1] * tw + at[o][0]] == plain[y * w + x];
            }
        if (!ok)
            bad++, printf("test: orientation %d is wrong (%dx%d)\n", o, tw, th);
        free(px);
    }
    check(plain && w == 160 && h == 120 && bad == 0, "a photo is turned the way its camera was held");
    free(plain);
    works("rm -f /tmp/t.jpg /tmp/o.jpg");
}

static void test_media_ports(void)
{
    check(works("set -e; mkdir -p /tmp/mp; cd /tmp/mp\n"
                "ffmpeg -v error -f lavfi -i testsrc=duration=1:size=160x120:rate=10 -f lavfi -i sine=440:duration=1 -c:v mpeg4 -c:a aac -y v.mp4\n"
                "[ \"$(ffprobe -v error -show_entries stream=codec_name -of csv=p=0 v.mp4 | tr '\\n' ' ')\" = 'mpeg4 aac ' ]\n"
                "ffmpeg -v error -ss 0.5 -i v.mp4 -frames:v 1 -y f.png; file f.png | grep -q '160 x 120'"),
          "ffmpeg writes a film with sound, and takes a picture out of it");
    photo_turned();
    write_file("/tmp/mp/page", "%%MediaBox 0 0 200 100\n%%Font F Helvetica\nBT /F 20 Tf 10 40 Td (Hello page) Tj ET\n");
    check(works("set -e; cd /tmp/mp; mutool create -o a.pdf page page; mutool draw -F txt a.pdf | grep -q 'Hello page'; mutool draw -r 72 -o p.png a.pdf; file p.png | grep -q '200 x 100'"),
          "mutool makes a PDF, reads its text and draws it");
    check(works("cd /tmp/mp; [ \"$(view --page a.pdf 1)\" = 'view: 2 pages, 720x360, with text' ] || { view --page a.pdf 1; exit 1; }; ! view --page a.pdf 3"),
          "view draws a PDF's page");
    sh("rm -rf /tmp/mp");
    check(works("htop --version | grep -q 3.4.1; TERM=xterm htop --no-colour -d 5 < /dev/null > /tmp/ht & sleep 2; kill $!; grep -q 'Tasks' /tmp/ht; r=$?; rm -f /tmp/ht; exit $r"),
          "htop shows the tasks");
    struct rusage before, after;
    getrusage(RUSAGE_SELF, &before);
    clock_t c = clock();
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do
        clock_gettime(CLOCK_MONOTONIC, &t);
    while ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 < 200);
    sleep(1);
    getrusage(RUSAGE_SELF, &after);
    long ms = (after.ru_utime.tv_sec - before.ru_utime.tv_sec) * 1000 + (after.ru_utime.tv_usec - before.ru_utime.tv_usec) / 1000;
    long cms = (long)(clock() - c) * 1000 / CLOCKS_PER_SEC;
    check(ms >= 50 && ms <= 400 && cms >= 50 && cms <= 400, "getrusage and clock count time on the cpu, not asleep");
    if (ms < 50 || ms > 400 || cms < 50 || cms > 400)
        printf("test: %ld and %ld ms\n", ms, cms);
}

static void test_build_tools(void)
{
    // minutes of Perl, Python and compiling: the first run only (the second checks for leaks; /tmp keeps the mark)
    if (access("/tmp/build-tools-tested", F_OK) == 0)
        return;
    close(creat("/tmp/build-tools-tested", 0600));
    static const char autotools[] =
        "set -e\n"
        "export PATH=/usr/bin:/bin CONFIG_SHELL=/bin/dash SHELL=/bin/dash\n"
        "rm -rf /tmp/at; mkdir -p /tmp/at && cd /tmp/at\n"
        "printf 'AC_INIT([hello], [1.0])\\nAC_PROG_CC\\nAC_CHECK_HEADERS([unistd.h])\\nAC_CONFIG_FILES([Makefile])\\nAC_OUTPUT\\n' > configure.ac\n"
        "printf 'hello: hello.c\\n\\t@CC@ @CFLAGS@ @DEFS@ -o hello hello.c\\n' > Makefile.in\n"
        "printf '#include <stdio.h>\\nint main(void)\\n{\\n#ifdef HAVE_UNISTD_H\\n    puts(\"configured\");\\n#endif\\n    return 0;\\n}\\n' > hello.c\n"
        "autoconf\n"
        "dash ./configure > configure.log 2>&1 || { tail -5 configure.log; grep -B2 -A12 \"failed program was\" config.log | head -30; exit 1; }\n"
        "make > /dev/null\n"
        "./hello\n";
    char *at[] = { "/bin/dash", "-c", (char *)autotools, NULL };
    char out[2048] = { 0 };
    int status = run_capture(at, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "configured\n") != NULL, "autoconf, configure, make and cc build a program on VEL OS");
    if (strstr(out, "configured\n") == NULL)
        printf("test: the autotools build printed \"%s\"\n", out);

    static const char mesonninja[] =
        "set -e\n"
        "export PATH=/usr/bin:/bin\n"
        "rm -rf /tmp/mn; mkdir -p /tmp/mn && cd /tmp/mn\n"
        "printf \"project('hi', 'c')\\nexecutable('hi', 'hi.c')\\n\" > meson.build\n"
        "printf '#include <stdio.h>\\nint main(void) { puts(\"built by meson\"); return 0; }\\n' > hi.c\n"
        "meson setup out > setup.log 2>&1 || { tail -20 setup.log; exit 1; }\n"
        "ninja -C out > /dev/null\n"
        "out/hi\n";
    char *mn[] = { "/bin/dash", "-c", (char *)mesonninja, NULL };
    memset(out, 0, sizeof(out));
    status = run_capture(mn, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "built by meson\n") != NULL, "meson and ninja build a program on VEL OS");
    if (strstr(out, "built by meson\n") == NULL)
        printf("test: the meson build printed \"%s\"\n", out);

    static const char cmakeproj[] =
        "set -e\n"
        "export PATH=/usr/bin:/bin CC=cc\n"
        "rm -rf /tmp/cm; mkdir -p /tmp/cm && cd /tmp/cm\n"
        "printf 'cmake_minimum_required(VERSION 3.20)\\nproject(hi C)\\nadd_executable(hi hi.c)\\n' > CMakeLists.txt\n"
        "printf '#include <stdio.h>\\nint main(void) { puts(\"built by cmake\"); return 0; }\\n' > hi.c\n"
        "cmake -S . -B out -G Ninja > cmake.log 2>&1 || { tail -20 cmake.log; exit 1; }\n"
        "ninja -C out > /dev/null\n"
        "out/hi\n";
    char *cm[] = { "/bin/dash", "-c", (char *)cmakeproj, NULL };
    memset(out, 0, sizeof(out));
    status = run_capture(cm, out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "built by cmake\n") != NULL, "cmake and ninja build a program on VEL OS");
    if (strstr(out, "built by cmake\n") == NULL)
        printf("test: the cmake build printed \"%s\"\n", out);

    char *sql[] = { "/usr/bin/sqlite3", ":memory:", "create table t(x); insert into t values (6), (7); select x * 7 from t where x = 6;", NULL };
    memset(out, 0, sizeof(out));
    status = run_capture(sql, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "42\n") == 0, "sqlite3 runs a query");

    static const char versions[] =
        "export PATH=/usr/bin:/bin\n"
        "pkg-config --version >/dev/null && m4 --version >/dev/null && automake --version >/dev/null"
        " && libtoolize --version >/dev/null && echo ok\n";
    char *ver[] = { "/bin/dash", "-c", (char *)versions, NULL };
    memset(out, 0, sizeof(out));
    status = run_capture(ver, out, sizeof(out));
    check(exited_with(status, 0) && strcmp(out, "ok\n") == 0, "pkg-config, m4, automake and libtoolize run");
}

// M45c: a Linux mkfs.ext4 filesystem and an exFAT one (make test's fs-test disk, on /media) take
// files, directories, growth past one extent leaf and removals; Linux checks them after power off
static void test_media(void)
{
    static const char *const vols[] = { "/media/vdc1", "/media/vdc2" };
    static const char *const names[] = { "ext4", "exFAT" };
    char cut[32] = { 0 };
    read_file("/media/vdc3/replayed", cut, sizeof(cut) - 1);
    check(strncmp(cut, "from the journ", 14) == 0, "ext3: what a power cut left in the journal is on the disk after mounting"); // the file keeps its length
    for (int v = 0; v < 2; v++)
    {
        char path[128], what[160];
        struct stat st;
        if (stat(vols[v], &st) != 0)
        {
            snprintf(what, sizeof(what), "%s: mounted on %s", names[v], vols[v]);
            check(0, what);
            continue;
        }
        snprintf(path, sizeof(path), "%s/from-velos.txt", vols[v]);
        snprintf(what, sizeof(what), "%s: a file written and read back", names[v]);
        char back[64] = { 0 };
        check(write_file(path, "written by VEL OS") == 0 && read_file(path, back, sizeof(back)) > 0
              && strcmp(back, "written by VEL OS") == 0, what);

        if (v == 0) // M54b: Linux put one into the inode; the second makes us move both to a block with a checksum
        {
            char value[32];
            check(getxattr("/media/vdc1/from-linux", "user.zone", value, sizeof(value)) == 16 && memcmp(value, "written-by-Linux", 16) == 0
                  && setxattr("/media/vdc1/from-linux", "user.velos", "written by VEL OS", 17, 0) == 0
                  && getxattr("/media/vdc1/from-linux", "user.zone", value, sizeof(value)) == 16, "ext4: Linux's extended attribute, and one of ours");
        }

        // a big file written in scattered pieces: many extents (past what the inode holds), then cut
        snprintf(path, sizeof(path), "%s/big", vols[v]);
        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        bool ok = fd >= 0;
        char block[4096];
        for (int i = 0; ok && i < 600; i++)
        {
            memset(block, 'a' + i % 26, sizeof(block));
            ok = pwrite(fd, block, sizeof(block), (off_t)(i % 2 == 0 ? i : 1200 - i) * 8192) == (ssize_t)sizeof(block);
        }
        for (int i = 0; ok && i < 600; i += 37)
            ok = pread(fd, block, sizeof(block), (off_t)(i % 2 == 0 ? i : 1200 - i) * 8192) == (ssize_t)sizeof(block)
                 && block[0] == 'a' + i % 26 && block[4095] == 'a' + i % 26;
        ok = ok && pread(fd, block, 16, 8192 + 4096) == 16 && block[0] == 0 && block[15] == 0; // a hole
        ok = ok && ftruncate(fd, 3 * 8192) == 0 && fstat(fd, &st) == 0 && st.st_size == 3 * 8192;
        if (fd >= 0)
            close(fd);
        snprintf(what, sizeof(what), "%s: a file of 600 scattered blocks reads back, holes as zeros, and shrinks", names[v]);
        check(ok, what);

        // a directory past one block, emptied again
        snprintf(path, sizeof(path), "%s/many", vols[v]);
        ok = mkdir(path, 0755) == 0;
        for (int i = 0; ok && i < 300; i++)
        {
            snprintf(path, sizeof(path), "%s/many/a-file-with-a-longer-name-%03d", vols[v], i);
            ok = write_file(path, "x") == 0;
        }
        snprintf(path, sizeof(path), "%s/many/a-file-with-a-longer-name-150", vols[v]);
        ok = ok && stat(path, &st) == 0;
        for (int i = 0; ok && i < 300; i++)
        {
            snprintf(path, sizeof(path), "%s/many/a-file-with-a-longer-name-%03d", vols[v], i);
            ok = unlink(path) == 0;
        }
        snprintf(path, sizeof(path), "%s/many", vols[v]);
        ok = ok && rmdir(path) == 0;
        snprintf(what, sizeof(what), "%s: 300 files in a directory, found and removed, then the directory", names[v]);
        check(ok, what);
        snprintf(path, sizeof(path), "%s/big", vols[v]);
        unlink(path);
    }
}

// writes a vsvc service file under /tmp/vs/services
static void service_file(const char *name, const char *text)
{
    char path[128];
    snprintf(path, sizeof(path), "/tmp/vs/services/%s", name);
    write_file(path, text);
}

// vsvc's answer to `vsvc args...` (VSVC_ROOT=/tmp/vs) in out; its wait status
static int vsvc(char *cmd, char *name, char *out, size_t size)
{
    char *argv[] = { "/bin/vsvc", cmd, name, NULL };
    return run_capture(argv, out, size);
}

// gone, or a zombie nobody has collected yet
static bool process_alive(int pid)
{
    char path[32], status[256] = { 0 };
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    return read_file(path, status, sizeof(status)) > 0 && strstr(status, "State:\tZ") == NULL;
}

static int service_pid(const char *name)
{
    char out[512];
    vsvc("status", (char *)name, out, sizeof(out));
    char *p = strstr(out, "pid ");
    return p != NULL ? atoi(p + 4) : 0;
}

// M53b: login items and background items as Settings and the panel change them (session.h)
static void test_session_items(void)
{
    char out[256], lines[SESSION_MAX][64], names[SESSION_MAX][64];
    int on[SESSION_MAX];
    const char *home = getenv("HOME");
    char saved[128];
    snprintf(saved, sizeof(saved), "%s", home ? home : "/");
    mkdir("/tmp/sess", 0755);
    setenv("HOME", "/tmp/sess", 1);
    login_item_set("calc", 1);
    login_item_set("paint", 1);
    login_item_set("calc", 1); // there already
    int n = login_items(lines, SESSION_MAX);
    login_item_set("calc", 0);
    int left = login_items(lines, SESSION_MAX);
    check(n == 2 && left == 1 && strcmp(lines[0], "paint") == 0, "login items: added once each, and removed");

    mkdir("/tmp/sess/.config/vsvc", 0755);
    write_file("/tmp/sess/.config/vsvc/agent", "command=/bin/sleep 1000\n");
    n = background_items(names, on, SESSION_MAX);
    bool listed = n == 1 && strcmp(names[0], "agent") == 0 && on[0];
    background_item_set("agent", 0);
    n = background_items(names, on, SESSION_MAX);
    bool off = n == 1 && strcmp(names[0], "agent") == 0 && !on[0] && access("/tmp/sess/.config/vsvc/agent.off", F_OK) == 0;
    background_item_set("agent", 1);
    check(listed && off && access("/tmp/sess/.config/vsvc/agent", F_OK) == 0,
          "background items: listed, switched off and on again");
    check(background_item_set("../x", 0) < 0, "background items: a name with a slash is refused");
    int first = background_item_is_new("agent"), second = background_item_is_new("agent");
    check(first == 1 && second == 0, "background items: the user is told about a new one once");

    setenv("HOME", saved, 1);
    char *rm[] = { "/usr/bin/rm", "-rf", "/tmp/sess", NULL };
    run_capture(rm, out, sizeof(out));
}

static int sh(const char *cmd)
{
    char *argv[] = { "/bin/dash", "-c", (char *)cmd, NULL };
    char out[256];
    return run_capture(argv, out, sizeof(out));
}

// searches the index under HOME=home for text until found is what is wanted (up to 5 s); returns found
static bool search_until(const char *text, bool want)
{
    char out[512];
    char *argv[] = { "/bin/search", (char *)text, NULL };
    bool found = false;
    for (int i = 0; i < 50; i++, usleep(100000))
        if ((found = exited_with(run_capture(argv, out, sizeof(out)), 0)) == want)
            break;
    return found;
}

// M53d: the search index (a user's first vsvc --user copies in indexd) and backup snapshots
static void test_search_backup(void)
{
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    sh("rm -rf /tmp/sb-home /tmp/sb-dest; mkdir -p /tmp/sb-home/Documents /tmp/sb-dest; echo a > /tmp/sb-home/old-letter.txt;"
       " chown -R 1000:1000 /tmp/sb-home");
    setenv("HOME", "/tmp/sb-home", 1);
    int vsvc = fork();
    if (vsvc == 0)
    {
        if (setgid(1000) < 0 || setuid(1000) < 0)
            _exit(126);
        execl("/bin/vsvc", "vsvc", "--user", (char *)NULL);
        _exit(127);
    }
    struct stat st;
    bool indexed = search_until("old-letter", true);
    check(stat("/tmp/sb-home/.config/vsvc/indexd", &st) == 0 && indexed,
          "search: a user's first session gets indexd, which indexes the home");
    write_file("/tmp/sb-home/Documents/fresh-note.txt", "saved just now\n");
    check(search_until("fresh-note", true), "search: a file saved a moment ago is found");
    sh("mkdir /tmp/sb-home/Documents/Trip && echo x > /tmp/sb-home/Documents/Trip/map.txt");
    check(search_until("map.txt", true), "search: a file in a new folder is found");
    // the text in documents: any case, all the words, an OpenDocument file (a zip), markup; and what is gone from the text
    write_file("/tmp/sb-home/Documents/plan.txt", "Meeting about the ZEBRA crossing.\nP\u0158\u00cdLI\u0160 \u017dlu\u0165ou\u010dk\u00fd k\u016f\u0148\n");
    write_file("/tmp/sb-home/Documents/page.html", "<p class=\"okapi\">An aard<b>vark</b> &amp; friends</p>");
    sh("mkdir /tmp/odt && echo '<text:p>Quagga<text:span>s</text:span> graze</text:p><text:p>here</text:p>' > /tmp/odt/content.xml"
       " && cd /tmp/odt && python3 -c 'import zipfile; zipfile.ZipFile(\"/tmp/sb-home/Documents/letter.odt\", \"w\", zipfile.ZIP_DEFLATED).write(\"content.xml\")'; rm -rf /tmp/odt");
    check(search_until("zebra meet", true) && search_until("\u017elu\u0165ou\u010dk\u00dd p\u0159\u00cdli", true) && search_until("aardvark", true) && !search_until("okapi", false)
              && !search_until("zebra quagga", false), "search: words in documents, in any case and with accents, not a tag's");
    check(search_until("quaggas graze", true), "search: words in an OpenDocument file");
    write_file("/tmp/sb-home/Documents/plan.txt", "Cancelled.\n");
    check(!search_until("zebra", false) && search_until("cancelled", true), "search: a changed document is read again");
    unlink("/tmp/sb-home/Documents/fresh-note.txt");
    check(!search_until("fresh-note", false), "search: a deleted file is gone from the results");
    kill(vsvc, SIGTERM);
    waitpid(vsvc, NULL, 0);
    // the order of what the window shows: programs, settings, files and folders, texts
    char found[512];
    char *rank[] = { "/bin/search", "--selftest", NULL };
    sh("mkdir -p /tmp/st/.cache");
    write_file("/tmp/st/.cache/index", "/tmp/st/calcium.txt\n/tmp/st/My trip to Brno.txt\n/tmp/st/My trip\n/tmp/st/plan.txt\n");
    write_file("/tmp/st/.cache/index-text", "/tmp/st/plan.txt\nmeeting zebra crossing \n");
    setenv("HOME", "/tmp/st", 1);
    int ranked = run_capture(rank, found, sizeof(found));
    check(exited_with(ranked, 0) && strcmp(found, "search-selftest: ok\n") == 0, "search: programs, settings, folders and texts, the best match first, and the web's address; all apps by the alphabet");
    if (!exited_with(ranked, 0))
        printf("%s", found);
    setenv("HOME", "/tmp/sb-home", 1);
    sh("rm -rf /tmp/st");

    // backup: two days' snapshots share unchanged files; a file deleted since comes back
    write_file("/tmp/sb-home/gone.txt", "yesterday's\n");
    char out[512];
    char *backup[] = { "/bin/backup", "/tmp/sb-dest", NULL };
    char *restore[] = { "/bin/backup", "restore", "/tmp/sb-dest", "gone.txt", NULL };
    const long t0 = 1800000000; // 2027-01-15 08:00:00 UTC
    setenv("BACKUP_NOW", "1800000000", 1);
    int first = run_capture(backup, out, sizeof(out));
    unlink("/tmp/sb-home/gone.txt");
    setenv("BACKUP_NOW", "1800086400", 1);
    int second = run_capture(backup, out, sizeof(out));
    struct stat a, b;
    check(exited_with(first, 0) && exited_with(second, 0) && stat("/tmp/sb-dest/2027-01-15-080000/old-letter.txt", &a) == 0
              && stat("/tmp/sb-dest/2027-01-16-080000/old-letter.txt", &b) == 0 && a.st_ino == b.st_ino
              && stat("/tmp/sb-dest/2027-01-16-080000/gone.txt", &b) < 0,
          "backup: snapshots, an unchanged file hard linked to the last one's");
    if (!exited_with(second, 0))
        printf("test: backup said: %s\n", out);
    char back[64] = { 0 };
    check(exited_with(run_capture(restore, out, sizeof(out)), 0) && read_file("/tmp/sb-home/gone.txt", back, sizeof(back)) > 0
              && strcmp(back, "yesterday's\n") == 0,
          "backup: a deleted file comes back from yesterday's snapshot");

    // thinning: of two snapshots in one hour today, one day 10 days ago and one week 60 days ago, the newest stay
    const long made[] = { t0 + 2 * 86400 - 1800, t0 + 2 * 86400 - 1700, t0 - 10 * 86400, t0 - 10 * 86400 + 60,
                          t0 - 60 * 86400 - 86400, t0 - 60 * 86400 };
    for (int i = 0; i < 6; i++)
    {
        char name[64];
        time_t t = made[i];
        strftime(name, sizeof(name), "/tmp/sb-dest/%Y-%m-%d-%H%M%S", gmtime(&t));
        mkdir(name, 0755);
    }
    setenv("BACKUP_NOW", "1800172800", 1); // t0 + 2 days
    run_capture(backup, out, sizeof(out));
    int left = 0;
    DIR *d = opendir("/tmp/sb-dest");
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
        left += e->d_name[0] == '2';
    if (d != NULL)
        closedir(d);
    // kept: today's newest of the hour + the new one, both from t0 and t0+1d, 10 days ago's newest, 60 days ago's newest
    check(left == 6 && stat("/tmp/sb-dest/2027-01-17-073000", &st) < 0 && stat("/tmp/sb-dest/2027-01-17-073140", &st) == 0,
          "backup: older snapshots thin to one an hour, a day, then a week");
    if (left != 6)
        sh("ls /tmp/sb-dest >&2");
    unsetenv("BACKUP_NOW");
    if (old_home != NULL)
        setenv("HOME", old_home, 1), free(old_home);
    else
        unsetenv("HOME");
    sh("rm -rf /tmp/sb-home /tmp/sb-dest");
}

static int bundle_has(const char *id)
{
    struct vui_bundle b[16];
    int n = vui_bundles(b, 16), count = 0;
    for (int i = 0; i < n; i++)
        count += strcmp(b[i].id, id) == 0;
    return count;
}

// M54a: app bundles (/Applications/Hello.app, made by tools/velapp)
static void test_bundles(void)
{
    char out[256];
    char *hello[] = { "/Applications/Hello.app/bin/hello", NULL };
    check(exited_with(run_capture(hello, out, sizeof(out)), 0) && strstr(out, "hello from the bundle's own library") != NULL,
          "bundles: a bundle's program runs on its own library ($ORIGIN)");
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    sh("rm -rf /tmp/ab-home; mkdir -p /tmp/ab-home/Applications /tmp/ab-home/.local/share/Trash/files");
    setenv("HOME", "/tmp/ab-home", 1);
    check(bundle_has("org.velos.hello") == 1 && strcmp(vui_association("/tmp/notes.hello"), "velrun /Applications/Hello.app") == 0
              && strcmp(vui_association("/tmp/notes.txt"), "velrun /Applications/Hello.app") != 0,
          "bundles: one in /Applications is listed and opens its file types");
    // the user's own: copied in, it is listed and runs from there; moved to the trash, it is gone
    int inw = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(inw, "/tmp/ab-home/Applications", IN_CREATE | IN_MOVED_FROM);
    sh("cp -r /Applications/Hello.app /tmp/ab-home/Applications/Mine.app");
    char *mine[] = { "/tmp/ab-home/Applications/Mine.app/bin/hello", "/tmp/notes.hello", NULL };
    char ev[512] __attribute__((aligned(8)));
    bool told = read(inw, ev, sizeof(ev)) > 0;
    check(told && bundle_has("org.velos.hello") == 2 && exited_with(run_capture(mine, out, sizeof(out)), 0)
              && strstr(out, "own library") != NULL && strstr(out, "opened /tmp/notes.hello") != NULL,
          "bundles: one copied into ~/Applications is seen at once and runs from there");
    sh("mv /tmp/ab-home/Applications/Mine.app /tmp/ab-home/.local/share/Trash/files/");
    told = read(inw, ev, sizeof(ev)) > 0;
    check(told && bundle_has("org.velos.hello") == 1, "bundles: one moved to the trash is gone");
    close(inw);
    if (old_home != NULL)
        setenv("HOME", old_home, 1), free(old_home);
    else
        unsetenv("HOME");
    sh("rm -rf /tmp/ab-home");
}

static int velimg(const char *args, char *out, size_t size)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "/bin/velimg %s", args);
    char *argv[] = { "/bin/dash", "-c", cmd, NULL };
    return run_capture(argv, out, size);
}

// M54b: app images: made and signed, checked, installed; a changed one and one that reaches outside are refused
static void test_velimg(void)
{
    char out[512];
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    sh("rm -rf /tmp/vi; mkdir -p /tmp/vi/home/.config/velimg /tmp/vi/home/Applications /tmp/vi/other");
    setenv("HOME", "/tmp/vi/home", 1);
    uint8_t seed[32], keep[32], secret[64], pub[32];
    memset(seed, 0x42, sizeof(seed));
    memcpy(keep, seed, sizeof(seed));
    int fd = open("/tmp/vi/seed", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    write(fd, seed, sizeof(seed));
    close(fd);
    crypto_ed25519_key_pair(secret, pub, keep);
    check(exited_with(velimg("make /tmp/vi/Hello.velimg /Applications/Hello.app /tmp/vi/seed", out, sizeof(out)), 0)
              && exited_with(velimg("check /tmp/vi/Hello.velimg", out, sizeof(out)), 3) && strstr(out, "unknown developer") != NULL,
          "velimg: an image signed by a key nobody knows says so");
    char line[128];
    for (int i = 0; i < 32; i++)
        sprintf(line + 2 * i, "%02x", pub[i]);
    strcat(line, " Example Developer\n");
    write_file("/tmp/vi/home/.config/velimg/keys", line);
    check(exited_with(velimg("check /tmp/vi/Hello.velimg", out, sizeof(out)), 0) && strstr(out, "Signed by Example Developer") != NULL,
          "velimg: the window names who signed it");
    char *hello[] = { "/tmp/vi/home/Applications/Hello.app/bin/hello", NULL };
    check(exited_with(velimg("install /tmp/vi/Hello.velimg /tmp/vi/home/Applications", out, sizeof(out)), 0)
              && exited_with(run_capture(hello, out, sizeof(out)), 0) && strstr(out, "own library") != NULL,
          "velimg: a signed image installs and its app runs");
    check(!exited_with(velimg("install /tmp/vi/Hello.velimg /tmp/vi/home/Applications", out, sizeof(out)), 0),
          "velimg: an app that is there already is not overwritten");
    // one byte changed
    sh("cp /tmp/vi/Hello.velimg /tmp/vi/bad.velimg");
    fd = open("/tmp/vi/bad.velimg", O_RDWR);
    struct stat st;
    fstat(fd, &st);
    unsigned char byte;
    pread(fd, &byte, 1, st.st_size - 1);
    byte ^= 1;
    pwrite(fd, &byte, 1, st.st_size - 1);
    close(fd);
    check(exited_with(velimg("check /tmp/vi/bad.velimg", out, sizeof(out)), 1)
              && exited_with(velimg("install /tmp/vi/bad.velimg /tmp/vi/other --accept", out, sizeof(out)), 1)
              && stat("/tmp/vi/other/Hello.app", &st) < 0,
          "velimg: an image with one byte changed is refused");
    // unsigned: only when accepted
    check(exited_with(velimg("make /tmp/vi/plain.velimg /Applications/Hello.app", out, sizeof(out)), 0)
              && exited_with(velimg("install /tmp/vi/plain.velimg /tmp/vi/other", out, sizeof(out)), 3)
              && stat("/tmp/vi/other/Hello.app", &st) < 0
              && exited_with(velimg("install /tmp/vi/plain.velimg /tmp/vi/other --accept", out, sizeof(out)), 0)
              && stat("/tmp/vi/other/Hello.app/bin/hello", &st) == 0,
          "velimg: an unsigned image installs only when the user accepts it");
    // the window: the icon out of the image, dragged onto the folder; where a downloaded image is from goes with the app (ext2: /tmp has no attributes)
    sh("rm -rf /root/vih; mkdir -p /root/vih/Applications; cp -r /Applications/Hello.app /tmp/vi/Hello.app; mkdir -p /tmp/vi/Hello.app/share;"
       " cp /usr/share/images/gradient.png /tmp/vi/Hello.app/share/icon.png; cp /usr/share/images/gradient.png /tmp/vi/Hello.app/share/background.png");
    bool made = exited_with(velimg("make /root/vih/Hello.velimg /tmp/vi/Hello.app /tmp/vi/seed", out, sizeof(out)), 0)
                && setxattr("/root/vih/Hello.velimg", "user.xdg.origin.url", "http://example.org/Hello.velimg", 31, 0) == 0;
    setenv("HOME", "/root/vih", 1);
    char *drag[] = { "/bin/wm", "/bin/velimg", "--selftest", "/root/vih/Hello.velimg", NULL }, from[64] = "";
    int status = run_capture(drag, out, sizeof(out));
    check(made && exited_with(status, 0) && getxattr("/root/vih/Applications/Hello.app", "user.xdg.origin.url", from, sizeof(from)) == 31
              && memcmp(from, "http://example.org/", 19) == 0, "velimg: the icon dragged onto the folder installs the app, marked as downloaded");
    if (!exited_with(status, 0))
        printf("test: velimg said: %s\n", out);
    int iw, ih;
    uint32_t *icon = vui_thumbnail("/usr/share/images/gradient.png", 32, &iw, &ih);
    check(icon != NULL && (iw == 32 || ih == 32) && icon[0] >> 24 == 255 && vui_thumbnail("/etc/passwd", 32, &iw, &ih) == NULL, "an app's icon is decoded in the sandbox");
    free(icon);
    setenv("HOME", "/tmp/vi/home", 1);
    sh("rm -rf /root/vih");
    // a tar whose file reaches out of its app
    static unsigned char tar[2048];
    memset(tar, 0, sizeof(tar));
    snprintf((char *)tar, 100, "Evil.app/../../escape.txt");
    memcpy(tar + 100, "0000644", 8);
    memcpy(tar + 124, "00000000004", 12);
    tar[156] = '0';
    memcpy(tar + 257, "ustar", 6);
    memcpy(tar + 263, "00", 2);
    memcpy(tar + 512, "boo\n", 4);
    fd = open("/tmp/vi/evil.tar", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, tar, sizeof(tar));
    close(fd);
    unsigned char header[104] = "VELIMG1\n";
    fd = open("/tmp/vi/evil.velimg", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, header, sizeof(header));
    close(fd);
    sh("/usr/bin/zstd -q -c /tmp/vi/evil.tar >> /tmp/vi/evil.velimg");
    check(exited_with(velimg("install /tmp/vi/evil.velimg /tmp/vi/other --accept", out, sizeof(out)), 1)
              && stat("/tmp/escape.txt", &st) < 0 && stat("/tmp/vi/escape.txt", &st) < 0,
          "velimg: a file that reaches outside its app is refused");
    if (old_home != NULL)
        setenv("HOME", old_home, 1), free(old_home);
    else
        unsetenv("HOME");
    sh("rm -rf /tmp/vi");
}

static bool updated_to_2(void)
{
    struct stat st;
    char info[512] = { 0 };
    read_file("/tmp/au/home/Applications/Hello.app/Info", info, sizeof(info));
    return stat("/tmp/au/home/Applications/Hello.app/share/v2", &st) == 0 && strstr(info, "version=2.0") != NULL;
}

// M54c: a bundle updates from its feed only when closed and signed by the same key; bundles get only the permissions
// their Info declares
static void test_app_updates(void)
{
    char out[512];
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    sh("rm -rf /tmp/au; mkdir -p /tmp/au/home/Applications /tmp/au/src && cp -r /Applications/Hello.app /tmp/au/src/"
       " && cp /bin/dash /tmp/au/src/Hello.app/bin/shell");
    setenv("HOME", "/tmp/au/home", 1);
    uint8_t seed[32];
    memset(seed, 0x42, sizeof(seed));
    int fd = open("/tmp/au/seed", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    write(fd, seed, sizeof(seed));
    close(fd);
    memset(seed, 0x43, sizeof(seed));
    fd = open("/tmp/au/other", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    write(fd, seed, sizeof(seed));
    close(fd);
    const char *info = "id=org.velos.hello\nname=Hello\nversion=%s\nexec=bin/hello\ntypes=hello\nfeed=/tmp/au/feed\n";
    char text[256];
    snprintf(text, sizeof(text), info, "1.0");
    write_file("/tmp/au/src/Hello.app/Info", text);
    struct stat st;
    bool v1 = exited_with(velimg("make /tmp/au/v1.velimg /tmp/au/src/Hello.app /tmp/au/seed", out, sizeof(out)), 0)
              && exited_with(velimg("install /tmp/au/v1.velimg /tmp/au/home/Applications --accept", out, sizeof(out)), 0)
              && stat("/tmp/au/home/Applications/Hello.app/Signer", &st) == 0;
    snprintf(text, sizeof(text), info, "2.0");
    write_file("/tmp/au/src/Hello.app/Info", text);
    sh("mkdir -p /tmp/au/src/Hello.app/share && echo two > /tmp/au/src/Hello.app/share/v2");
    velimg("make /tmp/au/v2.velimg /tmp/au/src/Hello.app /tmp/au/seed", out, sizeof(out));
    velimg("make /tmp/au/v2-other.velimg /tmp/au/src/Hello.app /tmp/au/other", out, sizeof(out));
    char *appupdate[] = { "/bin/appupdate", NULL };
    write_file("/tmp/au/feed", "2.0 /tmp/au/v2-other.velimg\n");
    run_capture(appupdate, out, sizeof(out));
    check(v1 && !updated_to_2(), "app updates: one signed by another key is refused");
    write_file("/tmp/au/feed", "2.0 /tmp/au/v2.velimg\n");
    int held[2];
    pipe(held);
    int open_app = fork();
    if (open_app == 0)
    {
        dup2(held[0], STDIN_FILENO); // it waits here; a sleep would be left behind when the shell is killed
        execl("/tmp/au/home/Applications/Hello.app/bin/shell", "shell", "-c", "read x", (char *)NULL);
        _exit(127);
    }
    usleep(300000);
    run_capture(appupdate, out, sizeof(out));
    check(!updated_to_2() && strstr(out, "waits until it is closed") != NULL, "app updates: an open app keeps its update");
    kill(open_app, SIGKILL);
    close(held[0]);
    close(held[1]);
    waitpid(open_app, NULL, 0);
    int status = run_capture(appupdate, out, sizeof(out));
    check(exited_with(status, 0) && updated_to_2() && stat("/tmp/au/home/Applications/Hello.app/Signer", &st) == 0,
          "app updates: a closed app updates from its feed");
    if (!updated_to_2())
        printf("test: appupdate said: %s\n", out);

    // permissions: a bundle without "network" cannot open a socket, one with it can
    sh("mkdir -p /tmp/au/home/Applications/Probe.app/bin /tmp/au/home/Applications/NetProbe.app/bin"
       " && cp /bin/test /tmp/au/home/Applications/Probe.app/bin/probe && cp /bin/test /tmp/au/home/Applications/NetProbe.app/bin/probe");
    write_file("/tmp/au/home/Applications/Probe.app/Info", "id=org.velos.probe\nname=Probe\nexec=bin/probe\n");
    write_file("/tmp/au/home/Applications/NetProbe.app/Info", "id=org.velos.netprobe\nexec=bin/probe\npermissions=network\n");
    char *probe[] = { "/bin/velrun", "/tmp/au/home/Applications/Probe.app", "--socket", NULL };
    char *netprobe[] = { "/bin/velrun", "/tmp/au/home/Applications/NetProbe.app", "--socket", NULL };
    check(exited_with(run_capture(probe, out, sizeof(out)), 1) && exited_with(run_capture(netprobe, out, sizeof(out)), 0)
              && stat("/tmp/au/home/.config/org.velos.probe", &st) == 0,
          "app permissions: a bundle without the network permission cannot open a socket");
    // notifications: an app without the files permission reaches the panel, also a panel that started after it did
    setenv("NOTIFY_SOCKET", "/tmp/au/notify/main", 1);
    char *noteprobe[] = { "/bin/velrun", "/tmp/au/home/Applications/Probe.app", "--notify", "A title", "And a text", "rm -rf /", NULL };
    bool nobody = exited_with(run_capture(noteprobe, out, sizeof(out)), 1); // and velrun made the folder
    struct sockaddr_un na = { .sun_family = AF_UNIX, .sun_path = "/tmp/au/notify/main" };
    int ns = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    bool heard = false;
    if (ns >= 0 && bind(ns, (struct sockaddr *)&na, sizeof(na)) == 0 && listen(ns, 4) == 0 && exited_with(run_capture(noteprobe, out, sizeof(out)), 0))
    {
        struct notify_msg m = { 0 };
        int nc = accept(ns, NULL, NULL);
        heard = nc >= 0 && recv(nc, &m, sizeof(m), 0) == (ssize_t)sizeof(m) && m.op == NOTIFY_SHOW && strcmp(m.title, "A title") == 0 && strcmp(m.text, "And a text") == 0;
        close(nc);
    }
    close(ns);
    unsetenv("NOTIFY_SOCKET");
    check(nobody && heard, "app permissions: an app without the files permission can send notifications");
    mkdir("/tmp/au/home/.config/vel", 0755);
    app_allowed("network", "org.velos.netprobe", 0);
    int refused = exited_with(run_capture(netprobe, out, sizeof(out)), 1);
    app_allowed("network", "org.velos.netprobe", 1);
    check(refused && exited_with(run_capture(netprobe, out, sizeof(out)), 0), "app permissions: the network permission can be taken back and given again");
    // files: only its own folders, what it was started with, and what the person picks (/bin/test --files-probe, below)
    write_file("/tmp/au/secret", "secret"), write_file("/tmp/au/given", "given"), write_file("/tmp/au/picked", "picked");
    setenv("VELRUN_PICK", "/tmp/au/picked", 1);
    char *filesprobe[] = { "/bin/velrun", "/tmp/au/home/Applications/Probe.app", "--files-probe", "/tmp/au/given", NULL };
    status = run_capture(filesprobe, out, sizeof(out));
    unsetenv("VELRUN_PICK");
    check(exited_with(status, 0), "app permissions: without the files permission only its own files, the given and the picked one are there");
    if (!exited_with(status, 0))
        printf("test: the probe said: %s\n", out);
    write_file("/tmp/au/home/Applications/NetProbe.app/Info", "id=org.velos.netprobe\nexec=bin/probe\npermissions=network files\n");
    filesprobe[1] = "/tmp/au/home/Applications/NetProbe.app", filesprobe[2] = "--files-seen", filesprobe[3] = "/tmp/au/secret";
    bool seen = exited_with(run_capture(filesprobe, out, sizeof(out)), 0);
    app_allowed("files", "org.velos.netprobe", 0);
    filesprobe[3] = "/tmp/au/home";
    check(seen && exited_with(run_capture(filesprobe, out, sizeof(out)), 1), "app permissions: with it they are, until it is taken back");
    char *outside[] = { "/bin/velrun", "/tmp/au/src/Hello.app", NULL };
    check(exited_with(run_capture(outside, out, sizeof(out)), 127), "app permissions: velrun runs only installed bundles");
    if (old_home != NULL)
        setenv("HOME", old_home, 1), free(old_home);
    else
        unsetenv("HOME");
    sh("rm -rf /tmp/au");
}

// inside Probe.app, which has no files permission: 0, or says what it could do
static int files_probe(const char *self, const char *given)
{
    char own[PATH_MAX], info[PATH_MAX], bundle[PATH_MAX], link_[PATH_MAX], text[64];
    int bad = 0, fd;
#define MUST(cond) do { if (!(cond)) { printf("%s (errno %d); ", #cond, errno); bad = 1; } } while (0)
    snprintf(own, sizeof(own), "%s/.config/org.velos.probe/mine", getenv("HOME"));
    snprintf(link_, sizeof(link_), "%s/.config/org.velos.probe/link", getenv("HOME"));
    snprintf(bundle, sizeof(bundle), "%s", self);
    *strstr(bundle, "/bin/probe") = '\0';
    snprintf(info, sizeof(info), "%s/Info", bundle);
    MUST(open("/tmp/au/secret", O_RDONLY) < 0 && errno == ENOENT);
    MUST(open("/tmp/au/new", O_WRONLY | O_CREAT, 0600) < 0);
    MUST(opendir("/tmp") == NULL && opendir(getenv("HOME")) == NULL && opendir("/run") == NULL);
    MUST(rename(given, "/tmp/au/moved") < 0 && unlink(given) < 0);
    MUST((fd = open(own, O_RDWR | O_CREAT, 0600)) >= 0 && write(fd, "x", 1) == 1 && close(fd) == 0);
    MUST(symlink("/tmp/au/secret", link_) == 0 && open(link_, O_RDONLY) < 0 && unlink(link_) == 0);
    // the bundle can be read, and not changed: it says what the app may do
    MUST((fd = open(info, O_RDONLY)) >= 0 && close(fd) == 0);
    MUST(open(info, O_WRONLY) < 0 && open(info, O_RDONLY | O_TRUNC) < 0 && unlink(info) < 0 && chmod(info, 0666) < 0);
    MUST(link(info, link_) < 0 && rename(info, link_) < 0 && rename(own, info) < 0 && setxattr(info, "user.x", "1", 1, 0) < 0);
    MUST(symlink(info, link_) == 0 && open(link_, O_WRONLY) < 0 && unlink(link_) == 0);
    MUST(kill(getppid(), 0) < 0);
    MUST((fd = open(given, O_RDWR)) >= 0 && read(fd, text, 5) == 5 && close(fd) == 0);
    // the file dialog outside
    struct files_ask ask = { .title = "Open" };
    struct files_answer a = { 0 };
    struct iovec iov = { &a, sizeof(a) };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
    int out = getenv("VEL_FILES") ? atoi(getenv("VEL_FILES")) : -1;
    MUST(open("/tmp/au/picked", O_RDONLY) < 0);
    MUST(write(out, &ask, sizeof(ask)) == sizeof(ask) && recvmsg(out, &msg, 0) == sizeof(a) && a.ok && strcmp(a.path, "/tmp/au/picked") == 0);
    fd = -1;
    if (a.ok && CMSG_FIRSTHDR(&msg) != NULL)
        memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof(fd));
    MUST(RAW1(SYS_PATHS_ADD, fd) == 0 && (fd = open(a.path, O_RDWR)) >= 0 && read(fd, text, 6) == 6 && memcmp(text, "picked", 6) == 0);
    struct sys_paths again = { .nopen = 1, .path = { "/tmp" } };
    MUST(RAW1(SYS_PATHS, &again) < 0);
#undef MUST
    return bad;
}

// M55a: login sessions (SYS_LOGIN) end every process of a login, and /proc shows a user only their own processes
static void test_logins(void)
{
    char out[256];
    char *look[] = { "/bin/dash", "-c", "test -e /proc/1/status && echo init; test -e /proc/$$/status && echo self", NULL };
    capture_uid = 1000;
    run_capture(look, out, sizeof(out));
    capture_uid = -1;
    check(strstr(out, "self") != NULL && strstr(out, "init") == NULL, "proc: a user sees only their own processes");

    long id = RAW3(SYS_LOGIN, SYS_LOGIN_NEW, 0, 0);
    int fds[2];
    pipe(fds);
    int child = fork();
    if (child == 0)
    {
        RAW3(SYS_LOGIN, SYS_LOGIN_JOIN, id, 0);
        int grandchild = fork();
        if (grandchild == 0)
        {
            setsid(); // leaves the session and the process group, not the login
            for (;;)
                pause();
        }
        write(fds[1], &grandchild, sizeof(grandchild));
        for (;;)
            pause();
    }
    int grandchild = 0;
    read(fds[0], &grandchild, sizeof(grandchild));
    close(fds[0]);
    close(fds[1]);
    char path[64], status[512] = { 0 }, want[32];
    snprintf(path, sizeof(path), "/proc/%d/status", grandchild);
    read_file(path, status, sizeof(status));
    snprintf(want, sizeof(want), "Login:\t%ld\n", id);
    bool marked = id > 0 && strstr(status, want) != NULL;
    RAW3(SYS_LOGIN, SYS_LOGIN_KILL, id, SIGKILL);
    waitpid(child, NULL, 0);
    bool gone = false;
    for (int i = 0; i < 50 && !(gone = !process_alive(grandchild)); i++)
        usleep(20000);
    check(marked && gone, "logins: ending a login ends its processes, also one that called setsid");

    int user = fork();
    if (user == 0)
    {
        if (setuid(1000) < 0)
            _exit(2);
        _exit(RAW3(SYS_LOGIN, SYS_LOGIN_JOIN, id, 0) == -EPERM ? 0 : 1);
    }
    int st = -1;
    waitpid(user, &st, 0);
    check(exited_with(st, 0), "logins: a user cannot join or end a login");
}

// M53c: crash reports (crashd) and the graphical admin prompt (vauth)
// two calls deep, for the backtrace in the crash report (M62); the asm keeps them from becoming jumps
static __attribute__((noinline)) void crash_inner(void)
{
    *(volatile int *)16 = 1;
    __asm__ volatile ("");
}

static __attribute__((noinline)) void crash_outer(void)
{
    crash_inner();
    __asm__ volatile ("");
}

// M56: QEMU forwards a port of the host's own (fwport= on the command line) to our port 7000, so connecting to it at
// 10.0.2.2 goes out of the machine and comes back in from outside
static bool from_outside(int port, int server, bool udp)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "10.0.2.2", &a.sin_addr);
    int c = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0);
    struct pollfd p = { .fd = server, .events = POLLIN };
    // QEMU goes on trying those the firewall refused before: one that came while it was open is not this one
    while (poll(&p, 1, 0) == 1)
        if (udp)
            recv(server, (char[4]){ 0 }, 4, 0);
        else
            close(accept(server, NULL, NULL));
    bool came = connect(c, (struct sockaddr *)&a, sizeof(a)) == 0 && (!udp || send(c, "x", 1, 0) == 1) && poll(&p, 1, 3000) == 1;
    char b[4];
    if (came && udp)
        recv(server, b, sizeof(b), 0);
    else if (came)
        close(accept(server, NULL, NULL));
    close(c);
    return came;
}

static int fw_rule(const char *line)
{
    return write_file("/proc/net/firewall", line);
}

static int connect_out(void) // as the user a rule is against
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53) }, l = { .sin_family = AF_INET, .sin_port = htons(9) };
    inet_pton(AF_INET, "10.0.2.3", &a.sin_addr);
    l.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (setgid(1000) < 0 || setuid(1000) < 0)
        return 1;
    int t = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0);
    if (connect(t, (struct sockaddr *)&a, sizeof(a)) != -1 || errno != EACCES || sendto(u, "x", 1, 0, (struct sockaddr *)&a, sizeof(a)) != -1 || errno != EACCES)
        return 2;
    if (connect(t, (struct sockaddr *)&l, sizeof(l)) != -1 || errno == EACCES) // loopback is never filtered: refused by nobody listening
        return 3;
    struct sockaddr_in low = { .sin_family = AF_INET, .sin_port = htons(80) };
    if (bind(socket(AF_INET, SOCK_STREAM, 0), (struct sockaddr *)&low, sizeof(low)) != -1 || errno != EACCES)
        return 4;
    return open("/proc/net/firewall", O_WRONLY) >= 0 ? 5 : 0;
}

static void test_firewall(void)
{
    char cmdline[256] = "", status[1024], out[2048];
    read_file("/proc/cmdline", cmdline, sizeof(cmdline));
    char *at = strstr(cmdline, "fwport=");
    int port = at != NULL ? atoi(at + 7) : 0;
    for (int i = 0; i < 100 && (read_file("/proc/net/status", status, sizeof(status)), strstr(status, " 10.0.2.") == NULL); i++)
        usleep(100000); // DHCP's answer comes in too, or we'd never see an address
    check(port > 0 && strstr(status, " 10.0.2.") != NULL, "the network is up behind the firewall");
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(7000) };
    int t = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0);
    setsockopt(t, SOL_SOCKET, SO_REUSEADDR, &(int){ 1 }, sizeof(int)); // make test ONLY= runs this twice in a row
    check(bind(t, (struct sockaddr *)&any, sizeof(any)) == 0 && listen(t, 4) == 0 && bind(u, (struct sockaddr *)&any, sizeof(any)) == 0, "a server on port 7000");
    check(!from_outside(port, t, false) && !from_outside(port, u, true), "nobody outside reaches a port that isn't open");
    char *ports[] = { "/bin/vfw", "ports", NULL };
    check(exited_with(run_capture(ports, out, sizeof(out)), 0) && strstr(out, "0.0.0.0:7000") != NULL && strstr(out, "closed") != NULL
          && strstr(out, "/bin/test") != NULL, "vfw ports lists the server, its program, and that it is closed");
    check(fw_rule("allow tcp/7000") == 0 && from_outside(port, t, false) && !from_outside(port, u, true), "allow tcp/7000 lets TCP in, not UDP");
    check(fw_rule("remove tcp/7000") == 0 && !from_outside(port, t, false), "and remove closes it");
    check(fw_rule("services udp/7000") == 0 && from_outside(port, u, true) && fw_rule("services") == 0 && !from_outside(port, u, true),
          "a service's port is open while the service is up");
    check(fw_rule("inbound off") == 0 && from_outside(port, t, false), "inbound off lets everything in");
    check(fw_rule("inbound on") == 0 && !from_outside(port, t, false), "and on again refuses it");
    check(fw_rule("allow tcp/70000") != 0 && fw_rule("allow icmp/1") != 0 && fw_rule("nonsense") != 0, "what isn't a rule is refused");

    // an answer to our own datagram comes in: QEMU's name server replies to a question nobody opened a port for
    static const uint8_t question[] = { 0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 'a', 7, 'i', 'n', 'v', 'a', 'l', 'i', 'd', 0, 0, 1, 0, 1 };
    struct sockaddr_in dns = { .sin_family = AF_INET, .sin_port = htons(53) };
    inet_pton(AF_INET, "10.0.2.3", &dns.sin_addr);
    int q = socket(AF_INET, SOCK_DGRAM, 0);
    struct pollfd p = { .fd = q, .events = POLLIN };
    bool answered = false;
    for (int i = 0; i < 5 && !answered; i++) // QEMU asks the host's name server, and either datagram may be lost on the way
        answered = sendto(q, question, sizeof(question), 0, (struct sockaddr *)&dns, sizeof(dns)) == (ssize_t)sizeof(question) && poll(&p, 1, 5000) == 1;
    check(answered && recv(q, out, sizeof(out), 0) > 12 && out[0] == 0x12 && out[1] == 0x34, "the answer to our own question comes in");
    check(fw_rule("deny-out uid 1000") == 0 && exited_with(in_child(connect_out), 0), "a user with a rule against them can't connect out, bind port 80 or change the rules");
    check(fw_rule("allow-out uid 1000") == 0 && !exited_with(in_child(connect_out), 0), "and can once it is gone");
    check(fw_rule("deny-out exe /bin/test") == 0 && connect(q, (struct sockaddr *)&dns, sizeof(dns)) == -1 && errno == EACCES
          && fw_rule("allow-out exe /bin/test") == 0 && connect(q, (struct sockaddr *)&dns, sizeof(dns)) == 0, "a rule against one program");
    close(q);
    close(t);
    close(u);
}

static int works(const char *script)
{
    char *argv[] = { "/bin/dash", "-c", (char *)script, NULL };
    static char out[4096];
    int status = run_capture(argv, out, sizeof(out));
    if (!exited_with(status, 0))
        printf("test: %x from: %s\n%s\n", status, script, out);
    return exited_with(status, 0);
}

// M55d: remote login as people get it: vsvc runs the service, the firewall opens the port, and the client comes from
// outside (QEMU forwards the host's port fwport + 100 to our 22)
static char ssh_port[16];

static int ssh(const char *who, const char *cmd, char *out, size_t size)
{
    char *argv[] = { "/usr/bin/timeout", "10", "dbclient", "-y", "-y", "-i", "/tmp/rl-key", "-p", ssh_port, (char *)who, (char *)cmd, NULL };
    return run_capture(argv, out, size);
}

// a shell on a terminal of its own over ssh: sleeps, gets Ctrl-C, and must still answer
static bool ssh_ctrl_c(void)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    char *name = m >= 0 && grantpt(m) == 0 && unlockpt(m) == 0 ? ptsname(m) : NULL, slave[64], buf[4096];
    if (name == NULL)
        return false;
    snprintf(slave, sizeof(slave), "%s", name);
    int pid = fork();
    if (pid == 0)
    {
        setsid();
        int s = open(slave, O_RDWR);
        ioctl(s, TIOCSCTTY, 0);
        for (int i = 0; i < 3; i++)
            dup2(s, i);
        execl("/usr/bin/dbclient", "dbclient", "-y", "-y", "-i", "/tmp/rl-key", "-p", ssh_port, "user@10.0.2.2", (char *)NULL);
        _exit(127);
    }
    static const struct { int wait_ms; const char *text; } steps[] = { { 6000, "sleep 600\n" }, { 1500, "\003" }, { 1500, "id\n" }, { 5000, "" } };
    size_t n = 0;
    bool ok = false;
    for (int i = 0; i < 4 && !ok; i++)
    {
        struct pollfd p = { .fd = m, .events = POLLIN };
        for (time_t end = time(NULL) + (steps[i].wait_ms + 999) / 1000; time(NULL) < end && !ok;)
            if (poll(&p, 1, 200) == 1)
            {
                ssize_t r = read(m, buf + n, sizeof(buf) - 1 - n);
                if (r <= 0)
                    break;
                n += (size_t)r;
                buf[n] = '\0';
                ok = strstr(buf, "uid=1000") != NULL;
            }
        write(m, steps[i].text, strlen(steps[i].text));
    }
    close(m);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return ok;
}

static void test_remote_login(void)
{
    char cmdline[256] = "", out[2048], line[600];
    read_file("/proc/cmdline", cmdline, sizeof(cmdline));
    char *at = strstr(cmdline, "fwport=");
    snprintf(ssh_port, sizeof(ssh_port), "%d", at != NULL ? atoi(at + 7) + 100 : 0);
    unlink("/tmp/rl-key");
    char *keygen[] = { "/usr/bin/dropbearkey", "-t", "ed25519", "-f", "/tmp/rl-key", NULL };
    check(exited_with(run_capture(keygen, out, sizeof(out)), 0) && strstr(out, "ssh-ed25519 ") != NULL, "a key for logging in");
    char *pub = strstr(out, "ssh-ed25519 ");
    if (pub == NULL)
        return;
    pub[strcspn(pub, "\n")] = '\0';
    snprintf(line, sizeof(line), "%s\n", pub);
    for (int i = 0; i < 2; i++) // root's too, which must not help
    {
        const char *dir = i ? "/root/.ssh" : "/home/user/.ssh", *file = i ? "/root/.ssh/authorized_keys" : "/home/user/.ssh/authorized_keys";
        mkdir(dir, 0700);
        write_file(file, line);
        chmod(file, 0600);
        chown(dir, i ? 0 : 1000, i ? 0 : 1000);
        chown(file, i ? 0 : 1000, i ? 0 : 1000);
    }

    int vsvc = fork();
    if (vsvc == 0)
    {
        execl("/bin/vsvc", "vsvc", (char *)NULL);
        _exit(127);
    }
    sleep(3);
    check(ssh("user@10.0.2.2", "true", out, sizeof(out)) != 0, "remote login is off to begin with");
    check(rename("/etc/vsvc/ssh.off", "/etc/vsvc/ssh") == 0, "turning it on");
    int status = -1;
    for (int i = 0; i < 3 && !exited_with(status, 0); i++, sleep(1))
        status = ssh("user@10.0.2.2", "id", out, sizeof(out));
    check(exited_with(status, 0) && strstr(out, "uid=1000") != NULL, "a key logs the user in from outside");
    if (!exited_with(status, 0))
    {
        printf("test: status %x, output: %s\n", status, out);
        works("vsvc status; cat /proc/net/firewall; tail -20 /var/log/ssh.log; false");
        rename("/etc/vsvc/ssh", "/etc/vsvc/ssh.off");
        kill(vsvc, SIGTERM);
        waitpid(vsvc, NULL, 0);
        return;
    }
    read_file("/run/ssh-fingerprint", line, sizeof(line));
    check(strstr(line, "SHA256:") != NULL, "the host key's fingerprint is there to compare");
    check(!exited_with(ssh("root@10.0.2.2", "true", out, sizeof(out)), 0), "root can't log in, key or not");
    setenv("DROPBEAR_PASSWORD", "user", 1);
    char *password[] = { "/usr/bin/timeout", "10", "dbclient", "-y", "-y", "-p", ssh_port, "user@10.0.2.2", "echo let-in", NULL };
    status = run_capture(password, out, sizeof(out));
    unsetenv("DROPBEAR_PASSWORD");
    check(!exited_with(status, 0) && strstr(out, "let-in") == NULL, "a password doesn't log in");
    char cmd[400];
    snprintf(cmd, sizeof(cmd), "head -c 300000 /bin/test > /tmp/rl-a; printf '#!/bin/dash\\nexec dbclient -y -y \"$@\"\\n' > /tmp/rl-ssh; chmod 755 /tmp/rl-ssh; timeout 30 scp -S /tmp/rl-ssh -i /tmp/rl-key -P %s /tmp/rl-a user@10.0.2.2:rl-b"
             " && cmp /tmp/rl-a /home/user/rl-b && rm /home/user/rl-b /tmp/rl-a", ssh_port);
    check(works(cmd), "scp copies a file");
    // SFTP's first message and its answer (type 2, version 3): the server is started and speaks it
    snprintf(cmd, sizeof(cmd), "(printf '\\0\\0\\0\\005\\001\\0\\0\\0\\003'; sleep 3) | dbclient -y -y -i /tmp/rl-key -p %s -s user@10.0.2.2 sftp"
             " | od -An -tx1 | tr -d ' \\n' | grep -q '^........0200000003'", ssh_port);
    check(works(cmd), "the sftp server answers");
    check(ssh_ctrl_c(), "Ctrl-C ends a program in the remote shell, not the shell");
    check(rename("/etc/vsvc/ssh", "/etc/vsvc/ssh.off") == 0 && sleep(2) == 0 && ssh("user@10.0.2.2", "true", out, sizeof(out)) != 0,
          "turning remote login off closes the port");
    kill(vsvc, SIGTERM);
    waitpid(vsvc, NULL, 0);
    works("kill $(ps | sed -n 's/^ *\\([0-9]*\\) .*fetch$/\\1/p') 2>/dev/null; sleep 1"); // a service's look for updates: it would still run when make test counts the memory
}

static volatile int chld_code, chld_pid, chld_status;
static void on_chld(int sig, siginfo_t *si, void *uc)
{
    (void)sig, (void)uc;
    chld_code = si->si_code, chld_pid = si->si_pid, chld_status = si->si_status;
}

static void test_sigchld(void)
{
    struct sigaction a = { .sa_sigaction = on_chld, .sa_flags = SA_SIGINFO }, old;
    sigaction(SIGCHLD, &a, &old);
    int pid = fork(), status;
    if (pid == 0)
        _exit(7);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR && chld_pid == 0)
        ;
    bool exited = chld_code == CLD_EXITED && chld_pid == pid && chld_status == 7;
    waitpid(pid, &status, 0);
    chld_pid = 0;
    if ((pid = fork()) == 0)
        pause();
    kill(pid, SIGKILL);
    while (chld_pid == 0)
        usleep(1000);
    check(exited && chld_code == CLD_KILLED && chld_pid == pid && chld_status == SIGKILL, "a SIGCHLD handler is told which child ended, and how");
    waitpid(pid, &status, 0);
    sigaction(SIGCHLD, &old, NULL);
    check(works("timeout 5 true && ! timeout 5 false"), "timeout passes on its command's exit status");
    check(works("printf abcdef | grep -q '^..c' && ! printf abcdef | grep -q '^..d'"), "grep finds a pattern that begins with ^. (toybox's own bug)");
}

// M59a: the blank 320 MiB disk of make test: partitioned, formatted, mounted, grown and unmounted while running
static int disk_as_user(void)
{
    if (setgid(1000) < 0 || setuid(1000) < 0)
        return 1;
    return open("/dev/vda", O_RDONLY) >= 0 || RAW2(SYS_UMOUNT, "/tmp/m1", 0) != -EPERM ? 2 : 0;
}

// M61a: the firmware's boot menu. The machine's own entries are as they were afterwards
static void test_efi(void)
{
    uint16_t before[64], now[64];
    int n = efi_order(before, 64), k;
    if (n == 0 && errno == ENODEV)
    {
        printf("test: efi: this machine did not start with UEFI\n");
        return;
    }
    uint8_t guid[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    struct efi_entry e = { 0 };
    bool added = efi_entry_add("VEL test", "\\EFI\\BOOT\\BOOTX64.EFI", 1, 2048, 1048576, guid);
    k = efi_order(now, 64);
    check(added && k == n + 1 && memcmp(now + 1, before, (size_t)n * 2) == 0 && efi_entry_read(now[0], &e) && strcmp(e.label, "VEL test") == 0
          && memcmp(e.partition, guid, 16) == 0, "efi: a boot entry is made and tried first");
    check(efi_entry_add("VEL test", "\\EFI\\BOOT\\BOOTX64.EFI", 1, 2048, 1048576, guid) && efi_order(now, 64) == n + 1, "efi: the same entry again replaces it");
    check(works("efiboot | grep 'VEL test'"), "efiboot lists it");
    check(efi_entry_delete(now[0]) && efi_order(now, 64) == n && memcmp(now, before, (size_t)n * 2) == 0, "efi: deleted, the order is as before");
    char big[4096];
    check(efi_get("NoSuchVariable", big, sizeof(big)) < 0 && errno == ENOENT, "efi: a variable that is not there");
    pid_t pid = fork();
    if (pid == 0)
        _exit(setuid(1000) < 0 || efi_get("BootOrder", big, sizeof(big)) >= 0 || errno != EPERM);
    int status = -1;
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "efi: only root reads or writes them");
}

// the root shell behind a window (admin.h), as vauth starts it: what is written to its socket runs, and the answer comes back
static bool helper_answers(const char *program)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "/tmp/admin-test" };
    char out[64] = "";
    unlink(a.sun_path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 1) < 0)
        return false;
    pid_t pid = fork();
    if (pid == 0)
    {
        execl(program, program, "--helper", a.sun_path, (char *)NULL);
        _exit(127);
    }
    struct pollfd p = { .fd = s, .events = POLLIN };
    int fd = poll(&p, 1, 20000) == 1 ? accept(s, NULL, NULL) : -1;
    if (fd >= 0)
    {
        write(fd, "echo $((40 + 2)); exit\n", 23);
        for (ssize_t n, at = 0; at < (ssize_t)sizeof(out) - 1 && (n = read(fd, out + at, sizeof(out) - 1 - (size_t)at)) > 0;)
            at += n;
        close(fd);
    }
    close(s);
    unlink(a.sun_path);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return strcmp(out, "42\n") == 0;
}

// M59a, M61a: Disk utility and the Installer, and what they get from vpart
static void test_disk_apps(void)
{
    check(helper_answers("/bin/installer") && helper_answers("/bin/disks"), "Installer, Disk utility: the root shell behind the window answers");
    char out[4096];
    char *disks[] = { "/bin/wm", "/bin/disks", "--selftest", NULL }, *inst[] = { "/bin/wm", "/bin/installer", "--selftest", NULL };
    int status = run_capture(disks, out, sizeof(out));
    fputs(out, stdout);
    check(exited_with(status, 0) && strstr(out, "disks-selftest: ok\n") != NULL, "Disk utility: reads the disks, quotes what it runs, no text cut off");
    status = run_capture(inst, out, sizeof(out));
    fputs(out, stdout);
    check(exited_with(status, 0) && strstr(out, "installer-selftest: ok\n") != NULL, "Installer: the ways to install, its answers, no text cut off");
#ifdef __x86_64__ // the qemu port isn't in the ARM image
    char *vms[] = { "/bin/wm", "/bin/vms", "--selftest", NULL };
    status = run_capture(vms, out, sizeof(out));
    fputs(out, stdout);
    check(exited_with(status, 0) && strstr(out, "vms-selftest: ok\n") != NULL, "Virtual machines: makes one, starts QEMU with its settings, deletes it");
#endif
    check(works("vpart raw | grep ' / '"), "vpart raw has the root and where it is mounted");
    if (access("/dev/nvme0n1", F_OK) == 0)
        check(works("vpart health /dev/nvme0n1 | grep 'Health: good'; vpart health /dev/sda | grep 'Health: good'"), "an NVMe and a SATA disk report their health");
}

static void test_partitions(void)
{
    char disk[32] = "";
    for (char c = 'a'; c <= 'f' && !disk[0]; c++)
    {
        struct stat st;
        char dev[32];
        snprintf(dev, sizeof(dev), "/dev/vd%c", c);
        int fd = open(dev, O_RDONLY);
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) && lseek(fd, 0, SEEK_END) == 320 << 20)
            strcpy(disk, dev);
        close(fd);
    }
    check(disk[0], "the blank disk is in /dev, a block device of 320 MiB");
    if (!disk[0])
        return;
    setenv("D", disk, 1);
    check(works("set -e; vpart new $D --yes; vpart add $D 100M linux files; vpart add $D 64M efi; vpart list $D | grep '1 .*100 MiB'"), "vpart makes partitions");
    check(works("set -e; mkfs.ext4 -q ${D}1; mkfs.fat -F 32 ${D}2; mkdir -p /tmp/m1 /tmp/m2; mount ${D}1 /tmp/m1; mount ${D}2 /tmp/m2"),
          "mkfs.ext4 and mkfs.fat format them, and they mount without a reboot");
    check(works("set -e; cp -r /usr/include /tmp/m1/; echo hello > /tmp/m2/hello.txt; grep -q hello /tmp/m2/hello.txt; mount | grep '/tmp/m1 ext2'"), "files are written on both");
    int open_there = open("/tmp/m1/include/stdio.h", O_RDONLY);
    check(RAW2(SYS_UMOUNT, "/tmp/m1", 0) == -EBUSY && access("/tmp/m1/include/stdio.h", R_OK) == 0, "a filesystem with an open file stays mounted");
    close(open_there);
    char sector[512] = { 0 };
    char part[40];
    snprintf(part, sizeof(part), "%s1", disk);
    int raw = open(part, O_RDWR);
    check(pread(raw, sector, 512, 0) == 512 && pwrite(raw, sector, 512, 0) == -1 && errno == EBUSY, "nobody writes under a mounted filesystem");
    close(raw);
    check(exited_with(in_child(disk_as_user), 0), "a user can neither read a disk nor unmount one");
    check(works("set -e; umount /tmp/m1; umount /tmp/m2; test ! -e /tmp/m1/include; e2fsck -f -n ${D}1; fsck.fat -n ${D}2"), "both unmount and check clean");
    check(works("set -e; vpart delete $D 2 --yes; test ! -e ${D}2; vpart grow $D 1 200M; mount ${D}1 /tmp/m1; diff -r /usr/include /tmp/m1/include;"
             " umount /tmp/m1; e2fsck -f -n ${D}1"), "a partition grows into free space with its files intact");
    // after a power cut: a filesystem without a journal, marked in use, with a wrong count of free blocks
    check(works("set -e; mkfs.ext2 -q -F ${D}1; mount ${D}1 /tmp/m1; cp /bin/vsvc /tmp/m1/; umount /tmp/m1; printf '\\0\\0' | dd of=${D}1 bs=1 seek=1082 conv=notrunc 2>/dev/null;"
                " printf '\\1' | dd of=${D}1 bs=1 seek=1036 conv=notrunc 2>/dev/null; mount ${D}1 /tmp/m1; /usr/libexec/disk-check; cmp /bin/vsvc /tmp/m1/vsvc; umount /tmp/m1; e2fsck -f -n ${D}1"),
          "a damaged filesystem is repaired at boot and mounted again");
    // M51c: a mirror of two partitions, each of which is lost in turn
    setenv("W", "i=0; while mirror | grep -q copying; do i=$((i+1)); test $i -lt 300; sleep 0.2; done", 1);
    check(works("set -e; vpart new $D --yes; vpart add $D 40M linux one; vpart add $D 44M linux two; mkfs.ext2 -q ${D}1; M=$(mirror create ${D}1 ${D}2 --yes); test -b $M; mount ${D}1 /tmp/m1 2>/dev/null && exit 1;"
                " mkfs.ext4 -q $M; mount $M /tmp/m1; cp -r /usr/include /tmp/m1/; sync; eval \"$W\"; mirror | grep 'md. 39 MiB .*1: good, .*2: good'"),
          "mirror makes one disk of two partitions and copies while it is written to");
    check(works("mirror stop md0 2>/dev/null && exit 1; mirror create ${D}1 ${D}2 --yes 2>/dev/null && exit 1; vpart delete $D 1 --yes && exit 1; dd if=/dev/zero of=${D}1 bs=4096 count=1 2>/dev/null && exit 1; mirror"),
          "while it is in use nobody stops it or writes to one of the two");
    check(works("set -e; mirror remove md0 ${D}1; mirror remove md0 ${D}2 2>/dev/null && exit 1; mirror > /dev/null && exit 1; echo later > /tmp/m1/later; mirror add md0 ${D}1 --yes; echo more >> /tmp/m1/later; eval \"$W\"; mirror;"
                " mirror remove md0 ${D}2; sync; umount /tmp/m1; mirror stop md0; test ! -e /dev/md0; mirror start $D; mount /dev/md0 /tmp/m1;"
                " diff -r /usr/include /tmp/m1/include; test \"$(cat /tmp/m1/later)\" = \"later\nmore\"; umount /tmp/m1; e2fsck -f -n /dev/md0"),
          "it goes on without either half, and the new copy has everything");
    check(works("set -e; mirror stop md0; mirror start ${D}2; mirror | grep good; eval \"$W\"; mirror; mirror stop md0; A=$(dd if=${D}1 bs=65536 skip=1 count=639 2>/dev/null | sha256sum); B=$(dd if=${D}2 bs=65536 skip=1 count=639 2>/dev/null | sha256sum); test \"$A\" = \"$B\"; vpart new $D --yes; vpart add $D 200M linux files; mkfs.ext4 -q ${D}1"),
          "started again, the half that was away gets a new copy: both are equal");
    // M36g: an encrypted partition, beside whatever else is unlocked
    check(works("set -e; vpart add $D 60M linux secret; dd if=/dev/zero of=${D}2 bs=4096 count=1 2>/dev/null; vcrypt check ${D}2 && exit 1; printf 'one two\\none two\\n' | vcrypt format ${D}2 --yes; vcrypt check ${D}2;"
                " echo wrong | vcrypt open ${D}2 && exit 1; echo 'one two' | vcrypt open ${D}2; mkfs.ext4 -q ${D}2c; mount ${D}2c /tmp/m2; echo VEL-CRYPT-SECRET > /tmp/m2/note"),
          "vcrypt encrypts a partition; the right passphrase opens it");
    check(works("vcrypt close ${D}2 && exit 1; vpart delete $D 2 --yes && exit 1; dd if=/dev/zero of=${D}2 bs=4096 seek=1 count=1 2>/dev/null && exit 1; vpart new $D --yes && exit 1; grep SECRET /tmp/m2/note"),
          "while it is mounted nobody closes, deletes or writes over it");
    check(works("set -e; printf 'one two\\nthree\\nthree\\n' | vcrypt passwd ${D}2; umount /tmp/m2; vcrypt close ${D}2; test ! -e ${D}2c; sync; ! grep -a -q VEL-CRYPT-SECRET ${D}2;"
                " echo 'one two' | vcrypt open ${D}2 && exit 1; echo three | vcrypt open ${D}2; mount ${D}2c /tmp/m2; grep SECRET /tmp/m2/note; umount /tmp/m2; e2fsck -f -n ${D}2c; vcrypt close ${D}2"),
          "the passphrase changes while it is in use; the disk shows no plain text");
    char mounts[1024] = "", root[32] = "", cmd[128];
    read_file("/proc/mounts", mounts, sizeof(mounts));
    sscanf(mounts, "%31[a-z]", root); // "vdb2 / ext2 ...": the first line is the root's
    snprintf(cmd, sizeof(cmd), "vpart new /dev/%s --yes 2>/dev/null; test $? = 1", root);
    check(works(cmd) && access("/bin/test", X_OK) == 0, "the disk the system runs from can't be repartitioned");
    works("rmdir /tmp/m1 /tmp/m2");
}

// M59b: what is free is told to the disk, and files stay in few pieces
static int pieces(const char *path)
{
    char out[512] = "";
    int n = -1;
    run_capture((char *const[]){ "/bin/filefrag", (char *)path, NULL }, out, sizeof(out));
    char *p = strstr(out, ": ");
    if (p != NULL)
        sscanf(p, ": %d extent", &n);
    return n;
}

static bool all_are(const char *buf, size_t n, char c)
{
    size_t i = 0;
    while (i < n && buf[i] == c)
        i++;
    return i == n;
}

// M58a: /dev/fuse with programs that behave badly, then sshfs, on this machine's own SSH server
static int fuse_fd; // of the filesystem: a child that waits for its answer must not have it open, or it would wait for itself
static int fuse_stat_there(void)
{
    close(fuse_fd);
    struct stat st;
    return stat("/tmp/fuse/bad/x", &st) == 0 ? 0 : errno;
}

static pid_t start_child(int (*fn)(void))
{
    pid_t pid = fork();
    if (pid == 0)
        _exit(fn());
    return pid;
}

static void test_fuse(void)
{
    mkdir("/tmp/fuse", 0755);
    mkdir("/tmp/fuse/bad", 0755);
    char buf[16384];
    int status = -1, fd = open("/dev/fuse", O_RDWR), other = open("/dev/null", O_RDWR);
    check(read(fd, buf, sizeof(buf)) == -1 && errno == EPERM && RAW4(SYS_FUSE_MOUNT, other, "/tmp/fuse/bad", "fuse", 0) == -EINVAL
              && RAW4(SYS_FUSE_MOUNT, fd, "/tmp/fuse/bad", "ext2", 0) == -EINVAL && RAW4(SYS_FUSE_MOUNT, fd, "/tmp/fuse/none", "fuse", 0) == -ENOENT, "/dev/fuse mounts only itself, where there is a directory");
    fuse_fd = fd = (close(fd), open("/dev/fuse", O_RDWR | O_NONBLOCK));
    check(RAW4(SYS_FUSE_MOUNT, fd, "/tmp/fuse/bad", "fuse.bad", 0) == 0 && RAW4(SYS_FUSE_MOUNT, fd, "/tmp/fuse", "fuse", 0) == -EBUSY
              && read(fd, buf, 100) == -1 && errno == EINVAL, "a FUSE filesystem is mounted once, and its program offers enough room");
    // nobody answers: who asks can be killed
    pid_t asks = start_child(fuse_stat_there);
    usleep(200000);
    check(waitpid(asks, &status, WNOHANG) == 0 && kill(asks, SIGTERM) == 0 && waitpid(asks, &status, 0) == asks && killed_by(status, SIGTERM), "a program that waits for a filesystem's answer can be killed");
    // INIT, answered; then a wrong answer to everything
    uint32_t init[20] = { 80, 0, 0, 0, 7, 31, 0, 0, 0, 65536 };
    ssize_t n = read(fd, buf, sizeof(buf));
    memcpy(&init[2], buf + 8, 8);
    check(n == 56 && ((uint32_t *)buf)[1] == 26 && write(fd, init, 80) == 80 && write(fd, init, 80) == -1 && errno == ENOENT, "the first request is INIT, and it has one answer");
    asks = start_child(fuse_stat_there);
    for (int tries = 0; tries < 200 && waitpid(asks, &status, WNOHANG) == 0; tries++)
    {
        if ((n = read(fd, buf, sizeof(buf))) < 40)
        {
            usleep(10000);
            continue;
        }
        uint32_t head[4] = { 16, 0 };
        memcpy(&head[2], buf + 8, 8);
        check(write(fd, (uint32_t[]){ 16, 5, head[2], head[3] }, 16) == -1 && errno == EINVAL, "an answer with a positive error is refused");
        write(fd, head, 16); // an empty answer
    }
    check(exited_with(status, ENOENT), "an empty answer to LOOKUP is no file");
    asks = start_child(fuse_stat_there);
    usleep(200000);
    close(fd);
    waitpid(asks, &status, 0);
    DIR *gone = opendir("/tmp/fuse/bad");
    errno = 0;
    bool told = gone != NULL && readdir(gone) == NULL && errno == ENOTCONN;
    if (gone != NULL)
        closedir(gone);
    check(told && exited_with(status, ENOENT) && works("umount /tmp/fuse/bad; ls /tmp/fuse/bad"), "when its program is gone the filesystem has no files, and can be unmounted");
    close(other);

    // sshfs
    check(works("set -e; rm -rf /tmp/fuse/there /tmp/fuse/key* /tmp/fuse/host* /root/.ssh/known_hosts /home/user/.ssh/known_hosts; mkdir -p /tmp/fuse/there /tmp/fuse/here /tmp/fuse/mine /root/.ssh; chmod 700 /root/.ssh; cd /tmp/fuse\n"
                "dropbearkey -t ed25519 -f key | grep '^ssh-' > /root/.ssh/authorized_keys; chmod 600 /root/.ssh/authorized_keys; dropbearkey -t ed25519 -f host > /dev/null\n"
                "dropbear -r /tmp/fuse/host -p 127.0.0.1:2224 -P /tmp/fuse/pid > /dev/null 2>&1\n"
                "sshfs -y -p 2224 -i /tmp/fuse/key root@127.0.0.1:/tmp/fuse/there /tmp/fuse/here; grep '/tmp/fuse/here fuse.sshfs' /proc/mounts"), "sshfs mounts a folder over SSH");
    check(works("set -e; cd /tmp/fuse; cp -r /usr/include/sys here/sys; diff -r /usr/include/sys there/sys; diff -r here/sys there/sys; test \"$(ls here/sys | wc -l)\" = \"$(ls /usr/include/sys | wc -l)\""), "a tree of files is copied there and read back");
    check(works("set -e; cd /tmp/fuse; head -c 5000000 /dev/urandom > big; cp big here/big; cmp big there/big; cat here/big > again; cmp big again; echo more >> here/big; tail -c 5 there/big | grep more; echo short > here/big; test \"$(cat there/big)\" = short"), "a large file is written, read, appended to and cut");
    check(works("set -e; cd /tmp/fuse/here; mkdir d; echo one > d/a; mv d/a d/b; test ! -e d/a; echo two > d/a; mv d/a d/b; grep two ../there/d/b; rmdir d 2> /dev/null && exit 1; ln -s d/b link; test \"$(readlink link)\" = d/b; grep two link;"
                " chmod 640 d/b; test \"$(stat -c %a ../there/d/b)\" = 640; ln d/b hard; test \"$(stat -c %h ../there/hard)\" = 2; rm hard link; rm -r d; test ! -e ../there/d"), "files there are renamed, replaced, linked and removed");
    check(works("set -e; cd /tmp/fuse; echo old > there/note; cat here/note; echo a new line > there/note; sleep 1.2; grep 'a new line' here/note; cp /bin/dash here/dash; here/dash -c 'exit 7' || test $? = 7"), "what changes there is seen here, and a program there runs here");
    check(works("exec 9< /tmp/fuse/here/note; umount /tmp/fuse/here 2> /dev/null && exit 1; exec 9<&-; umount /tmp/fuse/here && test ! -e /tmp/fuse/here/note && test -e /tmp/fuse/there/note"), "it is unmounted once nobody uses it");
    capture_uid = 1000;
    chown("/tmp/fuse/mine", 1000, 1000), chown("/tmp/fuse/key", 1000, 1000);
    check(works("export HOME=/home/user; sshfs -y -p 2224 -i /tmp/fuse/key root@127.0.0.1:/tmp/fuse/there /tmp 2> /dev/null && exit 1; sshfs -y -p 2224 -i /tmp/fuse/key root@127.0.0.1:/tmp/fuse/there /tmp/fuse/mine && cat /tmp/fuse/mine/note"), "a user mounts on their own directory only");
    capture_uid = -1;
    check(works("cat /tmp/fuse/mine/note 2> /dev/null && exit 1; true"), "nobody else, not even root, sees into it");
    capture_uid = 1000;
    check(works("umount /tmp/fuse/mine && umount /tmp/fuse 2> /dev/null; umount /proc 2> /dev/null && exit 1; true"), "and only what they mounted do they unmount");
    capture_uid = -1;
    works("kill $(cat /tmp/fuse/pid)");
}

static void test_trim(void)
{
    static char buf[65536];
    char disk[32] = "", part[40], path[64];
    // every kind of disk controller the machine has: a few sectors are written, and trimmed ones read as zeros in QEMU
    const char *const raw[] = { "/dev/sda", "/dev/nvme0n1" };
    for (int i = 0; i < 2; i++)
    {
        static char old[65536];
        uint64_t range[2] = { 1 << 20, sizeof(buf) };
        int fd = open(raw[i], O_RDWR);
        if (fd < 0)
            continue;
        memset(buf, 'T', sizeof(buf));
        bool ok = pread(fd, old, sizeof(old), 1 << 20) == sizeof(old) && pwrite(fd, buf, sizeof(buf), 1 << 20) == sizeof(buf) && ioctl(fd, SYS_BLKFLSBUF, 0) == 0
                  && ioctl(fd, SYS_BLKDISCARD, range) == 0 && pread(fd, buf, sizeof(buf), 1 << 20) == sizeof(buf) && all_are(buf, sizeof(buf), 0);
        check(ok, i == 0 ? "a SATA disk trims" : "an NVMe disk trims");
        pwrite(fd, old, sizeof(old), 1 << 20);
        close(fd);
    }
    for (char c = 'a'; c <= 'f' && !disk[0]; c++)
    {
        snprintf(path, sizeof(path), "/dev/vd%c", c);
        int fd = open(path, O_RDONLY);
        if (fd >= 0 && lseek(fd, 0, SEEK_END) == 320 << 20)
            strcpy(disk, path);
        close(fd);
    }
    if (!disk[0])
        return check(false, "the blank disk is there");
    setenv("D", disk, 1);
    snprintf(part, sizeof(part), "%s1", disk);
    for (int fs = 0; fs < 2; fs++)
    {
        setenv("T", fs == 0 ? "ext2" : "ext4", 1);
        printf("test: ext%c\n", fs == 0 ? '2' : '4');
        check(works("set -e; vpart new $D --yes; vpart add $D 300M linux files; mkfs.$T -q ${D}1; mkdir -p /tmp/tr; mount ${D}1 /tmp/tr"), "a filesystem to fill");
        int fd[3], most = 0;
        for (int i = 0; i < 3; i++)
        {
            snprintf(path, sizeof(path), "/tmp/tr/grow%d", i);
            fd[i] = open(path, O_RDWR | O_CREAT, 0644);
        }
        bool ok = true;
        for (int k = 0; k < 100; k++)
            for (int i = 0; i < 3; i++)
            {
                memset(buf, 'a' + i, sizeof(buf));
                ok &= write(fd[i], buf, sizeof(buf)) == sizeof(buf);
            }
        for (int i = 0; i < 3; i++)
        {
            close(fd[i]);
            snprintf(path, sizeof(path), "/tmp/tr/grow%d", i);
            int n = pieces(path);
            most = n < 1 ? 1000 : n > most ? n : most;
        }
        check(ok && most <= 16, "files that grow at the same time stay in few pieces");
        printf("test: at most %d pieces of 6.4 MiB\n", most);
        // filled and emptied again and again
        srand(59);
        for (int round = 0; round < 6; round++)
            for (int i = 0; i < 40; i++)
            {
                snprintf(path, sizeof(path), "/tmp/tr/f%d", i);
                if (rand() % 2 == 0)
                    unlink(path);
                int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                for (int k = rand() % 24; k >= 0; k--)
                    write(f, buf, sizeof(buf));
                close(f);
            }
        int f = open("/tmp/tr/big", O_WRONLY | O_CREAT, 0644);
        memset(buf, 'B', sizeof(buf));
        for (int k = 0; k < 400; k++)
            ok &= write(f, buf, sizeof(buf)) == sizeof(buf);
        close(f);
        int n = pieces("/tmp/tr/big");
        check(ok && n >= 1 && n <= 40, "so does one written to a disk filled and emptied many times");
        printf("test: %d pieces of 25 MiB\n", n);

        // where big's largest piece is, on the disk: it is there, and after a trim it is not
        char out[8192];
        unsigned long long at = 0, best = 0, l, p, len;
        run_capture((char *const[]){ "/bin/filefrag", "-v", "/tmp/tr/big", NULL }, out, sizeof(out));
        for (char *q = out; sscanf(q, "%llu %llu %llu", &l, &p, &len) == 3; q = strchr(q, '\n') + 1)
            if (len > best)
                at = p, best = len;
        sync();
        int dev = open(part, O_RDONLY);
        check(best >= 1 << 20 && pread(dev, buf, sizeof(buf), (off_t)at) == sizeof(buf) && all_are(buf, sizeof(buf), 'B'), "filefrag says where a file is on the disk");
        cli_check("rm /tmp/tr/big && fstrim -v /tmp/tr", "/tmp/tr: ", "fstrim tells the disk what is free");
        check(pread(dev, buf, sizeof(buf), (off_t)at) == sizeof(buf) && all_are(buf, sizeof(buf), 0), "the disk has let go of a deleted file's blocks");
        close(dev);
        check(works("set -e; i=0; for f in a b c; do head -c 6553600 /tmp/tr/grow$i | tr -d $f | wc -c | grep -qx ' *0'; i=$((i+1)); done; umount /tmp/tr; e2fsck -f -n ${D}1; e2freefrag ${D}1 | grep -i 'free'"),
              "the files that stay are whole, and the filesystem is in order");
    }
    check(works("vpart new $D --yes; rmdir /tmp/tr; fstrim /tmp 2>/dev/null; [ $? = 1 ]"), "a filesystem in memory has nothing to trim");
}

// M62: ptrace, /proc/PID/maps and mem, strace
static volatile long traced_word = 1;

static __attribute__((noinline)) int traced_function(int x)
{
    __asm__ volatile ("" : "+r"(x));
    return x + 1;
}

static int trace_wait(int pid) // -> the signal of its next stop, with PTRACE_O_TRACESYSGOOD's 0x80, or -1
{
    int status;
    return waitpid(pid, &status, 0) == pid && WIFSTOPPED(status) ? WSTOPSIG(status) : -1;
}

static int trace_refused(void) // as user: another user's process, and what a traced setuid program runs as
{
    char out[128] = "", path[64];
    if (setgid(1000) < 0 || setuid(1000) < 0)
        return 1;
    if (ptrace(PTRACE_ATTACH, getppid(), NULL, NULL) != -1 || errno != EPERM)
        return 2;
    snprintf(path, sizeof(path), "/proc/%d/mem", getppid());
    if (open(path, O_RDONLY) >= 0)
        return 3;
    if (ptrace(PTRACE_ATTACH, 1, NULL, NULL) != -1)
        return 4;
    int fds[2];
    pipe(fds);
    int pid = fork();
    if (pid == 0)
    {
        dup2(fds[1], STDOUT_FILENO);
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        execl("/tmp/suid-id", "id", (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    if (trace_wait(pid) != SIGTRAP || ptrace(PTRACE_CONT, pid, NULL, NULL) < 0)
        return 5;
    read(fds[0], out, sizeof(out) - 1);
    int status = 0;
    waitpid(pid, &status, 0);
    if (strstr(out, "euid=1000") == NULL)
        return 6;
    // and one that runs as root already
    pid = fork();
    if (pid == 0)
    {
        execl("/tmp/suid-sleep", "sleep", "5", (char *)NULL);
        _exit(127);
    }
    usleep(300000);
    bool refused = ptrace(PTRACE_ATTACH, pid, NULL, NULL) == -1 && errno == EPERM;
    kill(pid, SIGKILL); // allowed: its real user is still ours
    waitpid(pid, &status, 0);
    return refused ? 0 : 7;
}

// M65: more memory than the machine has (tools/swap-test.sh: 512 MiB and a swap partition, /dev/vdb1)
#define SWAP_MIB 600
static long swap_kb(const char *key)
{
    char text[512], *at;
    return read_file("/proc/meminfo", text, sizeof(text)) > 0 && (at = strstr(text, key)) ? atol(at + strlen(key)) : -1;
}

static bool swap_page_ok(const uint64_t *p, uint64_t i)
{
    uint64_t x = i + 1;
    for (int k = 128; k < 511 && i % 3 != 0; k++)
    {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        if (p[k] != (x ^ x >> 29))
            return false;
    }
    return p[0] == i * 0x9E3779B97F4A7C15ull && memcmp(p + 1, "VEL-SWAP-SECRET", 15) == 0 && p[511] == ~i;
}

static bool swap_all_ok(const uint64_t *mem, uint64_t pages)
{
    for (uint64_t i = 0; i < pages; i++)
        if (!swap_page_ok(mem + i * 512, i))
            return printf("swap: page %lu is wrong\n", (unsigned long)i), false;
    return true;
}

static uint64_t *swap_fill(uint64_t pages)
{
    uint64_t *mem = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (uint64_t i = 0; mem != MAP_FAILED && i < pages; i++)
    {
        mem[i * 512] = i * 0x9E3779B97F4A7C15ull;
        memcpy(&mem[i * 512 + 1], "VEL-SWAP-SECRET", 15);
        mem[i * 512 + 511] = ~i;
        uint64_t x = i + 1;
        for (int k = 128; k < 511 && i % 3 != 0; k++) // two of three don't compress, so the disk gets something to do
            mem[i * 512 + k] = x = x * 6364136223846793005ull + 1442695040888963407ull, mem[i * 512 + k] ^= x >> 29;
    }
    return mem;
}

// a symlink isn't opened with O_NOFOLLOW, though its target would be
static void test_nofollow(void)
{
    char d[] = "/tmp/nofollowXXXXXX", to[64], link[64];
    if (mkdtemp(d) == NULL)
        return;
    snprintf(to, sizeof(to), "%s/to", d);
    snprintf(link, sizeof(link), "%s/link", d);
    int fd = open(to, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600);
    bool ok = fd >= 0 && symlink(to, link) == 0;
    close(fd);
    fd = open(link, O_RDONLY);
    ok &= fd >= 0;
    close(fd);
    ok &= open(link, O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP && open(link, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600) < 0 && errno == ELOOP;
    check(ok, "open: O_NOFOLLOW refuses a symlink");
    unlink(link);
    unlink(to);
    rmdir(d);
}

// M50a: programs of a real Linux, on the disk tools/linux-test.sh makes
static void test_linux(void)
{
    char out[8192];
    struct stat st;
    mkdir("/compat", 0755);
    mkdir("/compat/linux", 0755);
    char *mount[] = { "/bin/mount", "/dev/vdb1", "/compat/linux", NULL }, *umount[] = { "/bin/umount", "/media/vdb1", NULL };
    if (stat("/media/vdb1/test/check", &st) < 0 || !exited_with(run_capture(umount, out, sizeof(out)), 0) || !exited_with(run_capture(mount, out, sizeof(out)), 0) || stat("/compat/linux/test/check", &st) < 0)
    {
        printf("test: linux: only in make test-linux's machine\n");
        return;
    }
    static char *const runs[][5] = { { "/compat/linux/test/check", NULL }, { "/compat/linux/test/check-static", NULL },
                                     { "/compat/linux/test/check32", NULL }, { "/compat/linux/test/check32-static", NULL },
                                     { "/compat/linux/bin/bash", "/test/check.sh", NULL },
                                     { "/compat/linux/bin/python3", "/test/check.py", NULL },
                                     { "/compat/linux/test/go", "--version", NULL },
                                     // (the shell has the window wm made, which keeps wm going)
                                     { "/bin/wm", "/bin/dash", "-c", "/bin/linux python3 /test/display.py; exit", NULL } };
    for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++)
    {
        if (stat(runs[i][0], &st) < 0)
            continue; // the build machine makes no 32-bit programs, or has no Go one
        int status = run_capture(runs[i], out, sizeof(out));
        printf("%s", out);
        char name[128];
        snprintf(name, sizeof(name), "a Linux program: %s %s", runs[i][0], runs[i][1] != NULL ? runs[i][1] : "");
        check(exited_with(status, 0) && (strcmp(runs[i][0], "/bin/wm") != 0 || strstr(out, "linux: display: 0 failed\n") != NULL), name); // wm's status isn't its program's
    }
}

// a program that fills this much memory once *go is written to. Forked before the caller fills its own: what two processes
// share after a fork is never written out
static pid_t swap_presser(int mib, int *go)
{
    int p[2];
    char c;
    if (pipe(p) < 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0)
    {
        close(p[1]);
        _exit(read(p[0], &c, 1) != 1 || swap_fill(mib * 256ull) == MAP_FAILED);
    }
    close(p[0]);
    *go = p[1];
    return pid;
}

static int swap_press(pid_t pid, int go) // its wait status
{
    int status = -1;
    write(go, "x", 1);
    close(go);
    waitpid(pid, &status, 0);
    return status;
}

static void test_swap(void)
{
    struct stat st;
    if (stat("/dev/vdb1", &st) < 0 || swap_kb("MemTotal: ") > 600 * 1024)
    {
        printf("test: swap: only in make test-swap's machine\n");
        return;
    }
    char out[256];
    uint64_t pages = SWAP_MIB * 256ull;
    pid_t pid = fork();
    int status = 0;
    if (pid == 0)
        _exit(swap_all_ok(swap_fill(pages), pages) ? 0 : 1);
    waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "without swap, a program larger than memory is killed");

    char *onroot[] = { "/bin/swapon", "/dev/vda2", NULL }, *on[] = { "/bin/swapon", "/dev/vdb1", NULL }, *off[] = { "/bin/swapoff", NULL };
    check(!exited_with(run_capture(onroot, out, sizeof(out)), 0), "swapon refuses the root partition");
    check(exited_with(run_capture(on, out, sizeof(out)), 0) && swap_kb("SwapTotal: ") > 1000 * 1024 && !exited_with(run_capture(on, out, sizeof(out)), 0), "swapon");

    // a reader blocked in a system call keeps its buffer; the answers of another program meanwhile
    int in[2], back[2];
    if (pipe(in) < 0 || pipe(back) < 0)
        return;
    pid_t echo = fork();
    if (echo == 0)
    {
        close(in[1]);
        char *buf = malloc(1 << 20);
        memset(buf, 7, 1 << 20);
        for (long n; (n = read(in[0], buf + 500000, 4096)) > 0;)
            write(back[1], buf + 500000, n);
        _exit(0);
    }
    pid = fork();
    if (pid == 0)
    {
        time_t t0 = time(NULL), t1;
        uint64_t *mem = swap_fill(pages);
        t1 = time(NULL);
        if (mem == MAP_FAILED || !swap_all_ok(mem, pages))
            _exit(1);
        printf("test: swap: %d MiB written in %ld s, read back in %ld s\n", SWAP_MIB, (long)(t1 - t0), (long)(time(NULL) - t1));
        fflush(stdout);
        pid_t half = fork(); // both have the pages that are out; each writes its own
        for (uint64_t i = 0; i < 20000; i++)
            mem[i * 512 + 100] = half == 0 ? i : i + 1;
        for (uint64_t i = 0; i < 20000; i++)
            if (mem[i * 512 + 100] != (half == 0 ? i : i + 1) || !swap_page_ok(mem + i * 512, i))
                _exit(2);
        if (half == 0)
            _exit(0);
        int s = -1;
        waitpid(half, &s, 0);
        munmap(mem, pages * 2048); // slots of pages that are never read again
        _exit(half > 0 && s == 0 ? 0 : 3);
    }
    long long worst = 0;
    long least = swap_kb("SwapFree: ");
    for (status = -1; waitpid(pid, &status, WNOHANG) == 0; usleep(100000))
    {
        struct timespec a, b;
        char c = 'x';
        clock_gettime(CLOCK_MONOTONIC, &a);
        if (write(in[1], &c, 1) != 1 || read(back[0], &c, 1) != 1 || c != 'x')
            worst = 1 << 30;
        clock_gettime(CLOCK_MONOTONIC, &b);
        long long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
        worst = ms > worst ? ms : worst;
        long k = swap_kb("SwapFree: ");
        least = k < least ? k : least;
    }
    printf("test: swap: %ld MiB were out at the most; another program answered within %lld ms\n", (swap_kb("SwapTotal: ") - least) / 1024, worst);
    check(exited_with(status, 0), "with swap it finishes with the right contents, after a fork too");
    check(worst < 2000, "other programs answer meanwhile");

    int go;
    pid = swap_presser(400, &go);
    uint64_t *mem = swap_fill(100 * 256); // out, then back at swapoff
    swap_press(pid, go);
    long before = swap_kb("SwapTotal: ") - swap_kb("SwapFree: ");
    status = run_capture(off, out, sizeof(out));
    printf("test: swap: %ld MiB came back at swapoff\n", before / 1024);
    check(before > 10 * 1024 && exited_with(status, 0) && swap_kb("SwapTotal: ") == 0 && swap_all_ok(mem, 100 * 256), "swapoff brings everything back");
    munmap(mem, 100 * 4096 * 256);

    // locked memory stays, whatever another program needs
    check(exited_with(run_capture(on, out, sizeof(out)), 0), "swapon again");
    pid = swap_presser(400, &go);
    mem = swap_fill(100 * 256);
    bool locked = mlock(mem, 100 << 20) == 0;
    swap_press(pid, go);
    before = swap_kb("SwapTotal: ") - swap_kb("SwapFree: ");
    printf("test: swap: %ld MiB were out beside 100 MiB of locked memory\n", before / 1024);
    check(locked && before < 40 * 1024 && munlock(mem, 100 << 20) == 0, "mlock keeps memory out of swap");
    munmap(mem, 100 << 20);
    run_capture(off, out, sizeof(out));

    // a file, and memory alone
    char *make[] = { "/bin/swapon", "-c", "/var/swaptest", "200", NULL }, *onfile[] = { "/bin/swapon", "/var/swaptest", NULL }, *onram[] = { "/bin/swapon", "ram", NULL };
    unlink("/var/swaptest"), unlink("/var/hole");
    int fd = open("/var/hole", O_RDWR | O_CREAT, 0600);
    char *onhole[] = { "/bin/swapon", "/var/hole", NULL };
    check(fd >= 0 && ftruncate(fd, 1 << 20) == 0 && !exited_with(run_capture(onhole, out, sizeof(out)), 0), "a file with holes is no swap file");
    close(fd), unlink("/var/hole");
    check(exited_with(run_capture(make, out, sizeof(out)), 0) && exited_with(run_capture(onfile, out, sizeof(out)), 0) && swap_kb("SwapTotal: ") > 190 * 1024, "swapon with a file");
    fd = open("/var/swaptest", O_RDWR);
    check(fd >= 0 && write(fd, "x", 1) < 0 && errno == ETXTBSY && ftruncate(fd, 0) < 0 && errno == ETXTBSY
          && mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED, "nobody writes to it meanwhile");
    unlink("/var/swaptest"); // it lives on until swapoff
    pid = fork();
    if (pid == 0)
    {
        mem = swap_fill(500 * 256);
        _exit(mem == MAP_FAILED || !swap_all_ok(mem, 500 * 256) || swap_kb("Zswapped: ") <= 0);
    }
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "500 MiB with a swap file: the right contents");
    check(exited_with(run_capture(off, out, sizeof(out)), 0) && write(fd, "x", 1) == 1, "swapoff gives the file back");
    close(fd);

    check(exited_with(run_capture(onram, out, sizeof(out)), 0), "swapon ram");
    pid = fork();
    if (pid == 0)
    {
        uint64_t n = 550 * 256;
        mem = mmap(NULL, n * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (uint64_t i = 0; i < n * 512; i += 8) // text, more or less
            mem[i] = i / 64 % 1000, mem[i + 1] = i;
        printf("test: swap: %ld MiB compressed take %ld\n", swap_kb("Zswapped: ") / 1024, swap_kb("Zswap: ") / 1024);
        fflush(stdout);
        for (uint64_t i = 0; i < n * 512; i += 8)
            if (mem[i] != i / 64 % 1000 || mem[i + 1] != i)
                _exit(1);
        _exit(0);
    }
    waitpid(pid, &status, 0);
    check(exited_with(status, 0) && exited_with(run_capture(off, out, sizeof(out)), 0), "550 MiB in 512, compressed in memory alone");
    close(in[1]);
    waitpid(echo, NULL, 0);
    close(in[0]), close(back[0]), close(back[1]);
}

// M58a, M60b: folders for other machines. The clients here say only a few words of each protocol; Linux's own were tried by hand
static uint8_t say_buf[4096];
static int say_n; // the message under construction

static void say(uint32_t v, bool big) { v = big ? htonl(v) : v; memcpy(say_buf + say_n, &v, 4); say_n += 4; }
static void say_text(const char *t, size_t n) { say((uint32_t)n, true); memset(say_buf + say_n, 0, n + 4); memcpy(say_buf + say_n, t, n); say_n += (int)((n + 3) & ~3ul); }

static bool hear(int s, size_t n) // n bytes into say_buf
{
    struct pollfd p = { .fd = s, .events = POLLIN };
    for (size_t at = 0; at < n;)
    {
        ssize_t r = n <= sizeof(say_buf) && poll(&p, 1, 10000) == 1 ? read(s, say_buf + at, n - at) : -1;
        if (r <= 0)
            return false;
        at += (size_t)r;
    }
    return true;
}

static int tcp_here(int port)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    for (int i = 0; i < 50; i++, usleep(100000))
    {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(s, (struct sockaddr *)&a, sizeof(a)) == 0)
            return s;
        close(s);
    }
    return -1;
}

static void rpc(int program, int procedure)
{
    say_n = 4;
    uint32_t head[] = { 7, 0, 2, (uint32_t)program, 3, (uint32_t)procedure, 0, 0, 0, 0 };
    for (int i = 0; i < 10; i++)
        say(head[i], true);
}

// the answer's words from its status on; NULL: none, or not from a server that understood
static const uint8_t *rpc_done(int s)
{
    uint32_t mark = htonl(0x80000000u | (uint32_t)(say_n - 4)), n;
    memcpy(say_buf, &mark, 4);
    if (write(s, say_buf, (size_t)say_n) != say_n || !hear(s, 4))
        return NULL;
    memcpy(&n, say_buf, 4);
    n = ntohl(n) & 0x7FFFFFFF;
    return n >= 28 && hear(s, n) && memcmp(say_buf + 20, "\0\0\0", 4) == 0 ? say_buf + 24 : NULL;
}

static uint32_t word(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return ntohl(v); }

static bool nfs_lookup(int s, char fh[20], const char *name) // fh becomes name's
{
    rpc(100003, 3), say_text(fh, 20), say_text(name, strlen(name));
    const uint8_t *a = rpc_done(s);
    if (a == NULL || word(a) != 0 || word(a + 4) != 20)
        return false;
    memcpy(fh, a + 8, 20);
    return true;
}

static uint32_t nfs_read(int s, const char fh[20], const char **data)
{
    rpc(100003, 6), say_text(fh, 20), say(0, true), say(0, true), say(100, true);
    const uint8_t *a = rpc_done(s);
    if (a == NULL || word(a) != 0)
        return a == NULL ? 999 : word(a);
    *data = (const char *)a + 8 + (word(a + 4) != 0 ? 84 : 0) + 12;
    return 0;
}

static void test_shares(void)
{
    char out[512], root[20], fh[20];
    const char *data = "";
    int status, pair[2];
    sh("mkdir /tmp/sh /tmp/sh/d; echo shared > /tmp/sh/d/file; echo hidden > /tmp/sh/secret; chmod 600 /tmp/sh/secret; ln -s /etc/passwd /tmp/sh/out");
    write_file("/tmp/exports", "/tmp/sh 127.0.0.0/8 user ro\n");
    write_file("/tmp/shares", "Films /tmp/sh user ro\n");
    pid_t nfs = fork();
    if (nfs == 0)
        execl("/bin/nfsd", "nfsd", "/tmp/exports", (char *)NULL), _exit(127);
    int s = tcp_here(2049);
    rpc(100005, 1), say_text("/etc", 4);
    const uint8_t *a = rpc_done(s);
    check(a != NULL && word(a) != 0, "NFS: a folder that isn't in /etc/exports can't be mounted");
    rpc(100005, 1), say_text("/tmp/sh", 7);
    a = rpc_done(s);
    bool ok = a != NULL && word(a) == 0 && word(a + 4) == 20;
    if (ok)
        memcpy(root, a + 8, 20);
    memcpy(fh, root, 20);
    check(ok && nfs_lookup(s, fh, "d") && nfs_lookup(s, fh, "file") && nfs_read(s, fh, &data) == 0 && memcmp(data, "shared\n", 7) == 0, "NFS: mount, two names, and the file's text");
    memcpy(fh, root, 20);
    check(ok && nfs_lookup(s, fh, "secret") && nfs_read(s, fh, &data) == 13, "NFS: a file that isn't for the folder's user isn't read");
    memcpy(fh, root, 20);
    bool up = nfs_lookup(s, fh, "..") && memcmp(fh, root, 20) != 0;
    memcpy(fh, root, 20);
    check(ok && !up && !nfs_lookup(s, fh, "../etc") && !nfs_lookup(s, fh, "d/file"), "NFS: names don't lead out of the folder");
    memcpy(fh, root, 20);
    rpc(100003, 12), say_text(fh, 20), say_text("d", 1);
    a = rpc_done(s);
    check(a != NULL && word(a) == 30, "NFS: \"ro\" is read-only");
    fh[3] ^= 1;
    check(nfs_read(s, fh, &data) != 0, "NFS: a made-up handle is refused");
    close(s);
    kill(nfs, SIGTERM);
    waitpid(nfs, &status, 0);

    char *password[] = { "/bin/smbd", "-p", "user", NULL };
    capture_input = "password\n";
    status = run_capture(password, out, sizeof(out));
    capture_input = NULL;
    struct stat st = { 0 };
    read_file("/etc/smbpasswd", out, sizeof(out));
    check(exited_with(status, 0) && stat("/etc/smbpasswd", &st) == 0 && (st.st_mode & 0777) == 0600 && strcmp(out, "user:8846f7eaee8fb117ad06bdd830b7586c\n") == 0,
          "smbd -p keeps the password's NT hash, for root only");
    pid_t smb = fork();
    if (smb == 0)
        execl("/bin/smbd", "smbd", "/tmp/shares", (char *)NULL), _exit(127);
    static const uint8_t negotiate[] = { 0, 0, 0, 104, 0xFE, 'S', 'M', 'B', 64, 0 };
    s = tcp_here(445);
    memset(say_buf, 0, sizeof(say_buf));
    memcpy(say_buf, negotiate, sizeof(negotiate));
    memcpy(say_buf + 4 + 64, (uint16_t[]){ 36, 2, 1 }, 6);
    memcpy(say_buf + 4 + 100, (uint16_t[]){ 0x0202, 0x0210 }, 4);
    write(s, say_buf, 108);
    ok = hear(s, 4) && hear(s, say_buf[2] * 256u + say_buf[3]) && memcmp(say_buf + 8, "\0\0\0", 4) == 0;
    check(ok && say_buf[64 + 2] == 3 && say_buf[64 + 4] == 0x10 && say_buf[64 + 5] == 2, "SMB: 2.1 is agreed on, and that everything is signed");
    memset(say_buf, 0, sizeof(say_buf));
    memcpy(say_buf, negotiate, sizeof(negotiate));
    say_buf[4 + 12] = 3; // a folder, without having logged in
    write(s, say_buf, 108);
    ok = hear(s, 4) && hear(s, say_buf[2] * 256u + say_buf[3]);
    check(ok && memcmp(say_buf + 8, "\x22\0\0\xC0", 4) == 0 && read(s, out, 1) == 0, "SMB: nothing without a login");
    close(s);
    kill(smb, SIGTERM);
    waitpid(smb, &status, 0);

    // 9P: what Docker's Linux gets a shared folder through (dockervm). Each message: length, kind, tag, the rest
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    pid_t nine = fork();
    if (nine == 0)
    {
        dup2(pair[1], 0);
        close(pair[0]), close(pair[1]);
        execl("/bin/dockervm", "dockervm", "--share", "/tmp/sh", (char *)NULL), _exit(127);
    }
    close(pair[1]);
    static const struct { uint8_t n; const char *m; uint8_t answer; const char *what; } talk[] = {
        { 21, "\25\0\0\0\x64\xFF\xFF\0\x20\0\0\x08\0009P2000.L", 101, "version" },
        { 23, "\27\0\0\0\x68\1\0\1\0\0\0\xFF\xFF\xFF\xFF\0\0\0\0\0\0\0\0", 105, "attach" },
        { 26, "\32\0\0\0\x6E\1\0\1\0\0\0\2\0\0\0\2\0\1\0d\4\0file", 111, "walk to a file" },
        { 15, "\17\0\0\0\x0C\1\0\2\0\0\0\0\0\0\0", 13, "open it" },
        { 23, "\27\0\0\0\x74\1\0\2\0\0\0\0\0\0\0\0\0\0\0\x64\0\0\0", 117, "read it" },
        { 27, "\33\0\0\0\x6E\1\0\1\0\0\0\3\0\0\0\1\0\x08\0../etc//", 7, "a name with slashes is refused" } };
    for (size_t i = 0; i < sizeof(talk) / sizeof(talk[0]); i++)
    {
        write(pair[0], talk[i].m, talk[i].n);
        uint32_t n = 0;
        ok = hear(pair[0], 4) && (memcpy(&n, say_buf, 4), n > 4) && hear(pair[0], n - 4) && say_buf[0] == talk[i].answer && (i != 4 || memcmp(say_buf + 7, "shared\n", 7) == 0);
        snprintf(out, sizeof(out), "9P: %s", talk[i].what);
        check(ok, out);
        if (!ok)
            printf("test: shares: answer %d, %u bytes\n", say_buf[0], n);
    }
    close(pair[0]);
    waitpid(nine, &status, 0);
    sh("rm -rf /tmp/sh /tmp/exports /tmp/shares /etc/smbpasswd");
}

// M58b: two stores of one cluster on this machine, joined by a pipe instead of SSH (three real machines: test_cluster)
static pid_t store_run(int k, const char *what, const char *name) // name NULL: the service, which goes on
{
    char config[64], self[8], log[64];
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    snprintf(config, sizeof(config), "/tmp/vs/%d.conf", k), snprintf(self, sizeof(self), "n%d", k), snprintf(log, sizeof(log), "/tmp/vs/%d.log", k);
    setenv("VSTORE_CONFIG", config, 1), setenv("VSTORE_NAME", self, 1);
    setenv("VSTORE_LINK", "VSTORE_CONFIG=/tmp/vs/${1#n}.conf exec /bin/vstore relay", 1);
    int fd = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644);
    dup2(fd, 1), dup2(fd, 2);
    execl("/bin/vstore", "vstore", what, name, (char *)NULL);
    _exit(127);
}

static bool store_did(int k, const char *what, const char *name)
{
    int status = -1;
    waitpid(store_run(k, what, name), &status, 0);
    return exited_with(status, 0);
}

static void test_store(void)
{
    char text[256];
    int before = failures;
    mkdir("/tmp/vs", 0755);
    for (int k = 1; k <= 2; k++)
    {
        char path[64];
        snprintf(path, sizeof(path), "/tmp/vs/%d.conf", k);
        snprintf(text, sizeof(text), "mount=/tmp/vs/m%d\ndata=/tmp/vs/d%d\nsocket=/tmp/vs/s%d/sock\nbeat=100\ngrace=3\n", k, k, k);
        write_file(path, text);
    }
    check(store_did(1, "init", NULL) && !store_did(1, "init", NULL), "vstore init, once");
    pid_t a = store_run(1, "daemon", NULL), b = store_run(2, "daemon", NULL);
    check(sh("i=0; until grep -q ' /tmp/vs/m1 ' /proc/mounts || [ $i = 50 ]; do sleep 0.2; i=$((i + 1)); done; grep ' /tmp/vs/m1 ' /proc/mounts && echo one > /tmp/vs/m1/f") == 0, "one machine alone takes files");
    check(store_did(1, "add", "n2"), "vstore add");
    check(sh("i=0; until grep -q ' /tmp/vs/m2 ' /proc/mounts || [ $i = 50 ]; do sleep 0.2; i=$((i + 1)); done; sleep 0.2; grep -q one /tmp/vs/m2/f") == 0, "the second machine has the file");
    check(sh("cd /tmp/vs; cat /bin/test > big; cp big m1/big; echo two >> m2/f; mkdir m2/d; ln m2/f m2/d/g; sleep 0.2; cmp big m2/big && cmp m1/f m2/d/g && grep -q two m1/d/g && mv m1/d m1/e && sleep 0.2 && rm m2/e/g") == 0,
          "each sees what the other writes");
    kill(b, SIGKILL);
    waitpid(b, NULL, 0);
    sh("umount /tmp/vs/m2");
    check(sh("cd /tmp/vs; cmp big m1/big && grep -q two m1/f") == 0, "alone again: files can be read");
    b = store_run(2, "daemon", NULL);
    check(sh("i=0; until echo three > /tmp/vs/m1/h || [ $i = 5 ]; do sleep 0.2; i=$((i + 1)); done 2> /dev/null; i=0; until grep -q three /tmp/vs/m2/h 2> /dev/null || [ $i = 50 ]; do sleep 0.2; i=$((i + 1)); done; grep -q three /tmp/vs/m2/h") == 0,
          "the second comes back: files can be written");
    for (int k = 1; k <= 2 && failures != before; k++)
    {
        static char log[4096];
        store_did(k, "status", NULL);
        snprintf(text, sizeof(text), "/tmp/vs/%d.log", k);
        read_file(text, log, sizeof(log));
        printf("test: store %d:\n%s", k, log);
    }
    sh("umount /tmp/vs/m1; umount /tmp/vs/m2");
    kill(a, SIGKILL), kill(b, SIGKILL);
    waitpid(a, NULL, 0), waitpid(b, NULL, 0);
    sh("rm -rf /tmp/vs");
}

// M57a: tools/cluster-test.sh starts five of these machines on one network, "cluster=N" on the command line. 1 gives out work, 2 to 4
// joined it and it them; 5 did not let it in. The lines machines join with go over plain TCP here, instead of by hand, and after
// them commands: 1 sends a line, the other machine runs it and answers with its status
static int there(int peer, const char *command)
{
    uint8_t status = 255;
    struct pollfd p = { .fd = peer, .events = POLLIN };
    dprintf(peer, "%s\n", command);
    return poll(&p, 1, 90000) == 1 && read(peer, &status, 1) == 1 ? status : 255;
}

// M58b: the machines 1, 3 and 4 keep files together. 3 is switched off later (test_cluster)
#define STORE_UP "{ echo grace=15 > /etc/vstore; mkdir -p /var/lib/vstore; vstore daemon > /var/log/vstore.log 2>&1 < /dev/null & }"
static bool store_begin(int *peers, char lines[5][1300])
{
    static char line[1400];
    snprintf(line, sizeof(line), "vcluster join %s", lines[3]);
    bool ok = there(peers[2], line) == 0;
    snprintf(line, sizeof(line), "vcluster join %s", lines[2]);
    ok = ok && there(peers[3], line) == 0;
    check(ok && sh("vstore init") == 0 && sh(STORE_UP) == 0 && there(peers[2], STORE_UP) == 0 && there(peers[3], STORE_UP) == 0,
          "vstore init, and the service on three machines that know each other");
    check(sh("i=0; until grep -q ' /cluster ' /proc/mounts || [ $i = 100 ]; do sleep 0.2; i=$((i + 1)); done; grep ' /cluster ' /proc/mounts && echo first > /cluster/first") == 0, "the store is mounted, and takes files");
    check(sh("vstore add node3 && vstore add node4") == 0, "vstore add: two more machines");
    check(there(peers[2], "i=0; until grep -q first /cluster/first 2> /dev/null || [ $i = 100 ]; do sleep 0.2; i=$((i + 1)); done; grep first /cluster/first") == 0,
          "a file from before is there, too");
    check(sh("cp -r /etc /cluster/ && cat /bin/test /bin/test > /cluster/big && mkdir /cluster/d && ln -s ../first /cluster/d/l && mv /cluster/d /cluster/e") == 0
          && there(peers[3], "sleep 0.2; cat /bin/test /bin/test > /tmp/big; cmp /tmp/big /cluster/big && cmp /etc/services /cluster/etc/services && grep first /cluster/e/l && echo four >> /cluster/first") == 0
          && sh("sleep 0.2; grep four /cluster/first") == 0, "one machine writes, another reads, and the other way round");
    return ok;
}

static void store_end(int *peers)
{
    check(sh("echo later > /cluster/later") == 0 && there(peers[3], "sleep 0.2; grep later /cluster/later") == 0, "one of the three is gone: the others go on");
    check(there(peers[3], "cmp /tmp/big /cluster/big") == 0 && sh("cat /bin/test /bin/test > /tmp/big; cmp /tmp/big /cluster/big") == 0, "nothing is lost with it");
    bool whole = false;
    for (int i = 0; i < 60 && !whole; i++)
        sleep(1), whole = sh("vstore status | grep '^0 pieces'") == 0 || there(peers[3], "vstore status | grep '^0 pieces'") == 0;
    check(whole, "after a while every piece is on two machines again");
    char out[2048];
    char *status[] = { "/bin/vstore", "status", NULL };
    run_capture(status, out, sizeof(out));
    printf("%s", out);
}

static void test_cluster(void)
{
    static char out[8192], line[1300], theirs[1300], cmdline[512], lines[5][1300];
    read_file("/proc/cmdline", cmdline, sizeof(cmdline));
    const char *at = strstr(cmdline, "cluster=");
    if (at == NULL)
        return;
    int me = atoi(at + 8), nodes = 5;
    snprintf(line, sizeof(line), "en1 10.7.0.%d/24 10.7.0.1", me);
    check(write_file("/proc/net/config", line) == 0 && fw_rule("allow tcp/7000") == 0 && fw_rule("allow tcp/22") == 0, "cluster: an address, and the ports open");
    snprintf(line, sizeof(line), "vcluster init node%d 10.7.0.%d 2>/tmp/init.err > /tmp/invite; echo node%d > /tmp/node; chmod 644 /tmp/node", me, me, me);
    bool made = sh(line) == 0 && read_file("/tmp/invite", line, sizeof(line)) > 100;
    check(made, "vcluster init makes this machine a node");
    if (!made)
    {
        read_file("/tmp/init.err", out, sizeof(out));
        printf("test: cluster: %s\n", out);
        return;
    }
    pid_t ssh = fork();
    if (ssh == 0)
    {
        execl("/usr/libexec/ssh-server", "ssh-server", (char *)NULL);
        _exit(127);
    }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(7000), .sin_addr.s_addr = htonl(0x0A070001) };
    int peers[5] = { 0 }, by_name[5] = { 0 }, one = 1;
    char *join[] = { "/bin/vcluster", "join", theirs, NULL };
    if (me != 1)
    {
        int s = -1;
        for (int i = 0; i < 300 && (s < 0 || connect(s, (struct sockaddr *)&a, sizeof(a)) < 0); i++)
            close(s), usleep(500000), s = socket(AF_INET, SOCK_STREAM, 0);
        write(s, line, strlen(line));
        ssize_t n = read(s, theirs, sizeof(theirs) - 1);
        theirs[n > 0 ? n : 0] = '\0';
        check(me == 5 || exited_with(run_capture(join, out, sizeof(out)), 0), "vcluster join lets the first machine in");
        write(s, "!", 1);
        FILE *from = fdopen(s, "r"); // until it has no more work
        while (fgets(out, sizeof(out), from) != NULL)
            write(s, &(uint8_t){ (uint8_t)(sh(out) != 0) }, 1);
        fclose(from);
        kill(ssh, SIGTERM);
        waitpid(ssh, NULL, 0);
        return;
    }
    int l = socket(AF_INET, SOCK_STREAM, 0), joined = 0;
    a.sin_addr.s_addr = 0;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    bind(l, (struct sockaddr *)&a, sizeof(a)), listen(l, 8);
    for (int i = 1; i < nodes; i++)
    {
        struct pollfd p = { .fd = l, .events = POLLIN };
        if (poll(&p, 1, 200000) <= 0)
            break;
        peers[i] = accept4(l, NULL, NULL, SOCK_CLOEXEC);
        ssize_t n = read(peers[i], theirs, sizeof(theirs) - 1);
        theirs[n > 0 ? n : 0] = '\0';
        int who = strncmp(theirs, "vcluster1 node", 14) == 0 ? theirs[14] - '0' : 0;
        write(peers[i], line, strlen(line));
        joined += exited_with(run_capture(join, out, sizeof(out)), 0) && read(peers[i], out, 1) == 1;
        if (who >= 2 && who <= 5)
            snprintf(lines[who - 1], sizeof(lines[0]), "%.*s", (int)strcspn(theirs, "\n"), theirs), by_name[who - 1] = peers[i];
    }
    check(joined == 4, "vcluster join adds the other machines");
    int status = sh("vcluster nodes > /tmp/nodes");
    read_file("/tmp/nodes", out, sizeof(out));
    int up = 0;
    for (const char *p = out; (p = strstr(p, "x86_64")) != NULL; p++)
        up++;
    check(exited_with(status, 0) && up == 4 && strstr(out, "node5            10.7.0.5             does not answer") != NULL,
          "vcluster nodes: four with their processors and memory; the one that did not let this machine in refuses it");
    printf("%s", out);
    mkdir("/tmp/cl", 0755);
    status = sh("cd /tmp/cl; i=0; v=; while [ $i -lt 100 ]; do i=$((i + 1)); echo $i > in$i; v=\"$v $i\"; done;"
                "vcluster run -i 'in{}' -o 'o{}' dash -c 'read n < /tmp/node; read x < in{}; sleep 1; echo $((x * x)) $n > o{}' -- $v > said 2>&1");
    int right = 0, by[6] = { 0 };
    for (int i = 1; i <= 100; i++)
    {
        int square = 0, node = 0;
        snprintf(line, sizeof(line), "/tmp/cl/o%d", i);
        read_file(line, out, sizeof(out));
        right += sscanf(out, "%d node%d", &square, &node) == 2 && square == i * i && node >= 1 && node <= 5;
        by[node >= 1 && node <= 5 ? node : 0]++;
    }
    check(exited_with(status, 0) && right == 100 && by[1] > 9 && by[2] > 9 && by[3] > 9 && by[4] > 9 && by[5] == 0, "vcluster run: 100 jobs, spread over four machines, each with its result");
    printf("test: cluster: %d right; %d %d %d %d jobs on the nodes\n", right, by[1], by[2], by[3], by[4]);
    if (right != 100)
        read_file("/tmp/cl/said", out, sizeof(out)), printf("%s", out);
    store_begin(by_name, lines);
    printf("test: cluster: pull node3\n"); // cluster-test.sh ends that machine a moment later
    status = sh("cd /tmp/cl; vcluster run -o 'p{}' dash -c 'sleep 4; echo {} > p{}' -- 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 > said 2>&1");
    read_file("/tmp/cl/said", out, sizeof(out));
    right = 0;
    for (int i = 1; i <= 20; i++)
    {
        snprintf(line, sizeof(line), "/tmp/cl/p%d", i);
        read_file(line, theirs, sizeof(theirs));
        right += atoi(theirs) == i;
    }
    check(exited_with(status, 0) && right == 20 && strstr(out, "node3 went away") != NULL, "a machine that disappears in the middle: its jobs are done by the others");
    printf("test: cluster: %d right; %s", right, out);
    store_end(by_name);
    check(sh("vcluster remove node2 && ! grep -q node2 /var/lib/vcluster/nodes /var/lib/vcluster/agent/.ssh/authorized_keys") == 0,
          "vcluster remove: neither gives nor takes work any more");
    for (int i = 1; i < nodes; i++)
        close(peers[i]);
    close(l);
    kill(ssh, SIGTERM);
    waitpid(ssh, NULL, 0);
    sh("rm -rf /tmp/cl /tmp/nodes /tmp/node /tmp/invite /tmp/init.err /var/lib/vcluster");
}

// M51b: the server of make test-net-load (tools/net-load.py is the other end, over a tap). A connection starts with 8 bytes:
// G and a number of MiB to send it, P to take what comes and answer how much it was, H to echo each byte until it closes, Q to end
static void test_net_load(void)
{
    static struct load { char op; bool out; uint64_t left; } conn[65536];
    static char buf[256 * 1024], cmdline[512];
    read_file("/proc/cmdline", cmdline, sizeof(cmdline));
    if (strstr(cmdline, "netload") == NULL)
        return;
    struct rlimit lim = { 20000, 20000 };
    check(setrlimit(RLIMIT_NOFILE, &lim) == 0, "20000 descriptors for one process");
    check(write_file("/proc/net/config", "en1 10.9.0.2/24 10.9.0.1") == 0 && fw_rule("allow tcp/7000") == 0, "a fixed address, and port 7000 open");
    int l = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), ep = epoll_create1(0), failed = 0, most = 0, open_now = 0;
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(7000) };
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = l }, evs[256];
    check(bind(l, (struct sockaddr *)&any, sizeof(any)) == 0 && listen(l, 1024) == 0 && epoll_ctl(ep, EPOLL_CTL_ADD, l, &ev) == 0, "a server on port 7000");
    int prof = open("/proc/profile", O_WRONLY); // starts over
    write(prof, "0", 1), close(prof);
    printf("test: netload: ready\n");
    for (bool done = false; !done;)
    {
        int n = epoll_wait(ep, evs, 256, 120000);
        if (n <= 0)
            break; // the other end is gone
        for (int i = 0; i < n; i++)
        {
            int fd = evs[i].data.fd;
            if (fd == l)
            {
                while ((fd = accept4(l, NULL, NULL, SOCK_NONBLOCK)) >= 0)
                {
                    conn[fd] = (struct load){ 0 };
                    ev = (struct epoll_event){ .events = EPOLLIN, .data.fd = fd };
                    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
                    most = ++open_now > most ? open_now : most;
                }
                if (errno != EAGAIN && failed++ < 5)
                    printf("test: netload: accept: %s\n", strerror(errno));
                continue;
            }
            struct load *c = &conn[fd];
            ssize_t r = 1;
            if (c->op == 0)
            {
                char head[9] = "";
                r = read(fd, head, 8); // shortcut: 8 bytes sent at once come at once
                c->op = head[0];
                c->left = strtoull(head + 1, NULL, 10) << 20;
                done |= c->op == 'Q';
                if (c->op == 'G')
                {
                    ev = (struct epoll_event){ .events = EPOLLOUT, .data.fd = fd };
                    epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
                }
            }
            else if (c->op == 'G')
            {
                r = c->left == 0 ? 0 : write(fd, buf, c->left < sizeof(buf) ? c->left : sizeof(buf));
                c->left -= r > 0 ? (uint64_t)r : 0;
            }
            else
            {
                r = read(fd, buf, sizeof(buf));
                c->left += r > 0 ? (uint64_t)r : 0;
                if (r > 0 && c->op == 'H')
                    r = write(fd, buf, (size_t)r);
                if (r == 0 && c->op == 'P')
                    write(fd, buf, (size_t)snprintf(buf, sizeof(buf), "%llu\n", (unsigned long long)c->left));
            }
            if (r == 0 || (r < 0 && errno != EAGAIN))
                epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL), close(fd), open_now--;
        }
    }
    printf("test: netload: %d connections at the most, %d accepts failed\n", most, failed);
    if (strstr(cmdline, "netload=profile") != NULL && read_file("/proc/profile", buf, 2500) > 0)
        printf("%s\n", buf);
    check(failed == 0, "no connection was refused");
    for (int fd = 0; fd < 20000; fd++)
        if (conn[fd].op != 0)
            close(fd);
    close(l), close(ep);
    fw_rule("remove tcp/7000");
}

// M54b: extended attributes; make test has Linux's e2fsck look at what this leaves on both disks
static void test_xattr(void)
{
    static char big[5000], v[5000];
    const char *f = "/root/xattr-test", *link = "/root/xattr-link";
    struct statvfs before, after;
    unlink(f), unlink(link);
    sync();
    statvfs("/root", &before);
    check(write_file(f, "x") == 0 && symlink(f, link) == 0 && chmod(f, 0644) == 0 && chmod("/root", 0755) == 0, "files for the attributes");
    bool ok = getxattr(f, "user.a", v, sizeof(v)) < 0 && errno == ENODATA && listxattr(f, v, sizeof(v)) == 0;
    ok &= setxattr(f, "user.origin", "https://example.org/", 20, 0) == 0 && setxattr(f, "user.b", "", 0, XATTR_CREATE) == 0;
    ok &= setxattr(f, "user.b", "1", 1, XATTR_CREATE) < 0 && errno == EEXIST && setxattr(f, "user.c", "1", 1, XATTR_REPLACE) < 0 && errno == ENODATA;
    ok &= getxattr(link, "user.origin", v, sizeof(v)) == 20 && memcmp(v, "https://example.org/", 20) == 0 && getxattr(f, "user.b", v, sizeof(v)) == 0;
    ok &= getxattr(f, "user.origin", NULL, 0) == 20 && getxattr(f, "user.origin", v, 19) < 0 && errno == ERANGE;
    check(ok, "extended attributes: set, get, create and replace");
    ok = listxattr(f, v, sizeof(v)) == 19 && memmem(v, 19, "user.origin", 12) != NULL && memmem(v, 19, "user.b", 7) != NULL && listxattr(f, v, 18) < 0 && errno == ERANGE;
    memset(big, 'q', sizeof(big));
    ok &= setxattr(f, "user.big", big, 3000, 0) == 0 && setxattr(f, "user.big", big, 5000, 0) < 0 && errno == ENOSPC;
    ok &= getxattr(f, "user.big", v, sizeof(v)) == 3000 && memcmp(v, big, 3000) == 0;
    ok &= removexattr(f, "user.b") == 0 && removexattr(f, "user.b") < 0 && errno == ENODATA && setxattr(f, "nonsense", "", 0, 0) < 0 && errno == EOPNOTSUPP;
    int fd = open(f, O_RDONLY);
    ok &= fsetxattr(fd, "user.fd", "7", 1, 0) == 0 && fgetxattr(fd, "user.fd", v, sizeof(v)) == 1 && v[0] == '7' && setxattr("/root", "user.dir", "d", 1, 0) == 0;
    ok &= removexattr("/root", "user.dir") == 0 && setxattr("/tmp", "user.x", "", 0, 0) < 0 && errno == EOPNOTSUPP && lsetxattr(link, "user.x", "", 0, 0) < 0 && errno == EPERM;
    close(fd);
    check(ok, "extended attributes: list, large values, remove, by descriptor");
    ok = setxattr(f, "trusted.t", "r", 1, 0) == 0;
    pid_t pid = fork();
    if (pid == 0)
    {
        bool mine = setuid(1000) == 0 && getxattr(f, "user.fd", v, sizeof(v)) == 1 && setxattr(f, "user.fd", "8", 1, 0) < 0 && errno == EACCES;
        mine &= setxattr(f, "trusted.t", "8", 1, 0) < 0 && errno == EPERM && getxattr(f, "trusted.t", v, sizeof(v)) < 0 && errno == ENODATA;
        _exit(mine ? 0 : 1);
    }
    int st = -1;
    waitpid(pid, &st, 0);
    check(ok && exited_with(st, 0), "extended attributes follow the file's permissions");
    check(rename(f, "/root/xattr-moved") == 0 && getxattr("/root/xattr-moved", "user.big", v, sizeof(v)) == 3000 && unlink("/root/xattr-moved") == 0 && unlink(link) == 0, "and move with it");
    for (int i = 0; i < 100; i++)
        write_file(f, ""), setxattr(f, "user.a", big, 1000, 0), unlink(f);
    sync();
    ok = statvfs("/root", &after) == 0;
    check(ok && after.f_bfree > 0 && before.f_bfree < after.f_bfree + 50, "removing the file frees them"); // logs may have grown meanwhile
    write_file("/root/from-velos-xattr", "x");
    setxattr("/root/from-velos-xattr", "user.zone", "written by VEL OS", 17, 0);
    setxattr("/root/from-velos-xattr", "user.a", "1", 1, 0);
}

// M56: this program is the machine at the other end of /dev/tap, 10.77.N.2; a packet of 14 + 20 + 20 bytes at most
static uint32_t sum16(const uint8_t *p, size_t n, uint32_t s)
{
    for (size_t i = 0; i + 1 < n; i += 2)
        s += (uint32_t)(p[i] << 8 | p[i + 1]);
    while (s >> 16)
        s = (s & 0xFFFF) + (s >> 16);
    return s;
}

static size_t tap_packet(uint8_t *f, int net, const uint8_t dst[4], int proto, int port, int id)
{
    size_t h = proto == 6 ? 20 : 8;
    memset(f, 0, 54);
    memcpy(f, (uint8_t[]){ 0x52, 0x56, 0x4C, 0, 0, (uint8_t)net, 2, 0, 0, 0, 0, 9, 8, 0 }, 14);
    uint8_t *ip = f + 14, *t = ip + 20, *c = proto == 6 ? t + 16 : t + 2;
    memcpy(ip, (uint8_t[]){ 0x45, 0, 0, (uint8_t)(20 + h), 0, 0, 0, 0, 9, (uint8_t)proto, 0, 0, 10, 77, (uint8_t)net, 2, dst[0], dst[1], dst[2], dst[3] }, 20);
    if (proto == 6)
        memcpy(t, (uint8_t[]){ (uint8_t)(id >> 8), (uint8_t)id, (uint8_t)(port >> 8), (uint8_t)port, 1, 2, 3, 4, 0, 0, 0, 0, 0x50, 2, 16, 0 }, 16);
    else
        t[0] = 8, t[4] = (uint8_t)(id >> 8), t[5] = (uint8_t)id;
    uint32_t s = ~sum16(ip, 20, 0);
    ip[10] = (uint8_t)(s >> 8), ip[11] = (uint8_t)s;
    s = ~sum16(t, h, proto == 6 ? sum16(ip + 12, 8, 6 + (uint32_t)h) : 0);
    c[0] = (uint8_t)(s >> 8), c[1] = (uint8_t)s;
    return 34 + h;
}

// the next IPv4 packet for 10.77.N.2 within ms, into f; answers ARP meanwhile. 0: none
static ssize_t tap_answer(int fd, int net, uint8_t *f, int ms)
{
    for (struct pollfd p = { fd, POLLIN, 0 }; poll(&p, 1, ms) == 1;)
    {
        ssize_t n = read(fd, f, 1514);
        const uint8_t me[] = { 10, 77, (uint8_t)net, 2 };
        if (n >= 42 && f[12] == 8 && f[13] == 6 && f[21] == 1 && memcmp(f + 38, me, 4) == 0)
        {
            uint8_t a[42];
            memcpy(a, f, 42);
            memcpy(a, f + 6, 6), memcpy(a + 6, (uint8_t[]){ 2, 0, 0, 0, 0, 9 }, 6), a[21] = 2;
            memcpy(a + 22, a + 6, 6), memcpy(a + 28, me, 4), memcpy(a + 32, f + 22, 10);
            write(fd, a, 42);
        }
        else if (n >= 34 && f[12] == 8 && f[13] == 0 && memcmp(f + 30, me, 4) == 0)
            return n;
    }
    return 0;
}

static void test_nat(void)
{
    char status[1024];
    if (read_file("/proc/net/status", status, sizeof(status)) <= 0 || strstr(status, "10.0.2.15") == NULL)
    {
        printf("test: nat: needs QEMU's network\n");
        return;
    }
    static const uint8_t gateway[] = { 10, 0, 2, 2 }, own[] = { 10, 0, 2, 15 };
    uint8_t f[1514];
    int fd = open("/dev/tap", O_RDWR), other = open("/dev/tap", O_RDWR);
    int net = fd < 0 ? -1 : ioctl(fd, SYS_TAP_NET, 0);
    check(fd >= 0 && other >= 0 && net > 0 && ioctl(other, SYS_TAP_NET, 0) != net, "each /dev/tap is a network of its own");
    if (fd < 0 || other < 0)
        return;
    usleep(100000);
    write(fd, f, tap_packet(f, net, (uint8_t[]){ 10, 77, (uint8_t)net, 1 }, 1, 0, 77));
    check(tap_answer(fd, net, f, 3000) > 0 && f[34] == 0 && f[39] == 77, "the machine answers a ping on it");
    write(fd, f, tap_packet(f, net, gateway, 1, 0, 0x1234));
    check(tap_answer(fd, net, f, 3000) > 0 && memcmp(f + 26, gateway, 4) == 0 && f[34] == 0 && f[38] == 0x12 && f[39] == 0x34
          && sum16(f + 14, 20, 0) == 0xFFFF && sum16(f + 34, 8, 0) == 0xFFFF, "NAT: a ping reaches the world and comes back");
    write(fd, f, tap_packet(f, net, gateway, 6, 1, 0x4321)); // nobody listens there: a reset
    check(tap_answer(fd, net, f, 5000) > 0 && f[35] == 1 && f[36] == 0x43 && f[37] == 0x21 && (f[47] & 4) && sum16(f + 14, 20, 0) == 0xFFFF
          && sum16(f + 34, 20, sum16(f + 26, 8, 26)) == 0xFFFF, "NAT: TCP too");
    write(fd, f, tap_packet(f, net, own, 1, 0, 5));
    write(fd, f, tap_packet(f, net, (uint8_t[]){ 10, 77, (uint8_t)ioctl(other, SYS_TAP_NET, 0), 1 }, 1, 0, 6));
    write(fd, f, tap_packet(f, net, (uint8_t[]){ 127, 0, 0, 1 }, 1, 0, 7));
    check(tap_answer(fd, net, f, 500) == 0, "NAT: not to the machine's other addresses");
    pid_t boxed = fork();
    if (boxed == 0)
        _exit(RAW1(SYS_UNSHARE, SYS_CLONE_NEWNET) == 0 && open("/dev/tap", O_RDWR) < 0 && errno == EPERM ? 0 : 1);
    int st = -1;
    waitpid(boxed, &st, 0);
    check(exited_with(st, 0), "a sandbox without a network gets none from /dev/tap");
    int second = ioctl(other, SYS_TAP_NET, 0);
    write(fd, f, tap_packet(f, net, (uint8_t[]){ 10, 77, (uint8_t)second, 2 }, 1, 0, 0x99));
    check(tap_answer(other, second, f, 3000) > 0 && f[28] == net && f[32] == second && f[33] == 2 && f[39] == 0x99, "one user's machines reach each other");
    int deny = open("/proc/net/firewall", O_WRONLY);
    pid_t pid = fork();
    if (pid == 0)
    {
        setuid(4243);
        int mine = open("/dev/tap", O_RDWR), n = ioctl(mine, SYS_TAP_NET, 0);
        usleep(100000);
        write(mine, f, tap_packet(f, n, (uint8_t[]){ 10, 77, (uint8_t)second, 2 }, 1, 0, 0x98)); // another user's
        write(mine, f, tap_packet(f, n, gateway, 1, 0, 8));
        bool open_first = tap_answer(mine, n, f, 3000) > 0;
        write(deny, "deny-out uid 4243", 17);
        write(mine, f, tap_packet(f, n, gateway, 1, 0, 9));
        _exit(open_first && tap_answer(mine, n, f, 500) == 0 ? 0 : 1);
    }
    st = -1;
    waitpid(pid, &st, 0);
    write(deny, "allow-out uid 4243", 18);
    close(deny);
    check(exited_with(st, 0), "NAT: the firewall's outbound rules hold");
    check(tap_answer(other, second, f, 300) == 0, "but not another user's");
    close(fd), close(other);
    int again = -1;
    for (int i = 0; i < 100 && (again < 0 || ioctl(again, SYS_TAP_NET, 0) != net); i++)
    {
        if (again >= 0)
            close(again);
        usleep(20000);
        again = open("/dev/tap", O_RDWR);
    }
    check(again >= 0 && ioctl(again, SYS_TAP_NET, 0) == net, "a closed /dev/tap's network is free again");
    close(again);
}

// M55a: limits, and users taking turns on the cpus
static int counted_by(uid_t uid, int procs, int ms, int *go)
{
    int p[2];
    if (pipe(p) < 0)
        return -1;
    for (int i = 0; i < procs; i++)
        if (fork() == 0)
        {
            setuid(uid);
            unsigned long long n = 0;
            struct timespec a, b;
            while (!__atomic_load_n(go, __ATOMIC_ACQUIRE))
                usleep(1000);
            clock_gettime(CLOCK_MONOTONIC, &a);
            do
            {
                for (volatile int k = 0; k < 20000; k++)
                    ;
                n++;
                clock_gettime(CLOCK_MONOTONIC, &b);
            } while ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < ms);
            write(p[1], &n, sizeof(n));
            _exit(0);
        }
    close(p[1]);
    return p[0];
}

static unsigned long long counted(int fd)
{
    unsigned long long sum = 0, n;
    while (read(fd, &n, sizeof(n)) == sizeof(n))
        sum += n;
    close(fd);
    return sum;
}

static void test_limits(void)
{
    struct rlimit r;
    int status;
    pid_t pid = fork();
    if (pid == 0)
    {
        int bad = 0;
        if (setrlimit(RLIMIT_NOFILE, &(struct rlimit){ 20, 30 }) < 0 || getrlimit(RLIMIT_NOFILE, &r) < 0 || r.rlim_cur != 20 || r.rlim_max != 30)
            bad = 1;
        int last = -1;
        for (int fd; (fd = dup(0)) >= 0;)
            last = fd;
        if (last != 19 || errno != EMFILE || dup2(0, 20) >= 0)
            bad = 2;
        if (setrlimit(RLIMIT_AS, &(struct rlimit){ 1 << 30, 1 << 30 }) < 0 || mmap(NULL, 1100UL << 20, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED
            || errno != ENOMEM || mmap(NULL, 8 << 20, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
            bad = 3;
        if (setrlimit(RLIMIT_NPROC, &(struct rlimit){ 5, 5 }) < 0 || setrlimit(RLIMIT_MEMLOCK, &(struct rlimit){ 1 << 20, 1 << 20 }) < 0 || setuid(4242) < 0)
            bad = 4;
        char *few = mmap(NULL, 2 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mlock(few, 1 << 20) < 0 || mlock(few + (1 << 20), 1) == 0 || errno != ENOMEM || munlock(few + 4096, 8192) < 0 || mlock(few + (1 << 20), 8192) < 0
            || munmap(few, 2 << 20) < 0 || mlock(few, 4096) == 0 || errno != ENOMEM || mlockall(MCL_CURRENT) == 0 || munlockall() < 0)
            bad = 7;
        int made = 0;
        pid_t kids[16];
        for (pid_t k; made < 16 && (k = fork()) >= 0; made++)
        {
            if (k == 0)
                pause();
            kids[made] = k;
        }
        if (made != 4 || errno != EAGAIN)
            bad = 5;
        for (int i = 0; i < made; i++)
            kill(kids[i], SIGKILL), waitpid(kids[i], NULL, 0);
        if (setrlimit(RLIMIT_NPROC, &(struct rlimit){ 5, 6 }) == 0 || errno != EPERM || setrlimit(RLIMIT_NPROC, &(struct rlimit){ 7, 5 }) == 0)
            bad = 6;
        _exit(bad);
    }
    waitpid(pid, &status, 0);
    if (!exited_with(status, 0))
        printf("test: limits: step %d\n", WEXITSTATUS(status));
    check(exited_with(status, 0), "setrlimit: descriptors, processes, address space and locked memory, and only root raises a hard limit");

    int *go = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    check(cpus > 1, "sysconf knows the processors");
    int many = counted_by(4243, (int)cpus * 6, 2000, go), few = counted_by(4244, (int)cpus, 2000, go);
    usleep(300000);
    __atomic_store_n(go, 1, __ATOMIC_RELEASE);
    unsigned long long a = counted(many), b = counted(few);
    while (waitpid(-1, NULL, WNOHANG) > 0)
        ;
    munmap(go, 4096);
    printf("test: limits: a user with %ld busy programs got %llu, one with %ld got %llu\n", cpus * 6, a, cpus, b);
    check(b > a / 3, "two users share the cpus about evenly, however many programs each runs");
}

// M29: a USB Ethernet adapter (tools/test-host.py plugs QEMU's in, on a network of its own) comes, works and goes
static int usb_net_there(int want)
{
    char text[512] = "";
    for (int t = 0; t < 200; t++, usleep(100000))
        if (read_file("/proc/net/status", text, sizeof(text)) >= 0 && (strstr(text, "10.0.5.") != NULL) == want)
            return 1;
    return 0;
}

static void test_usb_net(void)
{
    char out[4096];
    printf("test: plug a network card in\n");
    fflush(stdout);
    int there = usb_net_there(1);
    check(there, "USB Ethernet: an adapter plugged in gets an address over DHCP");
    if (!there)
        return;
    int good = 0;
    for (int n = 0; n < 64; n++) // every length of the request's frame against the 64-byte packets, whole ones too
    {
        char url[100];
        snprintf(url, sizeof(url), "http://10.0.5.100/%.*s", n, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        char *get[] = { "/bin/fetch", url, NULL };
        good += exited_with(run_capture(get, out, sizeof(out)), 0) && strstr(out, "hello from the host") != NULL;
    }
    printf("test: USB Ethernet: %d of 64 pages\n", good);
    check(good == 64, "USB Ethernet: pages fetched through it, with requests of 64 lengths");
    printf("test: unplug the network card\n");
    fflush(stdout);
    check(usb_net_there(0), "USB Ethernet: an adapter pulled out is gone from the list");
    bool dns = false;
    for (int i = 0; i < 100 && !dns; i++)
    {
        usleep(100000);
        dns = read_file("/proc/net/resolv.conf", out, sizeof(out)) > 0 && strcmp(out, "nameserver 10.0.2.3\n") == 0;
    }
    check(dns, "USB Ethernet: and its name server too, the other card's is back");
}

// M52a: QEMU runs a guest of 512 bytes, which writes to its serial port and ends QEMU with a status of its own
static void test_qemu(void)
{
    static char out[8192];
    static const unsigned char boot[] = {
        0x31, 0xC0, 0x8E, 0xD8, 0xBE, 0x19, 0x7C,       // ds = 0, si = message
        0xBA, 0xF8, 0x03, 0xAC, 0x84, 0xC0, 0x74, 0x03, // dx = COM1; next: lodsb; test; jz done
        0xEE, 0xEB, 0xF8,                               // out dx, al; jmp next
        0xB0, 0x10, 0xE6, 0xF4, 0xF4, 0xEB, 0xFD,       // done: out 0xF4, 0x10; hlt
        'g', 'u', 'e', 's', 't', ' ', 'r', 'a', 'n', '\n', 0 };
    unsigned char sector[512] = { 0 };
    memcpy(sector, boot, sizeof(boot));
    sector[510] = 0x55, sector[511] = 0xAA;
    int fd = open("/tmp/guest.img", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    check(write(fd, sector, sizeof(sector)) == sizeof(sector), "a disk for a virtual machine");
    close(fd);
    char *argv[] = { "/usr/bin/qemu-system-x86_64", "-display", "none", "-m", "64", "-drive", "file=/tmp/guest.img,format=raw", "-serial", "stdio",
                     "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04", "-netdev", "user,id=n", "-device", "virtio-net-pci,netdev=n", "-accel", "tcg", NULL, NULL, NULL, NULL, NULL }, **accel = argv;
    while (accel[1] != NULL)
        accel++;
    int status = run_capture(argv, out, sizeof(out));
    bool ok = exited_with(status, 0x21) && strstr(out, "guest ran");
    check(ok, "QEMU runs a guest");
    if (!ok)
        printf("status %x: %s\n", status, out);
    int kvm = open("/dev/kvm", O_RDWR);
    if (kvm >= 0) // M52b: the same on the cpu itself
    {
        close(kvm);
        *accel = "kvm";
        status = run_capture(argv, out, sizeof(out));
        ok = exited_with(status, 0x21) && strstr(out, "guest ran");
        check(ok, "QEMU runs a guest on /dev/kvm");
        if (!ok)
            printf("status %x: %s\n", status, out);
    }
    *accel = "kvm", accel[1] = "-accel", accel[2] = "tcg", accel[3] = "-smp", accel[4] = "2"; // as vms and dockervm ask
    status = run_capture(argv, out, sizeof(out));
    ok = exited_with(status, 0x21) && strstr(out, "guest ran");
    check(ok, "QEMU goes on without /dev/kvm where that has too few processors, or is missing");
    if (!ok)
        printf("status %x: %s\n", status, out);
    check(sh("cd /tmp && qemu-img create -q -f qcow2 g.qcow2 4G && qemu-img convert -O qcow2 -f raw guest.img h.qcow2 && qemu-img convert -O raw h.qcow2 h.img && cmp guest.img h.img") == 0,
          "qemu-img makes and converts disks");
    sh("rm -f /tmp/guest.img /tmp/g.qcow2 /tmp/h.qcow2 /tmp/h.img");
}

static volatile char *on_alt;
static void alt_handler(int sig)
{
    (void)sig;
    char here;
    on_alt = &here;
}
static void *sigwait_thread(void *set)
{
    int sig = 0;
    return (void *)(long)(sigwait(set, &sig) == 0 ? sig : -1);
}

// a handler's own stack, and sigwait in a thread for signals everyone blocks (QEMU needs both)
static void test_sigwait(void)
{
    static char stack[32768];
    stack_t old, ss = { .ss_sp = stack, .ss_size = sizeof(stack) };
    struct sigaction act = { .sa_handler = alt_handler, .sa_flags = SA_ONSTACK }, before;
    bool ok = sigaltstack(&ss, &old) == 0 && (old.ss_flags & SS_DISABLE) && sigaction(SIGUSR2, &act, &before) == 0 && raise(SIGUSR2) == 0;
    check(ok && on_alt >= stack && on_alt < stack + sizeof(stack), "a signal handler runs on its sigaltstack");
    sigaction(SIGUSR2, &before, NULL);
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);

    sigset_t set, was;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &set, &was);
    pthread_t t;
    void *got = NULL;
    pthread_create(&t, NULL, sigwait_thread, &set);
    usleep(50000);
    kill(getpid(), SIGUSR1);
    pthread_join(t, &got);
    struct timespec soon = { 0, 20000000 };
    errno = 0;
    check((long)got == SIGUSR1 && sigtimedwait(&set, NULL, &soon) == -1 && errno == EAGAIN, "sigwait takes a blocked signal, sigtimedwait gives up in time");
    pthread_sigmask(SIG_SETMASK, &was, NULL);
    // timerfd, which waits in poll with everything else (libdispatch's timers)
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec every = { { 0, 20000000 }, { 0, 30000000 } }, left = { 0 };
    struct pollfd tp = { tfd, POLLIN, 0 };
    uint64_t times = 0;
    check(tfd >= 0 && poll(&tp, 1, 0) == 0 && timerfd_settime(tfd, 0, &every, NULL) == 0 && timerfd_gettime(tfd, &left) == 0
          && left.it_value.tv_nsec > 0 && left.it_interval.tv_nsec == 20000000 && poll(&tp, 1, 2000) == 1
          && read(tfd, &times, 8) == 8 && times >= 1 && poll(&tp, 1, 2000) == 1, "timerfd runs out, and again after its interval");
    close(tfd);
}

// M62: gdb at a threaded program built here, then attached to it while it runs
static void test_gdb(void)
{
    static char out[16384];
    write_file("/tmp/dbg.c", "#include <pthread.h>\n#include <unistd.h>\nint total;\n"
        "int add(int a, int b)\n{\n    int sum = a + b;\n    total += sum;\n    return sum;\n}\n"
        "void *work(void *x) { pause(); return x; }\n"
        "int main(int argc, char **argv)\n{\n    pthread_t t;\n    pthread_create(&t, NULL, work, NULL);\n    usleep(100000);\n"
        "    add(40, 2);\n    if (argc > 1)\n        for (;;) usleep(10000);\n    return 7;\n}\n");
    check(sh("cc -g -O0 -o /tmp/dbg /tmp/dbg.c -lpthread") == 0, "gdb: the program to debug compiles");
    char *argv[] = { "/usr/bin/gdb", "-nx", "-batch", "-ex", "break add", "-ex", "run", "-ex", "bt", "-ex", "info threads", "-ex", "next", "-ex", "next",
                     "-ex", "print sum * 2", "-ex", "print total", "-ex", "continue", "/tmp/dbg", NULL };
    run_capture(argv, out, sizeof(out));
    bool ok = strstr(out, "add (a=40, b=2) at /tmp/dbg.c:6") && strstr(out, "in main (argc=1") && strstr(out, "= 84") && strstr(out, "$2 = 42") && strstr(out, "exited with code 07");
    check(ok, "gdb: a breakpoint, a backtrace, steps, variables, and the program's end");
    check(strstr(out, "work (x=0x0)") || strstr(out, "LWP"), "gdb: the program's threads");
    if (!ok)
        printf("%s\n", out);
    int pid = fork();
    if (pid == 0)
    {
        execl("/tmp/dbg", "dbg", "stay", (char *)NULL);
        _exit(127);
    }
    usleep(500000);
    char number[16];
    snprintf(number, sizeof(number), "%d", pid);
    char *attach[] = { "/usr/bin/gdb", "-nx", "-batch", "-ex", "print total", "-ex", "set var total = 5", "-ex", "thread apply all bt", "-ex", "detach", "/tmp/dbg", number, NULL };
    run_capture(attach, out, sizeof(out));
    int status;
    ok = strstr(out, "$1 = 42") && strstr(out, "main (argc=2") && strstr(out, "work (x=0x0)") && waitpid(pid, &status, WNOHANG) == 0;
    check(ok, "gdb: attached to a running program, all its threads, and it goes on afterwards");
    if (!ok)
        printf("%s\n", out);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);

    // a core dump, only when asked for
    sh("mkdir -p /var/crash/core && chmod 1777 /var/crash/core");
    write_file("/tmp/dbg.c", "#include <stdlib.h>\nstatic char *kept;\nvoid fall(int *p)\n{\n    *p = 1;\n}\n"
        "int main(void)\n{\n    kept = malloc(100);\n    __builtin_strcpy(kept, \"on the heap\");\n    fall(NULL);\n}\n");
    sh("cc -g -O0 -o /tmp/dbg /tmp/dbg.c && chmod 755 /tmp/dbg");
    capture_uid = 1000;
    char *plain[] = { "/bin/dash", "-c", "/tmp/dbg; ulimit -c unlimited; /tmp/dbg; ls -l /var/crash/core", NULL };
    run_capture(plain, out, sizeof(out));
    char *core = strstr(out, "dbg-"), *mode = strstr(out, "-rw-------");
    ok = core != NULL && mode != NULL && strstr(core + 1, "dbg-") == NULL;
    check(ok, "a core dump, its user's alone, and none without ulimit -c");
    if (ok)
    {
        char file[300];
        core[strcspn(core, "\n")] = '\0';
        snprintf(file, sizeof(file), "/var/crash/core/%s", core);
        char *look[] = { "/usr/bin/gdb", "-nx", "-batch", "-ex", "bt", "-ex", "print kept", "/tmp/dbg", file, NULL };
        run_capture(look, out, sizeof(out));
        ok = strstr(out, "fall (p=0x0) at /tmp/dbg.c:5") && strstr(out, "main () at /tmp/dbg.c:11") && strstr(out, "\"on the heap\"");
        check(ok, "gdb reads the core dump: where it fell and what the heap held");
    }
    capture_uid = -1;
    if (!ok)
        printf("%s\n", out);
    sh("rm -f /tmp/dbg /tmp/dbg.c /var/crash/core/dbg-*");
}

static void test_ptrace(void)
{
    struct user_regs_struct r;
    int status = 0;
    int pid = fork();
    if (pid == 0)
    {
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        raise(SIGSTOP);
        int got = traced_function(41);
        long made_up = getppid(); // the tracer changes the result
        _exit(got == 42 && traced_word == 7 && made_up == 4242 ? 0 : 1);
    }
    check(trace_wait(pid) == SIGSTOP && ptrace(PTRACE_GETREGS, pid, NULL, &r) == 0 && r.R_PC != 0 && r.R_SP != 0,
          "ptrace: a child asks to be traced and stops, and its registers can be read");
    errno = 0;
    check(ptrace(PTRACE_PEEKDATA, pid, (void *)&traced_word, NULL) == 1 && errno == 0
              && ptrace(PTRACE_POKEDATA, pid, (void *)&traced_word, (void *)7) == 0
              && ptrace(PTRACE_PEEKDATA, pid, (void *)&traced_word, NULL) == 7 && traced_word == 1,
          "ptrace: its memory is read and written, ours is not");
    check(ptrace(PTRACE_PEEKDATA, pid, (void *)16, NULL) == -1 && errno == EIO
              && ptrace(PTRACE_POKEDATA, pid, (void *)0xffffffff80000000, NULL) == -1 && errno == EIO,
          "ptrace: an unmapped or kernel address gives EIO");
    r.R_PC = 0xffffffff80000000;
    check(ptrace(PTRACE_SETREGS, pid, NULL, &r) == -1, "ptrace: the program can't be sent into the kernel");

    // a breakpoint in code both processes map: only the child's copy gets it
    long at = (long)traced_function, word = ptrace(PTRACE_PEEKTEXT, pid, (void *)at, NULL);
    ptrace(PTRACE_POKETEXT, pid, (void *)at, (void *)WITH_BREAKPOINT(word));
    ptrace(PTRACE_CONT, pid, NULL, NULL);
    int sig = trace_wait(pid);
    ptrace(PTRACE_GETREGS, pid, NULL, &r);
    check(sig == SIGTRAP && r.R_PC == (unsigned long)at + BREAKPOINT_SIZE && r.R_ARG0 == 41 && traced_function(1) == 2, "ptrace: a breakpoint stops the child, and only it");
    ptrace(PTRACE_POKETEXT, pid, (void *)at, (void *)word);
    r.R_PC = (unsigned long)at;
    ptrace(PTRACE_SETREGS, pid, NULL, &r);
    ptrace(PTRACE_SINGLESTEP, pid, NULL, NULL);
    sig = trace_wait(pid);
    ptrace(PTRACE_GETREGS, pid, NULL, &r);
    check(sig == SIGTRAP && r.R_PC > (unsigned long)at && r.R_PC < (unsigned long)at + 16, "ptrace: a single step runs one instruction");

    // system calls: stop at entry and exit, change a result
    ptrace(PTRACE_SETOPTIONS, pid, NULL, (void *)PTRACE_O_TRACESYSGOOD);
    bool entry = true, found = false;
    for (int i = 0; i < 40 && !found; i++, entry = !entry)
    {
        ptrace(PTRACE_SYSCALL, pid, NULL, NULL);
        if (trace_wait(pid) != (SIGTRAP | 0x80))
            break;
        ptrace(PTRACE_GETREGS, pid, NULL, &r);
        if (!entry && r.R_NR == 28 /* SYS_GETPPID */)
        {
            found = r.R_RESULT == (unsigned long)getpid();
            r.R_RESULT = 4242;
            ptrace(PTRACE_SETREGS, pid, NULL, &r);
        }
    }
    ptrace(PTRACE_CONT, pid, NULL, NULL);
    waitpid(pid, &status, 0);
    check(found && exited_with(status, 0), "ptrace: stops at system calls, and the child sees what the tracer changed");

    // attach to a running program, read /proc/PID/mem and maps, let it go; and it dies with its tracer's EXITKILL only
    pid = fork();
    if (pid == 0)
        for (traced_word = 99;;)
            pause();
    usleep(100000);
    char path[64], maps[4096] = "";
    long word2 = 0;
    snprintf(path, sizeof(path), "/proc/%d/mem", pid);
    int fd = open(path, O_RDWR);
    check(pread(fd, &word2, sizeof(word2), (off_t)&traced_word) == sizeof(word2) && word2 == 99, "/proc/PID/mem reads a program's memory");
    close(fd);
    snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    read_file(path, maps, sizeof(maps));
    bool mapped = strstr(maps, "/bin/test\n") != NULL && strstr(maps, " r-xp ") != NULL;
    check(mapped, "/proc/PID/maps lists its files");
    if (!mapped)
        printf("test: maps: %s\n", maps);
    check(ptrace(PTRACE_ATTACH, pid, NULL, NULL) == 0 && trace_wait(pid) == SIGSTOP && ptrace(PTRACE_DETACH, pid, NULL, NULL) == 0
              && waitpid(pid, &status, WNOHANG) == 0, "ptrace: attach to a waiting program and let it go");
    check(ptrace(PTRACE_SEIZE, pid, NULL, NULL) == 0 && ptrace(PTRACE_INTERRUPT, pid, NULL, NULL) == 0 && trace_wait(pid) == SIGTRAP,
          "ptrace: seize and interrupt");
    kill(pid, SIGKILL);
    check(waitpid(pid, &status, 0) == pid && killed_by(status, SIGKILL), "ptrace: SIGKILL ends a stopped program");

    copy_file("/bin/id", "/tmp/suid-id");
    copy_file("/bin/sleep", "/tmp/suid-sleep");
    chmod("/tmp/suid-id", 04755);
    chmod("/tmp/suid-sleep", 04755);
    status = in_child(trace_refused);
    check(exited_with(status, 0), "ptrace: a user can't trace others' programs, and a traced setuid program gets no rights");
    if (!exited_with(status, 0))
        printf("test: trace_refused gave %x\n", status);
    unlink("/tmp/suid-id");
    unlink("/tmp/suid-sleep");

    char out[1024], *trace = calloc(1, 262144);
    char *cat[] = { "/bin/strace", "-f", "-o", "/tmp/strace-out", "/bin/dash", "-c", "cat /etc/motd; exit 3", NULL };
    status = run_capture(cat, out, sizeof(out));
    read_file("/tmp/strace-out", trace, 262144);
    bool listed = strstr(trace, "open(\"/etc/motd\", 0x0") != NULL && strstr(trace, "fork(") != NULL && strstr(trace, "execve(\"/bin/cat\"") != NULL;
    check(exited_with(status, 3) && listed && strstr(trace, "+++ exited with 3 +++") != NULL, "strace -f lists the calls of a shell and its child");
    if (!listed)
        printf("test: strace: %.1500s\n", strstr(trace, "motd") != NULL ? strstr(trace, "motd") - 6 : trace);
    if (!exited_with(status, 3) || !listed)
        printf("test: strace gave %x and: %.1500s\n", status, trace);
    free(trace);
    unlink("/tmp/strace-out");
}

static void test_desktop_agents(void)
{
    char out[256];
    // a program of user's crashes: crashd (started here: make test runs no services) leaves a report only user can read
    int crashd = fork();
    if (crashd == 0)
    {
        execl("/bin/crashd", "crashd", (char *)NULL);
        _exit(127);
    }
    sleep(1); // it has read the log so far
    capture_uid = 1000;
    char *crash[] = { "/bin/test", "--crash", NULL };
    int status = run_capture(crash, out, sizeof(out));
    capture_uid = -1;
    char report[2048] = { 0 }, found[300] = "";
    struct stat st;
    for (int i = 0; i < 50 && !found[0]; i++, usleep(100000))
    {
        DIR *d = opendir("/var/crash");
        for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
            if (strncmp(e->d_name, "test-", 5) == 0 && strstr(e->d_name, ".txt") != NULL && strstr(e->d_name, ".new") == NULL)
                snprintf(found, sizeof(found), "/var/crash/%s", e->d_name);
        if (d != NULL)
            closedir(d);
    }
    bool readable = found[0] && read_file(found, report, sizeof(report)) > 0 && stat(found, &st) == 0;
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV && readable && st.st_uid == 1000 && (st.st_mode & 0777) == 0600
              && strstr(report, "test (pid ") != NULL && strstr(report, "Page fault") != NULL,
          "crashd: a crash leaves a report in /var/crash for its user");
    const char *inner = strstr(report, "#0 crash_inner+"), *outer = strstr(report, "#1 crash_outer+");
    check(inner != NULL && outer != NULL && strstr(report, " main+") > outer, "the crash report names the functions that led to it");
    if (!readable || inner == NULL || outer == NULL)
        printf("test: crash report %s: %s\n", found[0] ? found : "(none)", report);
    if (found[0])
        unlink(found);
    kill(crashd, SIGTERM);
    waitpid(crashd, NULL, 0);

    // vauth in user's own wm: the password typed in its window runs the command as root
    static const char *const devices[] = { "/dev/fb0", "/dev/fbmode", "/dev/fbcursor", "/dev/input" };
    unlink("/tmp/vauth-out");
    int wm = fork();
    if (wm == 0)
    {
        for (int i = 0; i < 4; i++)
            chown(devices[i], 1000, 1000);
        if (setgid(1000) < 0 || setuid(1000) < 0)
            _exit(126);
        setenv("HOME", "/home/user", 1);
        execl("/bin/wm", "wm", "/bin/vauth", "/bin/dash", "-c", "id > /tmp/vauth-out", (char *)NULL);
        _exit(127);
    }
    sleep(5); // the window is up and has the keys (a busy host is slow to start wm and vauth)
    lock_input = open("/dev/input", O_WRONLY); // after the chown, which ends what was open before (M55a)
    static const int keys[] = { 22, 31, 18, 19, 28 }; // u s e r Enter
    for (int i = 0; i < 5; i++)
        lock_tap(keys[i]);
    int wst = -1, waited = 0;
    while (waitpid(wm, &wst, WNOHANG) == 0 && waited++ < 150)
        usleep(100000);
    if (waited > 150)
        kill(wm, SIGKILL), waitpid(wm, &wst, 0);
    close(lock_input);
    for (int i = 0; i < 4; i++)
        chown(devices[i], 0, 0);
    char ran[64] = { 0 };
    read_file("/tmp/vauth-out", ran, sizeof(ran));
    bool as_root = strncmp(ran, "uid=0 euid=0 ", 13) == 0;
    check(as_root, "vauth: the user's password, typed in its window, runs the command as root");
    if (!as_root)
    {
        static char log[16384];
        long n = read_file("/var/log/auth.log", log, sizeof(log));
        printf("test: vauth: wm status %d (waited %d), out \"%s\", auth.log ends \"%s\"\n", wst, waited, ran,
               n > 300 ? log + n - 300 : log);
    }
    unlink("/tmp/vauth-out");
    char *vauth_tty[] = { "/bin/vauth", "/bin/id", NULL };
    capture_uid = 1000;
    status = run_capture(vauth_tty, out, sizeof(out));
    capture_uid = -1;
    check(exited_with(status, 1) && strstr(out, "uid=0") == NULL, "vauth: without a window there is no way in");
    check(stat("/bin/vauth", &st) == 0 && (st.st_mode & 07777) == 04755 && st.st_uid == 0, "/bin/vauth is setuid root");
}

// M53a: the service manager, on a tree of its own (VSVC_ROOT)
static void test_vsvc(void)
{
    char out[1024];
    mkdir("/tmp/vs", 0755);
    mkdir("/tmp/vs/services", 0755);
    service_file("first", "type=oneshot\ncommand=/bin/dash -c 'echo first ran; touch /tmp/vs/first-done'\n");
    service_file("second", "after=first\ncommand=/bin/dash -c 'test -e /tmp/vs/first-done && echo after first; exec sleep 1000'\nrestart=always\n");
    service_file("echo", "socket=/tmp/vs/echo.sock\ncommand=/bin/test --svc-echo\n");
    service_file("tick", "every=1s\ncommand=/bin/dash -c 'echo tick >> /tmp/vs/ticks'\n");
    service_file("nonet", "sandbox=no-network\ntype=oneshot\ncommand=/bin/fetch http://10.0.2.100/\n");
    setenv("VSVC_ROOT", "/tmp/vs", 1);
    int pid = fork();
    if (pid == 0)
    {
        execl("/bin/vsvc", "vsvc", (char *)NULL);
        _exit(127);
    }
    int first = 0;
    for (int i = 0; i < 100 && (first = service_pid("second")) == 0; i++) // the first start runs dash twice: up to 10 s
        usleep(100000);
    check(first > 0, "vsvc: services start from their files; one waits for the oneshot it comes after");
    if (first == 0)
    {
        vsvc("status", "", out, sizeof(out));
        printf("test: vsvc status says \"%s\"\n", out);
    }
    sleep(1);
    char log[256] = { 0 };
    read_file("/tmp/vs/log/second.log", log, sizeof(log));
    check(strstr(log, "after first") != NULL, "vsvc: after= orders the start, and the output is in the service's log");

    if (first > 0) // never kill(0): that is our own process group
        kill(first, SIGKILL);
    int again = 0;
    for (int i = 0; i < 40 && ((again = service_pid("second")) == 0 || again == first); i++)
        usleep(100000);
    check(again > 0 && again != first, "vsvc: a killed service comes back");

    vsvc("status", "echo", out, sizeof(out));
    bool idle = strstr(out, "listening") != NULL;
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "/tmp/vs/echo.sock" };
    char got[64] = { 0 };
    if (c >= 0 && connect(c, (struct sockaddr *)&a, sizeof(a)) == 0)
        read(c, got, sizeof(got) - 1);
    if (c >= 0)
        close(c);
    check(idle && strcmp(got, "socket-activated\n") == 0, "vsvc: a socket-activated service starts only at its first connection");

    sleep(2);
    char ticks[256] = { 0 };
    check(read_file("/tmp/vs/ticks", ticks, sizeof(ticks)) >= 10, "vsvc: a timer service runs every second");
    read_file("/tmp/vs/log/nonet.log", log, sizeof(log));
    vsvc("status", "nonet", out, sizeof(out));
    check(strstr(out, "failed") != NULL, "vsvc: a no-network service cannot make a connection");

    char *logcmd[] = { "/bin/vsvc", "log", "first", NULL };
    run_capture(logcmd, out, sizeof(out));
    check(strstr(out, "first ran") != NULL, "vsvc log prints a service's output");
    int st = vsvc("stop", "second", out, sizeof(out));
    usleep(800000);
    vsvc("status", "second", out, sizeof(out));
    check(exited_with(st, 0) && strstr(out, "stopped") != NULL, "vsvc stop stops a service");

    // M53b: an app adds a background item; switched off (NAME.off) it stops
    service_file("agent", "command=/bin/sleep 1000\n");
    int agent = 0;
    for (int i = 0; i < 40 && (agent = service_pid("agent")) == 0; i++)
        usleep(100000);
    check(agent > 0, "vsvc: a service file that appears starts");
    rename("/tmp/vs/services/agent", "/tmp/vs/services/agent.off");
    bool agent_gone = false;
    for (int i = 0; i < 40 && !agent_gone; i++, usleep(100000))
        agent_gone = agent > 0 && kill(agent, 0) < 0;
    check(agent_gone, "vsvc: a service switched off (NAME.off) stops");

    service_file("last", "command=/bin/sleep 1000\n");
    int keeps = 0;
    for (int i = 0; i < 40 && (keeps = service_pid("last")) == 0; i++)
        usleep(100000);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    bool all_gone = false;
    for (int i = 0; i < 40 && !all_gone; i++, usleep(100000))
        all_gone = keeps > 0 && !process_alive(keeps);
    check(all_gone, "vsvc: its services stop with it (log out)");
    unsetenv("VSVC_ROOT");
    char *rm[] = { "/usr/bin/rm", "-rf", "/tmp/vs", NULL };
    run_capture(rm, out, sizeof(out));
}

// a child under a filter allowing only write (plus extra), in action's mode; returns its wait status
static int filtered_child(uint32_t action, int extra, int (*body)(void))
{
    int pid = fork();
    if (pid == 0)
    {
        struct sys_filter f = { .action = action };
        f.allow[SYS_WRITE / 64] |= 1ull << (SYS_WRITE % 64);
        if (extra >= 0)
            f.allow[extra / 64] |= 1ull << (extra % 64);
        if (RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_FILTER, &f) < 0)
            _exit(100);
        _exit(body());
    }
    int status = -1;
    waitpid(pid, &status, 0);
    return status;
}

static int call_getpid(void) { return RAW0(SYS_GETPID) == -EPERM ? 7 : 8; }

static int widen_filter(void)
{
    // a second filter that allows getpid doesn't help: the first one still refuses it
    struct sys_filter more = { .action = SYS_FILTER_EPERM, .allow = { ~0ull, ~0ull } };
    return RAW1(SYS_FILTER, &more) < 0 ? 9 : call_getpid();
}

static int filter_open_rdonly(void)
{
    struct sys_filter f = { .action = SYS_FILTER_EPERM, .rules = SYS_FILTER_OPEN_RDONLY, .allow = { ~0ull, ~0ull } };
    if (RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_FILTER, &f) < 0)
        return 9;
    long r = RAW3(SYS_OPEN, "/etc/motd", O_RDONLY, 0), w = RAW3(SYS_OPEN, "/tmp/nope", O_WRONLY | O_CREAT, 0644);
    return r >= 0 && w == -EPERM ? 7 : 8;
}

// M38b: a child in new namespaces; each failed check sets a bit of its exit status
static int namespaced_child(void)
{
    int bad = 0;
    if (RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_UNSHARE, SYS_CLONE_NEWNS | SYS_CLONE_NEWPID | SYS_CLONE_NEWNET) < 0)
        return 255;
    int pids = 0, self = 0;
    DIR *d = opendir("/proc");
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
        if (e->d_name[0] >= '0' && e->d_name[0] <= '9')
            pids++, self += atoi(e->d_name) == getpid();
    if (d != NULL)
        closedir(d);
    if (pids != 1 || self != 1)
        bad |= 1;
    if (kill(1, 0) == 0 || errno != ESRCH)
        bad |= 2;
    int s = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s >= 0 || u < 0)
        bad |= 4;
    close(u);
    if (RAW2(SYS_PIVOT_ROOT, "/tmp/nsroot", SYS_ROOT_RDONLY) < 0)
        return bad | 128;
    int names = 0;
    d = opendir("/home");
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
        names += e->d_name[0] != '.';
    if (d == NULL || names != 0)
        bad |= 8;
    if (d != NULL)
        closedir(d);
    char cwd[64];
    if (access("/etc/passwd", F_OK) == 0 || access("/tmp/nsroot", F_OK) == 0 || getcwd(cwd, sizeof(cwd)) == NULL
        || strcmp(cwd, "/") != 0 || access("/home", F_OK) != 0)
        bad |= 16;
    if (mkdir("/new", 0755) == 0 || chmod("/home", 0700) == 0 || errno != EROFS)
        bad |= 32;
    return bad;
}

// M38a: the system call filter and no_new_privs; M38b: namespaces
static void test_sandbox(void)
{
    mkdir("/tmp/nsroot", 0755);
    mkdir("/tmp/nsroot/home", 0755);
    int ns = fork();
    if (ns == 0)
        _exit(namespaced_child());
    int nstatus = -1;
    waitpid(ns, &nstatus, 0);
    if (!exited_with(nstatus, 0))
        printf("test: namespaced child status %d\n", WIFEXITED(nstatus) ? WEXITSTATUS(nstatus) : -1);
    check(exited_with(nstatus, 0), "namespaces: only its own pid, no network, an empty /home in a read-only root");
    rmdir("/tmp/nsroot/home");
    rmdir("/tmp/nsroot");
    ns = fork();
    if (ns == 0)
    {
        setuid(1000);
        _exit(RAW1(SYS_UNSHARE, SYS_CLONE_NEWNS) == -EPERM ? 7 : 8);
    }
    waitpid(ns, &nstatus, 0);
    check(exited_with(nstatus, 7), "namespaces: refused to a user without no_new_privs");

    int status = filtered_child(SYS_FILTER_KILL, -1, call_getpid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS, "filter: a forbidden system call kills with SIGSYS");
    status = filtered_child(SYS_FILTER_EPERM, -1, call_getpid);
    check(exited_with(status, 7), "filter: in EPERM mode the forbidden call fails instead");
    status = filtered_child(SYS_FILTER_EPERM, SYS_FILTER, widen_filter);
    check(exited_with(status, 7), "filter: a later filter cannot allow what an earlier one refuses");
    int rd = fork(); // its only filter allows every call, opens only for reading
    if (rd == 0)
        _exit(filter_open_rdonly());
    status = -1;
    waitpid(rd, &status, 0);
    check(exited_with(status, 7), "filter: open only for reading; a write open fails with EPERM");

    int pid = fork();
    if (pid == 0)
    {
        struct sys_filter f = { .action = SYS_FILTER_EPERM };
        setuid(1000);
        _exit(RAW1(SYS_FILTER, &f) == -EACCES ? 7 : 8);
    }
    waitpid(pid, &status, 0);
    check(exited_with(status, 7), "filter: refused to a user without no_new_privs");

    // a setuid-root copy of id, run by uid 1000 with and without no_new_privs
    char out[512];
    char *cp[] = { "/usr/bin/cp", "/bin/id", "/tmp/id-suid", NULL };
    run_capture(cp, out, sizeof(out));
    chown("/tmp/id-suid", 0, 0);
    chmod("/tmp/id-suid", 04755);
    char *idsu[] = { "/tmp/id-suid", NULL };
    capture_uid = 1000;
    status = run_capture(idsu, out, sizeof(out));
    bool plain = exited_with(status, 0) && strstr(out, "uid=1000 euid=0 ") != NULL;
    capture_nnp = true;
    status = run_capture(idsu, out, sizeof(out));
    capture_nnp = false;
    capture_uid = -1;
    check(plain && exited_with(status, 0) && strstr(out, "uid=1000 euid=1000 ") != NULL,
          "no_new_privs: a setuid program keeps the caller's uid");
    unlink("/tmp/id-suid");

    // no window program has a picture decoder of its own, and what draws documents for view can only read
    check(works("grep -qa 'bad png sig' /bin/thumb && ! grep -qa 'bad png sig' /bin/view /bin/wm /bin/settings /bin/files"), "only the sandboxed thumb decodes pictures");
    check(works("cd /tmp; : > t.pdf; VIEW_TEST_TOOL=/bin/test view --page t.pdf 1 | grep -q 'view: 7 pages'; r=$?; rm t.pdf; [ $r = 0 ]"),
          "view: what draws a document can't write files, connect or start others");
    int iw = 0, ih = 0, tw = 0, th = 0;
    uint32_t *whole = vui_thumbnail("/usr/share/images/gradient.png", 0, &iw, &ih), *small = vui_thumbnail("/usr/share/images/gradient.png", 32, &tw, &th);
    check(whole && small && iw > 32 && ih > 0 && (tw == 32 || th == 32) && whole[0] == small[0], "a picture decoded whole in the sandbox");
    free(whole), free(small);

    // the thumbnailer decodes under a filter: it makes thumbnails, and a taken-over decoder can't open files
    char *thumb[] = { "/bin/thumb", "/usr/share/images/gradient.png", "16", NULL };
    status = run_capture(thumb, out, sizeof(out));
    check(exited_with(status, 0) && strncmp(out, "P6\n", 3) == 0 && (strstr(out, "16 ") != NULL || strstr(out, " 16\n") != NULL),
          "thumb makes a thumbnail inside its sandbox");
    setenv("THUMB_TEST_OPEN", "/root/.profile", 1);
    status = run_capture(thumb, out, sizeof(out));
    unsetenv("THUMB_TEST_OPEN");
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS && strstr(out, "opened") == NULL,
          "thumb: a decoder that tries to open a file in the home directory is killed");
}

static void test_flock(void)
{
    int a = open("/tmp/flocked", O_RDWR | O_CREAT | O_TRUNC, 0644), b = open("/tmp/flocked", O_RDONLY), a2 = dup(a);
    check(flock(a, LOCK_EX) == 0 && flock(b, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK,
          "flock: another open of the file is refused, in the same process too");
    struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    check(flock(a2, LOCK_EX | LOCK_NB) == 0 && fcntl(a, F_SETLK, &fl) == 0, "flock: a dup shares the lock; record locks are apart");
    close(a);
    check(flock(b, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK, "flock: closing one of two descriptors keeps the lock");
    int pid = fork();
    if (pid == 0)
    {
        close(a2); // the parent's is left
        _exit(flock(b, LOCK_EX) == 0 ? 0 : 1);
    }
    usleep(100000);
    int status = -1;
    check(waitpid(pid, &status, WNOHANG) == 0, "flock waits");
    close(a2);
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "flock: the last close lets the next one in");
    a = open("/tmp/flocked", O_RDWR);
    check(flock(b, LOCK_SH) == 0 && flock(a, LOCK_SH | LOCK_NB) == 0 && flock(a, LOCK_EX | LOCK_NB) == -1
          && flock(b, LOCK_UN) == 0 && flock(a, LOCK_EX | LOCK_NB) == 0, "flock: shared, then alone once the other unlocks");
    check(flock(a, 0) == -1 && errno == EINVAL && flock(-1, LOCK_SH) == -1 && errno == EBADF, "flock: EINVAL and EBADF");
    close(a);
    close(b);
    unlink("/tmp/flocked");
}

static void test_posix_gaps(void)
{
    test_flock();
    // record locks: a child sees the parent's write lock, waits for it with F_SETLKW
    int fd = open("/tmp/locked", O_RDWR | O_CREAT | O_TRUNC, 0644);
    struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 10 };
    check(fd >= 0 && fcntl(fd, F_SETLK, &fl) == 0, "fcntl F_SETLK takes a write lock");
    int ready[2];
    pipe(ready);
    int pid = fork();
    if (pid == 0)
    {
        int f = open("/tmp/locked", O_RDWR);
        struct flock q = { .l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 5, .l_len = 1 };
        if (fcntl(f, F_GETLK, &q) != 0 || q.l_type != F_WRLCK || q.l_pid != getppid() || q.l_start != 0 || q.l_len != 10)
            _exit(1);
        q = (struct flock){ .l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 5, .l_len = 1 };
        if (fcntl(f, F_SETLK, &q) != -1 || (errno != EAGAIN && errno != EACCES))
            _exit(2);
        struct flock free_range = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 10, .l_len = 5 };
        if (fcntl(f, F_SETLK, &free_range) != 0)
            _exit(3);
        write(ready[1], "r", 1);
        q = (struct flock){ .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1 };
        if (fcntl(f, F_SETLKW, &q) != 0) // until the parent unlocks
            _exit(4);
        _exit(0);
    }
    char c;
    read(ready[0], &c, 1);
    usleep(100000);
    int status = -1;
    check(waitpid(pid, &status, WNOHANG) == 0, "F_SETLKW waits for another process's lock");
    fl.l_type = F_UNLCK;
    fcntl(fd, F_SETLK, &fl);
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "F_GETLK names the owner, F_SETLK refuses, F_SETLKW gets it after the unlock");
    struct flock again = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
    check(fcntl(fd, F_SETLK, &again) == 0, "the child's locks went with its exit");
    close(ready[0]);
    close(ready[1]);
    close(fd);
    unlink("/tmp/locked");

    // supplementary groups: a file of group wheel (10) readable through setgroups
    fd = open("/tmp/wheel-only", O_WRONLY | O_CREAT | O_TRUNC, 0640);
    write(fd, "x", 1);
    close(fd);
    chown("/tmp/wheel-only", 0, 10);
    pid = fork();
    if (pid == 0)
    {
        gid_t g[2] = { 10, 20 }, back[4];
        if (setgroups(2, g) != 0 || getgroups(4, back) != 2 || back[0] != 10 || back[1] != 20 || getgroups(0, NULL) != 2)
            _exit(1);
        if (setgid(1000) != 0 || setuid(1000) != 0)
            _exit(2);
        if (open("/tmp/wheel-only", O_RDONLY) < 0)
            _exit(3);
        if (setgroups(0, NULL) != -1 || errno != EPERM)
            _exit(4);
        _exit(0);
    }
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "setgroups/getgroups; a supplementary group opens a group-readable file; only root sets them");
    pid = fork();
    if (pid == 0)
    {
        setgroups(0, NULL);
        setgid(1000);
        setuid(1000);
        _exit(open("/tmp/wheel-only", O_RDONLY) < 0 && errno == EACCES ? 0 : 1);
    }
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "without the group: EACCES");
    unlink("/tmp/wheel-only");

    // SIGPIPE on a socket whose other end is gone; MSG_NOSIGNAL and an ignored SIGPIPE give EPIPE
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    close(sv[1]);
    pid = fork();
    if (pid == 0)
    {
        write(sv[0], "x", 1);
        _exit(0);
    }
    waitpid(pid, &status, 0);
    check(killed_by(status, SIGPIPE), "a write to a socket with no peer: SIGPIPE");
    check(send(sv[0], "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE, "MSG_NOSIGNAL: EPIPE, no signal");
    close(sv[0]);

    // AF_UNIX: MSG_PEEK; datagrams keep their boundaries, by socketpair and by bound names
    char buf[64];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    write(sv[0], "peek", 4);
    check(recv(sv[1], buf, sizeof(buf), MSG_PEEK) == 4 && recv(sv[1], buf, sizeof(buf), 0) == 4
          && memcmp(buf, "peek", 4) == 0, "AF_UNIX MSG_PEEK leaves the bytes for the next read");
    close(sv[0]);
    close(sv[1]);
    check(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0, "socketpair(AF_UNIX, SOCK_DGRAM)");
    send(sv[0], "one", 3, 0);
    send(sv[0], "second", 6, 0);
    long a = recv(sv[1], buf, sizeof(buf), 0), b = recv(sv[1], buf + 10, 2, 0);
    check(a == 3 && memcmp(buf, "one", 3) == 0 && b == 2 && memcmp(buf + 10, "se", 2) == 0,
          "datagrams: one message a read; what does not fit is dropped");
    close(sv[0]);
    close(sv[1]);
    unlink("/tmp/dgram.sock");
    int srv = socket(AF_UNIX, SOCK_DGRAM, 0), cli = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct sockaddr_un sun = { .sun_family = AF_UNIX };
    strcpy(sun.sun_path, "/tmp/dgram.sock");
    check(bind(srv, (struct sockaddr *)&sun, sizeof(sun)) == 0
          && sendto(cli, "hello", 5, 0, (struct sockaddr *)&sun, sizeof(sun)) == 5
          && recv(srv, buf, sizeof(buf), 0) == 5 && memcmp(buf, "hello", 5) == 0,
          "sendto a bound AF_UNIX datagram socket");
    check(connect(cli, (struct sockaddr *)&sun, sizeof(sun)) == 0 && send(cli, "again", 5, 0) == 5
          && recv(srv, buf, sizeof(buf), MSG_DONTWAIT) == 5, "connect sets a datagram socket's destination");
    close(cli);
    close(srv);
    unlink("/tmp/dgram.sock");
    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
    send(sv[0], "abc", 3, 0);
    close(sv[0]);
    check(recv(sv[1], buf, sizeof(buf), 0) == 3 && recv(sv[1], buf, sizeof(buf), 0) == 0, "SOCK_SEQPACKET: a message, then the end");
    close(sv[1]);
}

static void test_posix(void)
{
    char buf[256], out[256];
    struct stat st, st2;

    // the working directory, and relative paths everywhere
    check(getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/") == 0, "getcwd starts at /");
    check(chdir("/tmp") == 0 && getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/tmp") == 0, "chdir /tmp");
    check(write_file("rel", "relative") == 0 && read_file("/tmp/rel", buf, sizeof(buf)) == 8, "a relative path is in the working directory");
    check(stat("./../tmp//rel", &st) == 0 && S_ISREG(st.st_mode), ". and .. and // in a path");
    check(chdir("..") == 0 && getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/") == 0
          && chdir("..") == 0 && getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/") == 0, "chdir .. up to / and no further");
    check(getcwd(buf, 1) == NULL && errno == ERANGE, "getcwd into a small buffer: ERANGE");
    check(chdir("/etc/motd") == -1 && errno == ENOTDIR, "chdir to a file: ENOTDIR");
    check(chdir("/nope") == -1 && errno == ENOENT, "chdir to a missing directory: ENOENT");
    chdir("/bin");
    char *rel_hello[] = { "./hello", NULL };
    check(exited_with(run_capture(rel_hello, out, sizeof(out)), 0), "a child inherits the working directory (runs ./hello)");
    chdir("/");

    // stat: inode numbers, link counts, times
    struct stat other;
    check(stat("/tmp/rel", &st) == 0 && stat("/tmp/../tmp/rel", &st2) == 0 && stat("/etc/motd", &other) == 0
          && st.st_ino == st2.st_ino && st.st_dev == st2.st_dev && st.st_ino != other.st_ino,
          "stat: the same file has the same inode, another file another");
    check(stat("/boot", &st2) == 0 && st2.st_dev != st.st_dev, "stat: each filesystem has its own st_dev");
    check(stat("/tmp", &st2) == 0 && st2.st_nlink >= 2 && st.st_nlink == 1, "stat: link counts");
    time_t now = time(NULL);
    check(st.st_mtime > 1700000000 && st.st_mtime <= now && now - st.st_mtime < 60, "stat: a new file's mtime is now");
    unlink("/tmp/rel");

    // rename
    unlink("/root/ren-a");
    unlink("/root/ren-b");
    unlink("/root/ren-dir2/sub/f"); // what the last run left for e2fsck
    rmdir("/root/ren-dir2/sub");
    rmdir("/root/ren-dir2");
    rmdir("/root/ren-dir");
    write_file("/root/ren-a", "first");
    check(rename("/root/ren-a", "/root/ren-b") == 0 && access("/root/ren-a", F_OK) == -1
          && read_file("/root/ren-b", buf, sizeof(buf)) == 5, "rename a file");
    write_file("/root/ren-a", "second");
    stat("/root/ren-a", &st);
    check(rename("/root/ren-a", "/root/ren-b") == 0 && read_file("/root/ren-b", buf, sizeof(buf)) == 6
          && strcmp(buf, "second") == 0 && stat("/root/ren-b", &st2) == 0 && st2.st_ino == st.st_ino,
          "rename replaces the target");
    check(rename("/root/ren-b", "/root/ren-b") == 0, "rename onto itself does nothing");
    check(rename("/root/nope", "/root/x") == -1 && errno == ENOENT, "rename a missing file: ENOENT");
    mkdir("/root/ren-dir", 0755);
    mkdir("/root/ren-dir2", 0755);
    check(rename("/root/ren-b", "/root/ren-dir") == -1 && errno == EISDIR, "rename a file over a directory: EISDIR");
    check(rename("/root/ren-dir", "/root/ren-b") == -1 && errno == ENOTDIR, "rename a directory over a file: ENOTDIR");
    check(rename("/root/ren-dir", "/root/ren-dir/in") == -1 && errno == EINVAL, "rename a directory into itself: EINVAL");
    check(rename("/root/ren-b", "/boot/ren-b") == -1 && errno == EXDEV, "rename to another filesystem: EXDEV");
    check(rename("/root/ren-dir", "/root/ren-dir2/sub") == 0 && dir_has("/root/ren-dir2", "sub")
          && !dir_has("/root", "ren-dir") && stat("/root/ren-dir2", &st) == 0 && st.st_nlink == 3,
          "rename a directory into another (its .. moves along; e2fsck checks it after the run)");
    write_file("/root/ren-dir2/sub/f", "x");
    check(rename("/root/ren-dir2", "/root/ren-b") == -1 && errno == ENOTDIR, "rename a full directory over a file: ENOTDIR");
    mkdir("/root/ren-dir", 0755);
    check(rename("/root/ren-dir", "/root/ren-dir2") == -1 && errno == ENOTEMPTY, "rename over a non-empty directory: ENOTEMPTY");
    check(rename("/root/ren-dir2/sub/f", "/root/ren-dir/f") == 0 && rename("/root/ren-dir", "/root/ren-dir2/sub") == 0
          && read_file("/root/ren-dir2/sub/f", buf, sizeof(buf)) == 1, "rename a directory over an empty one");
    unlink("/root/ren-b");

    // close-on-exec
    int fd = open("/etc/motd", O_RDONLY | O_CLOEXEC);
    check(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && !fd_state_after_exec(fd), "O_CLOEXEC closes at exec");
    check(fcntl(fd, F_SETFD, 0) == 0 && fcntl(fd, F_GETFD) == 0 && fd_state_after_exec(fd), "F_SETFD 0 keeps it open");
    int high = fcntl(fd, F_DUPFD_CLOEXEC, 20);
    check(high >= 20 && fcntl(high, F_GETFD) == FD_CLOEXEC && !fd_state_after_exec(high), "F_DUPFD_CLOEXEC from 20");
    check(dup3(fd, 30, O_CLOEXEC) == 30 && !fd_state_after_exec(30) && dup2(fd, 30) == 30 && fd_state_after_exec(30),
          "dup3 with O_CLOEXEC; dup2 clears it");
    int fds[2];
    check(pipe2(fds, O_CLOEXEC) == 0 && !fd_state_after_exec(fds[0]) && !fd_state_after_exec(fds[1]), "pipe2 with O_CLOEXEC");
    close(fds[0]);
    close(fds[1]);
    close(high);
    close(30);
    struct rlimit nofile;
    check(getrlimit(RLIMIT_NOFILE, &nofile) == 0 && dup2(fd, (int)nofile.rlim_cur - 1) == (int)nofile.rlim_cur - 1
          && close((int)nofile.rlim_cur - 1) == 0 && dup2(fd, (int)nofile.rlim_cur) == -1 && errno == EBADF,
          "getrlimit's open files limit is the kernel's");
    check(fcntl(fd, F_GETFL) == O_RDONLY && fcntl(99, F_GETFD) == -1 && errno == EBADF, "F_GETFL; fcntl of a bad fd: EBADF");
    close(fd);

    // access, with the real ids
    check(access("/etc/shadow", R_OK | W_OK) == 0 && access("/bin/hello", X_OK) == 0, "access as root");
    check(access("/etc/motd", X_OK) == -1 && errno == EACCES && access("/nope", F_OK) == -1 && errno == ENOENT,
          "access: EACCES, ENOENT");
    check(exited_with(in_child(access_as_user), 0), "access as user 1000");

    // pread and pwrite leave the offset alone
    fd = open("/tmp/pio", O_RDWR | O_CREAT | O_TRUNC, 0644);
    check(write(fd, "0123456789", 10) == 10 && pwrite(fd, "ab", 2, 3) == 2 && pread(fd, buf, 5, 1) == 5
          && strncmp(buf, "12ab5", 5) == 0 && lseek(fd, 0, SEEK_CUR) == 10, "pread and pwrite");
    check(pread(fd, buf, 5, 100) == 0 && pread(fd, buf, 1, -1) == -1 && errno == EINVAL, "pread past the end; at -1: EINVAL");
    close(fd);

    // mmap of a file: a private copy
    static char text[6000];
    for (size_t i = 0; i < sizeof(text); i++)
        text[i] = 'a' + i % 26;
    fd = open("/tmp/pio", O_RDWR | O_TRUNC);
    write(fd, text, sizeof(text));
    char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    check(m != MAP_FAILED && memcmp(m, text, sizeof(text)) == 0 && m[sizeof(text)] == 0 && m[8191] == 0,
          "mmap a file (zeros after its end)");
    if (m != MAP_FAILED)
    {
        m[0] = '!';
        check(pread(fd, buf, 1, 0) == 1 && buf[0] == 'a', "writing a private mapping leaves the file alone");
        munmap(m, 8192);
    }
    m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 4096);
    check(m != MAP_FAILED && memcmp(m, text + 4096, sizeof(text) - 4096) == 0, "mmap at an offset, MAP_SHARED read-only");
    if (m != MAP_FAILED)
        munmap(m, 4096);
    // M26c: a shared mapping is the page cache's page: writes reach the file, and write() reaches it
    m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check(m != MAP_FAILED, "mmap a file MAP_SHARED, writable");
    if (m != MAP_FAILED)
    {
        m[1] = '#';
        check(pread(fd, buf, 2, 0) == 2 && buf[1] == '#', "a MAP_SHARED write is seen by read()");
        check(pwrite(fd, "%", 1, 4097) == 1 && m[4097] == '%', "write() is seen by a MAP_SHARED mapping");
        munmap(m, 8192);
    }
    int ro = open("/tmp/pio", O_RDONLY);
    check(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES,
          "a writable shared mapping of a read-only fd: EACCES");
    m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, ro, 0);
    check(m != MAP_FAILED && mprotect(m, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
          "mprotect can't make it writable either");
    if (m != MAP_FAILED)
        munmap(m, 4096);
    close(ro);
    check(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 100) == MAP_FAILED && errno == EINVAL, "mmap at an unaligned offset: EINVAL");
    close(fd);
    // what the mapping wrote is in the file, also once nothing has it open
    check(read_file("/tmp/pio", buf, 8) == 7 && buf[0] == 'a' && buf[1] == '#', "a MAP_SHARED write reaches the file");
    unlink("/tmp/pio");

    // long command lines (a linker's)
    static char words[4000][12];
    static char *many[4003];
    many[0] = "/bin/test";
    many[1] = "--argc";
    for (int i = 0; i < 4000; i++)
    {
        snprintf(words[i], sizeof(words[i]), "arg%d", i);
        many[i + 2] = words[i];
    }
    many[4002] = NULL;
    check(exited_with(run_capture(many, out, sizeof(out)), 0) && strcmp(out, "4002 arg3999\n") == 0,
          "exec with 4000 arguments");

    unsigned char r1[64] = { 0 }, r2[64] = { 0 };
    check(getentropy(r1, sizeof(r1)) == 0 && getentropy(r2, sizeof(r2)) == 0 && memcmp(r1, r2, sizeof(r1)) != 0,
          "getentropy: random bytes, different each time");

    // a #! script runs its interpreter with the one argument after it, the script and its arguments
    char *script[] = { "/tmp/script", "x", NULL };
    check(write_file("/tmp/script", "#!/bin/test  --argc \nignored\n") == 0 && chmod("/tmp/script", 0755) == 0
          && exited_with(run_capture(script, out, sizeof(out)), 0) && strcmp(out, "4 x\n") == 0,
          "#! script: /bin/test --argc /tmp/script x");
    unlink("/tmp/script");

    char *mkdir_p[] = { "/bin/mkdir", "-p", "/tmp/p1/p2/p3", NULL };
    check(exited_with(run_capture(mkdir_p, out, sizeof(out)), 0) && exited_with(run_capture(mkdir_p, out, sizeof(out)), 0)
          && stat("/tmp/p1/p2/p3", &st) == 0 && S_ISDIR(st.st_mode), "mkdir -p, twice");
    rmdir("/tmp/p1/p2/p3");
    rmdir("/tmp/p1/p2");
    rmdir("/tmp/p1");

    // GNU make runs its recipes with dash, and only when the target is out of date
    char *make[] = { "/bin/dash", "-c", "cd /tmp/mk && make SHELL=/bin/dash", NULL };
    mkdir("/tmp/mk", 0755);
    int made = write_file("/tmp/mk/Makefile", "out: in\n\tcat in > out\n\techo built $$((6 * 7))\n") == 0
               && write_file("/tmp/mk/in", "input\n") == 0
               && exited_with(run_capture(make, out, sizeof(out)), 0) && strstr(out, "built 42\n") != NULL
               && read_file("/tmp/mk/out", buf, sizeof(buf)) == 6 && strcmp(buf, "input\n") == 0;
    check(made && exited_with(run_capture(make, out, sizeof(out)), 0) && strstr(out, "up to date") != NULL,
          "make with dash: builds, then is up to date");
    unlink("/tmp/mk/out");
    unlink("/tmp/mk/in");
    unlink("/tmp/mk/Makefile");
    rmdir("/tmp/mk");
}

static void test_fuzz(void)
{
    char out[256];
    char *fuzz[] = { "/bin/fuzz", "64", "500", NULL };
    capture_uid = 1000; // the done-when of M20: an unprivileged user can't crash the system
    int status = run_capture(fuzz, out, sizeof(out));
    capture_uid = -1;
    check(exited_with(status, 0) && strncmp(out, "fuzz: 64 children", 17) == 0,
          "the kernel survives 32000 garbage system calls from an unprivileged user");
    printf("%s", out);
    // System V segments outlive the programs that made them, so the garbage calls' would look like a leak. An id is a number
    // that counts up, times 256, and the segment's place in the table (sysvshm.c)
    int gone = 0;
    for (int id = 1; id < 4096 * 256; id += (id & 255) == 128 ? 129 : 1)
    {
        struct shmid_ds ds;
        gone += shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_perm.uid == 1000 && shmctl(id, IPC_RMID, NULL) == 0;
    }
    printf("test: fuzz: %d shared memory segments removed\n", gone);
}

// M46a, make test-fuzz: the kernel that notes its coverage, for fuzzsecs= seconds
static void test_guided_fuzz(void)
{
    char line[512], secs[16] = "60", seed[24] = "", *at, *fuzz[] = { "/bin/fuzz", "-c", secs, NULL, NULL };
    if (access("/dev/kcov", F_OK) < 0)
    {
        printf("test: guided_fuzz: only in make test-fuzz's machine\n");
        return;
    }
    read_file("/proc/cmdline", line, sizeof(line));
    if ((at = strstr(line, "fuzzsecs=")) != NULL)
        sscanf(at, "fuzzsecs=%15[0-9]", secs);
    if ((at = strstr(line, "fuzzseed=")) != NULL && sscanf(at, "fuzzseed=%23[0-9]", seed) == 1)
        fuzz[3] = seed;
    pid_t pid = fork();
    if (pid == 0)
    {
        execv(fuzz[0], fuzz);
        _exit(127);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    check(exited_with(status, 0), "the kernel survives system calls chosen by what they reach");
}

// make test-powercut (M45c): --powercut writes, renames and removes files in /root/powercut until
// QEMU is killed; --powercheck, on the next boot, reads back everything left and removes it. Every word of
// file i is i: a block of another file's, given away before the cut had both sides on the disk, shows
static int powercut(bool check_only)
{
    char path[64], to[64];
    unsigned buf[1024];
    if (check_only)
    {
        int m = open("/root/powermark", O_RDONLY);
        unsigned mark = 0;
        if (m >= 0)
            read(m, &mark, sizeof(mark));
        close(m);
        unlink("/root/powermark");
        printf("powercheck: mark %u\n", mark); // the script compares it with the last one that was synced
        DIR *d = opendir("/root/powercut");
        if (d == NULL)
            return 1;
        int bad = 0, files = 0;
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
        {
            if (e->d_name[0] == '.')
                continue;
            snprintf(path, sizeof(path), "/root/powercut/%s", e->d_name);
            struct stat st;
            int fd = open(path, O_RDONLY);
            long total = 0, n;
            unsigned whose = 0;
            bool mixed = false;
            while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0)
            {
                whose = total == 0 ? buf[0] : whose;
                for (long k = 0; k < n / 4; k++)
                    mixed |= buf[k] != whose || whose % 64 != (unsigned)atoi(e->d_name + 1);
                total += n;
            }
            if (mixed)
                bad++, printf("powercheck: %s has another file's blocks\n", path);
            if (fd < 0 || fstat(fd, &st) != 0 || total != st.st_size)
                bad++, printf("powercheck: %s unreadable\n", path);
            close(fd);
            files++;
            if (unlink(path) != 0)
                bad++;
        }
        closedir(d);
        bad += rmdir("/root/powercut") != 0;
        printf("powercheck: %d files read back, %d problems\n", files, bad);
        return bad != 0;
    }
    mkdir("/root/powercut", 0755);
    printf("powercut: writing\n");
    struct timespec from, t;
    clock_gettime(CLOCK_MONOTONIC, &from);
    for (unsigned i = 0;; i++)
    {
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (i % 64 == 63 && t.tv_sec - from.tv_sec >= 2)
        {
            printf("powercut: %u files a second\n", i / (unsigned)(t.tv_sec - from.tv_sec));
            int m = open("/root/powermark", O_WRONLY | O_CREAT, 0600);
            pwrite(m, &i, sizeof(i), 0);
            if (fsync(m) == 0)
                printf("powercut: synced %u\n", i);
            close(m);
        }
        for (unsigned k = 0; k < 1024; k++)
            buf[k] = i;
        snprintf(path, sizeof(path), "/root/powercut/f%u", i % 64);
        snprintf(to, sizeof(to), "/root/powercut/g%u", i % 64);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        for (unsigned k = 0; fd >= 0 && k < 1 + i % 16; k++)
            write(fd, buf, sizeof(buf));
        close(fd);
        rename(path, to);
        if (i % 3 == 0)
            unlink(to);
    }
}

// descriptors a test group left open: programs started later inherit them (cmake died of one, M47b)
static uint64_t open_fds(void)
{
    uint64_t set = 0;
    for (int fd = 0; fd < 64; fd++)
        if (fcntl(fd, F_GETFD) >= 0)
            set |= 1ULL << fd;
    return set;
}

static void check_fds(const char *group, uint64_t before, long memory)
{
    usleep(20000); // threads that ended are freed at the next switch
    if (memory - mem_available() > 4096) // not a failure by itself: the kernel's heap grows; make test's second run tells
        printf("test: %s kept %ld kB\n", group, memory - mem_available());
    uint64_t extra = open_fds() & ~before;
    char what[96];
    snprintf(what, sizeof(what), "%s leaves no file descriptor open", group);
    check(extra == 0, what);
    if (extra != 0)
        printf("test: %s left fd %d open\n", group, __builtin_ctzll(extra));
}

#ifdef __x86_64__
#include "kvmtest.h"
#else
static void test_kvm(void) {} // no /dev/kvm on this cpu
#endif

static const char *only; // the groups to run, comma separated and without test_, or NULL for all

// ---- a long desktop session (make test-desktop): soak=SECONDS on the kernel's command line ----

struct soak_seen { long free_kb, wm_kb, panel_kb, processes; };

// every process whose parent is wm (or that wm's end would leave alone) but the shell and this one: the apps (the
// files started before this one is the desktop). What they are is counted in *all; sig is sent to the apps. The number of apps.
static int soak_apps(int sig, struct soak_seen *seen)
{
    int apps = 0, wm = getppid();
    DIR *d = opendir("/proc");
    for (struct dirent *e; d && (e = readdir(d));)
    {
        char path[300], text[512];
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        snprintf(path, sizeof(path), "/proc/%s/status", e->d_name);
        if (read_file(path, text, sizeof(text)) <= 0 || strstr(text, "\nState:\tZ") != NULL) // init collects the ended ones; here nobody does
            continue;
        const char *parent = strstr(text, "\nPPid:\t"), *rss = strstr(text, "\nVmRSS:\t"), *uid = strstr(text, "\nUid:\t");
        long kb = rss ? atol(rss + 8) : 0;
        int pid = atoi(e->d_name);
        seen->processes++;
        if (pid == wm)
            seen->wm_kb = kb;
        else if (strncmp(text, "Name:\tpanel\n", 12) == 0)
            seen->panel_kb = kb;
        else if (pid != getpid() && strncmp(text, "Name:\time\n", 10) != 0
                 && !(strncmp(text, "Name:\tfiles\n", 12) == 0 && pid < getpid()) && parent && uid && atoi(uid + 6) == (int)getuid()
                 && atoi(parent + 7) != getpid())
        {
            apps++;
            if (sig == SIGTERM) // it did not close when it was asked to
                printf("test: soak: ending %.*s\n", (int)strcspn(text + 6, "\n"), text + 6);
            if (sig)
                kill(pid, sig);
        }
    }
    if (d)
        closedir(d);
    return apps;
}

static unsigned soak_seed;
static int soak_rnd(int n)
{
    soak_seed = soak_seed * 1103515245 + 12345;
    return (int)((soak_seed >> 16 & 0x7FFF) % (unsigned)n);
}

static void soak_super(int key)
{
    lock_key(125, 1);
    lock_tap(key);
    lock_key(125, 0);
}

// one thing a user might do; the panel and the dock are left alone (log out, shut down)
static void soak_act(int w, int h, bool careful)
{
    static const int arrows[] = { 103, 105, 106, 108 }, commands[] = { 46, 47, 45, 44, 21, 30, 33, 35, 49 }; // Ctrl C V X Z Y A F H N
    int x = 10 + soak_rnd(w - 20), y = 40 + soak_rnd(h - 130), what = soak_rnd(careful ? 5 : 16);
    switch (what)
    {
    case 0: case 1: soak_super(arrows[soak_rnd(12) ? soak_rnd(3) : 3]); break; // down hides windows: seldom
    case 2: // Alt+Tab
        lock_key(56, 1);
        lock_tap(15);
        lock_key(56, 0);
        break;
    case 3: case 4: // the wheel
    {
        struct sys_input_event e[2] = { { .type = 2, .code = 8, .value = soak_rnd(2) ? 3 : -3 }, { .type = 0 } };
        dnd_abs(x, y);
        write(lock_input, e, sizeof(e));
        break;
    }
    case 5: case 6: case 7: // a click, some of them double, some with the right button
    {
        int button = 0x110 + (soak_rnd(6) == 0);
        dnd_abs(x, y);
        for (int i = soak_rnd(4) == 0 ? 2 : 1; i > 0; i--)
            lock_tap(button);
        break;
    }
    case 8: case 9: // a drag: windows move and resize, text is selected, files are dragged
        dnd_abs(x, y);
        lock_key(0x110, 1);
        for (int i = 0; i < 5; i++)
        {
            x += soak_rnd(200) - 100, y += soak_rnd(160) - 80;
            dnd_abs(x < 0 ? 0 : x >= w ? w - 1 : x, y < 40 ? 40 : y >= h ? h - 1 : y);
            usleep(15000);
        }
        lock_key(0x110, 0);
        break;
    case 10: // Ctrl and a letter
        lock_key(29, 1);
        lock_tap(commands[soak_rnd(9)]);
        lock_key(29, 0);
        break;
    case 11: lock_tap(soak_rnd(40) ? 1 : 99); break; // Escape, now and then a screenshot
    case 12: lock_tap((int[]){ 28, 15, 14, 111, 102, 107, 104, 109 }[soak_rnd(8)]); break;
    default: // some letters, a space, a digit
        for (int i = 1 + soak_rnd(8); i > 0; i--)
            lock_tap(soak_rnd(6) ? 16 + soak_rnd(10) : soak_rnd(2) ? 57 : 2 + soak_rnd(10));
    }
}

static long soak_free(void)
{
    char text[256] = "";
    read_file("/proc/meminfo", text, sizeof(text));
    char *at = strstr(text, "MemFree:");
    return at ? atol(at + 8) : 0;
}

// test --soak SECONDS SEED, run by wm beside the panel, as the user: opens apps, works in them at random, closes
// them, round after round. Says what wm, the panel and the system use; ends wm when the time is up.
static int soak_client(int seconds, unsigned seed)
{
    static const char *const apps[] = { "term", "files soak", "edit soak/a.txt soak/b.c", "view soak/a.png", "calc", "calendar", "settings", "logs",
                                        "diskuse", "archive", "paint", "search", "store", "disks", "taskman", "netsurf-fb" };
    enum { APPS = sizeof(apps) / sizeof(apps[0]), ROUNDS = 20000 };
    static struct soak_seen seen[ROUNDS];
    uint32_t screen[4] = { 1280, 800 };
    int info = open("/dev/fbinfo", O_RDONLY), n = 0, stubborn = 0, wm = getppid();
    if (info >= 0)
        read(info, screen, sizeof(screen)), close(info);
    lock_input = open("/dev/input", O_WRONLY | O_CLOEXEC); // here: a change of its owner ends what was open
    soak_seed = seed;
    sleep(3);
    time_t start = time(NULL), said = start;
    for (; time(NULL) - start < seconds && n < ROUNDS && getppid() == wm; n++)
    {
        works("rm -rf soak .trash screenshot-* /tmp/screenshot-*; mkdir -p soak/deep; cp /usr/share/images/gradient.png soak/a.png; cp soak/a.png soak/b.png;"
              "i=0; while [ $i -lt 60 ]; do echo \"line $i of a text that is long enough to need more than one row in the editor when its window is half the screen\"; i=$((i+1)); done > soak/a.txt;"
              "echo 'int main(void) { return 0; } // C' > soak/b.c");
        bool careful = false;
        for (int i = 1 + soak_rnd(4); i > 0; i--)
        {
            int a = soak_rnd(APPS);
            careful |= strcmp(apps[a], "taskman") == 0; // no clicks: it could end this test
            wm_spawn(apps[a]);
            usleep(300000);
        }
        usleep(1200000);
        for (int i = 30 + soak_rnd(40); i > 0 && getppid() == wm; i--)
        {
            soak_act((int)screen[0], (int)screen[1], careful);
            usleep(20000 + soak_rnd(60000));
        }
        struct soak_seen none = { 0 };
        lock_key(56, 1); // Alt+Tab: the last click may have given the keys to the desktop, which Alt+F4 leaves
        lock_tap(15);
        lock_key(56, 0);
        for (int i = 0; i < 12 && soak_apps(0, &none) > 0; i++) // Alt+F4, also to what asks about unsaved text
        {
            lock_tap(1);
            lock_key(56, 1);
            lock_tap(62);
            lock_key(56, 0);
            usleep(300000);
        }
        if (soak_apps(SIGTERM, &none) > 0)
            stubborn++, usleep(1000000);
        for (int i = 0; i < 30 && soak_apps(i > 10 ? SIGKILL : 0, &none) > 0; i++)
            usleep(200000);
        usleep(300000);
        soak_apps(0, &seen[n]);
        seen[n].free_kb = soak_free();
        if (time(NULL) - said >= 300 || n == 0)
        {
            said = time(NULL);
            printf("test: soak: %ld s, round %d: %ld KB free, wm %ld, panel %ld, %ld processes\n", (long)(said - start), n + 1, seen[n].free_kb,
                   seen[n].wm_kb, seen[n].panel_kb, seen[n].processes);
            fflush(stdout);
        }
    }
    bool alive = getppid() == wm;
    struct soak_seen was = { 0 }, is = { 0 }; // the second quarter of the rounds and the last one: the first fills the caches
    int q = n / 4;
    for (int i = 0; i < q; i++)
    {
        struct soak_seen *a = &seen[q + i], *b = &seen[n - q + i];
        was.free_kb += a->free_kb, was.wm_kb += a->wm_kb, was.panel_kb += a->panel_kb, was.processes += a->processes;
        is.free_kb += b->free_kb, is.wm_kb += b->wm_kb, is.panel_kb += b->panel_kb, is.processes += b->processes;
    }
    q = q ? q : 1;
    printf("test: soak: %d rounds, %d with an app that had to be ended; from the second quarter to the last: free %ld -> %ld KB, wm %ld -> %ld, panel %ld -> %ld, processes %ld -> %ld\n",
           n, stubborn, was.free_kb / q, is.free_kb / q, was.wm_kb / q, is.wm_kb / q, was.panel_kb / q, is.panel_kb / q, was.processes / q, is.processes / q);
    check(alive, "soak: the window server lived through it");
    check((was.free_kb - is.free_kb) / q < 8192 && (is.wm_kb - was.wm_kb) / q < 1024 && (is.panel_kb - was.panel_kb) / q < 1024
          && is.processes / q <= was.processes / q + 1, "soak: memory and processes stay level");
    fflush(stdout);
    if (alive)
        kill(wm, SIGTERM);
    return failures;
}

static void test_soak(void)
{
    static const char *const devices[] = { "/dev/fb0", "/dev/fbmode", "/dev/fbcursor", "/dev/input" };
    char cmdline[512] = "", seconds[16], seed[16];
    read_file("/proc/cmdline", cmdline, sizeof(cmdline));
    char *at = strstr(cmdline, " soak="), *port = strstr(cmdline, "fwport=");
    struct passwd *pw = getpwnam("user");
    if (at == NULL || pw == NULL)
        return;
    snprintf(seconds, sizeof(seconds), "%d", atoi(at + 6));
    snprintf(seed, sizeof(seed), "%d", port ? atoi(port + 7) : 1); // each machine of test-late.sh does other things
    for (int i = 0; i < 4; i++)
        chown(devices[i], pw->pw_uid, pw->pw_gid);
    long login = session_open(pw);
    int pid = fork(), status = -1;
    if (pid == 0)
    {
        session_become(pw, login);
        char *argv[] = { "/bin/wm", "/bin/panel", "+", "/bin/files", "--desktop", "+", "/bin/ime", "+", "/bin/test", "--soak", seconds, seed, NULL };
        execv(argv[0], argv);
        _exit(127);
    }
    waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "soak: the session ran until it was told to end");
    session_signal(login, SIGKILL);
    session_close(pw->pw_uid, login);
    for (int i = 0; i < 4; i++)
        chown(devices[i], 0, 0);
}

static bool wanted(const char *group)
{
    size_t len = strlen(group + 5);
    for (const char *at = only; at != NULL; at = strchr(at, ',') != NULL ? strchr(at, ',') + 1 : NULL)
        if (strncmp(at, group + 5, len) == 0 && (at[len] == ',' || at[len] == '\0'))
            return true;
    return only == NULL;
}

#define GROUP(fn) do { if (!wanted(#fn)) break; uint64_t fds_ = open_fds(); long mem_ = mem_available(); fn(); check_fds(#fn, fds_, mem_); } while (0)

int main(int argc, char **argv)
{
    if (argc == 2 && (strcmp(argv[1], "--powercut") == 0 || strcmp(argv[1], "--powercheck") == 0))
        return powercut(strcmp(argv[1], "--powercheck") == 0);
    if (argc == 3 && strcmp(argv[1], "--getenv") == 0)
    {
        const char *value = getenv(argv[2]);
        printf("%s\n", value != NULL ? value : "(unset)");
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--fd") == 0) // for the close-on-exec checks
    {
        struct stat st;
        printf("%s\n", fstat(atoi(argv[2]), &st) == 0 ? "open" : "closed");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--svc-echo") == 0) // a socket-activated service for test_vsvc
    {
        int c = accept(3, NULL, NULL);
        if (c < 0 || getenv("LISTEN_FDS") == NULL)
            return 1;
        write(c, "socket-activated\n", 17);
        close(c);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--files-seen") == 0) // test_app_updates: is this there for the program
        return access(argv[2], F_OK) == 0 ? 0 : 1;
    if (argc == 3 && strcmp(argv[1], "--files-probe") == 0)
        return files_probe(argv[0], argv[2]);
    if (argc == 2 && strcmp(argv[1], "--socket") == 0) // test_app_updates: may this program open a socket
        return socket(AF_INET, SOCK_STREAM, 0) >= 0 ? 0 : 1;
    if (argc > 2 && strcmp(argv[1], "draw") == 0) // test_sandbox: in mutool's place for view; as many pages as things refused
    {
        int fd = open("/etc/passwd", O_RDONLY), no = 0;
        no += fd >= 0; // the one that must work
        no += open("/tmp/view-wrote", O_WRONLY | O_CREAT, 0600) < 0;
        no += open("/tmp/t.pdf", O_RDWR) < 0;
        no += unlink("/tmp/t.pdf") < 0;
        no += socket(AF_INET, SOCK_STREAM, 0) < 0;
        no += fork() < 0;
        no += kill(getppid(), 0) < 0;
        printf("id=\"page%d\"", no);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--crash") == 0) // test_desktop_agents: a program that crashes
        crash_outer();
    if (argc == 2 && strcmp(argv[1], "--late") == 0) // make test-late: the slow groups, or testonly='s
    {
        static char cmdline[512];
        read_file("/proc/cmdline", cmdline, sizeof(cmdline));
        char *names = strstr(cmdline, "testonly=");
        if (names != NULL)
            names[strcspn(names, " \n")] = '\0';
        only = names != NULL ? names + 9 : "userland,ptrace,sigchld,partitions,firewall,nat,limits,xattr,remote_login,sandbox,vsvc,session_items,desktop_agents,search_backup,bundles,velimg,app_updates,logins,build_tools";
        unlink("/tmp/build-tools-tested");
    }
    if (argc == 2 && strcmp(argv[1], "--pty-child") == 0)
        return pty_child();
    if (argc == 3 && strcmp(argv[1], "--wm-client") == 0)
        return wm_client(atoi(argv[2]));
    if (argc == 2 && strcmp(argv[1], "--plurals") == 0)
    {
        for (int i = 0; i < 3; i++)
            printf(vui_trn("Save changes to %d file?", "Save changes to %d files?", "125"[i] - '0'), "125"[i] - '0'), fputs(i < 2 ? "|" : "\n", stdout);
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "--soak") == 0)
        return soak_client(atoi(argv[2]), (unsigned)atoi(argv[3]));
    if (argc == 2 && strcmp(argv[1], "--wm-mode") == 0)
        return wm_mode_client();
    if (argc == 2 && strcmp(argv[1], "--autostarted") == 0)
    {
        close(creat("/tmp/autostarted", 0600));
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--wm-conf") == 0)
        return wm_conf_client(0x123456);
    if (argc == 2 && strcmp(argv[1], "--wm-pic") == 0)
        return wm_conf_client(0x654321);
    if (argc == 2 && strcmp(argv[1], "--wm-idle") == 0)
        return wm_idle_client();
    if (argc == 2 && strcmp(argv[1], "--wm-desktop") == 0)
        return wm_desktop_client();
    if (argc == 2 && strcmp(argv[1], "--wm-desk") == 0)
        return wm_desk_program();
    if (argc == 2 && strcmp(argv[1], "--wm-desk-seen") == 0)
        return wm_desk_seen();
    if (argc == 5 && strcmp(argv[1], "--notify") == 0) // TITLE TEXT COMMAND: for the panel's selftest and test_app_updates
        return vel_notify(argv[2], argv[3], NOTIFY_NORMAL, argv[4]) < 0;
    if (argc >= 2 && strcmp(argv[1], "--activity") == 0) // [SECONDS]: for the panel's selftest, one that changes, for two seconds
    {
        struct activity_msg m = { .nlines = 1, .line = { { .label = "First", .value = "soon" }, { .label = "Second", .value = "later" } } };
        int fd = vel_activity(-1, &m);
        usleep(200000);
        m.nlines = 2, m.line[0].from = time(NULL), m.line[0].until = time(NULL) + 5399;
        fd = vel_activity(fd, &m);
        sleep(argc > 2 ? atoi(argv[2]) : 2);
        return fd < 0;
    }
    if (argc == 2 && strcmp(argv[1], "--wm-banner") == 0)
        return wm_banner_client();
    if (argc == 2 && strcmp(argv[1], "--wm-toolbar") == 0)
        return wm_toolbar_client();
    if (argc == 2 && strcmp(argv[1], "--wm-dnd") == 0)
        return wm_dnd_client();
    if (argc == 2 && strcmp(argv[1], "--qt-panel") == 0)
        return qt_panel_client();
    if (argc == 2 && strcmp(argv[1], "--wm-ime") == 0)
        return wm_ime_client();
    if (argc == 2 && strcmp(argv[1], "--wm-lock") == 0)
        return wm_lock_client();
    if (argc == 2 && strcmp(argv[1], "--wm-two") == 0)
        return wm_two_client();
    if (argc == 2 && strcmp(argv[1], "--wm-browser") == 0)
        return wm_browser_client();
    if (argc == 2 && strncmp(argv[1], "--wm-child", 10) == 0)
        return wm_child(argv[1][10] != '\0');
    if (argc == 2 && strcmp(argv[1], "--wm-menu") == 0)
        return wm_menu_client();
    if (argc == 2 && strcmp(argv[1], "--wm-kill") == 0)
        return wm_kill_client();
    if (argc == 2 && strcmp(argv[1], "--wm-zone") == 0)
        return wm_zone_client();
    if (argc == 2 && strcmp(argv[1], "--wm-zone-child") == 0) // only TZ: no window
    {
        char hour[8];
        snprintf(hour, sizeof(hour), "%d", zone_hour());
        return write_file("/tmp/zone-child", hour) != 0;
    }
    if (argc == 2 && strcmp(argv[1], "--wm-spawn") == 0)
        return wm_spawn_client();
    if (argc == 3 && strcmp(argv[1], "--wm-touch") == 0)
        return close(open(argv[2], O_CREAT | O_WRONLY, 0644)) != 0;
    if (argc == 2 && strcmp(argv[1], "--wm-victim") == 0)
        return wm_victim_client();
    if (argc == 2 && strcmp(argv[1], "--wm-max") == 0)
        return wm_max_client();
    if (argc == 2 && strcmp(argv[1], "--wm-reader") == 0)
        return reader_client();
    if (argc == 2 && strcmp(argv[1], "--vui-client") == 0)
        return vui_client();
    if (argc >= 2 && strcmp(argv[1], "--argc") == 0)
    {
        printf("%d %s\n", argc, argv[argc - 1]);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--addresses") == 0) // for the ASLR check
    {
        int local;
        void *m = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        printf("%lx %lx %lx\n", (unsigned long)&local, (unsigned long)m, (unsigned long)RAW1(SYS_BRK, 0));
        return 0;
    }

    GROUP(test_exec);
    GROUP(test_soak);
    GROUP(test_fork);
    GROUP(test_pipes);
    GROUP(test_files);
    GROUP(test_users);
    GROUP(test_disk);
    GROUP(test_devices);
    GROUP(test_graphics);
    GROUP(test_browser);
    GROUP(test_qt);
    GROUP(test_audio);
    GROUP(test_soundd);
    GROUP(test_png);
    GROUP(test_trash);
    GROUP(test_signals);
    GROUP(test_signal_handlers);
    GROUP(test_jobs);
    GROUP(test_fault_handlers);
    GROUP(test_memory);
    GROUP(test_mprotect);
    GROUP(test_time);
    GROUP(test_threads);
    GROUP(test_links);
    GROUP(test_pty);
    GROUP(test_unix);
    GROUP(test_services);
    GROUP(test_net);
    GROUP(test_shell);
    GROUP(test_ports);
    GROUP(test_vpkg);
    GROUP(test_vpkg_base);
    GROUP(test_vupdate_fetch);
    GROUP(test_print);
    GROUP(test_key_revocation);
    GROUP(test_cli_ports);
    GROUP(test_python);
    GROUP(test_php);
    GROUP(test_vupdate);
    GROUP(test_posix);
    GROUP(test_posix_gaps);
    GROUP(test_shared_memory);
    GROUP(test_memory_pressure);
    GROUP(test_userland);
    GROUP(test_ptrace);
    GROUP(test_gdb);
    GROUP(test_sigwait);
    GROUP(test_qemu);
    GROUP(test_swap);
    GROUP(test_linux);
    GROUP(test_nofollow);
    GROUP(test_usb_net);
    GROUP(test_limits);
    GROUP(test_sigchld);
    GROUP(test_partitions);
    GROUP(test_trim);
    GROUP(test_fuse);
    GROUP(test_shares);
    GROUP(test_store);
    GROUP(test_efi);
    GROUP(test_disk_apps);
    GROUP(test_firewall);
    GROUP(test_nat);
    GROUP(test_kvm);
    GROUP(test_xattr);
    GROUP(test_net_load);
    GROUP(test_cluster);
    GROUP(test_remote_login);
    GROUP(test_settings);
    GROUP(test_sandbox);
    GROUP(test_media);
    GROUP(test_vsvc);
    GROUP(test_session_items);
    GROUP(test_desktop_agents);
    GROUP(test_search_backup);
    GROUP(test_bundles);
    GROUP(test_velimg);
    GROUP(test_app_updates);
    GROUP(test_logins);
    GROUP(test_web_server);
    GROUP(test_containers);
    GROUP(test_databases);
    GROUP(test_media_ports);
    GROUP(test_build_tools);
    GROUP(test_fuzz);
    GROUP(test_guided_fuzz);

    while (waitpid(-1, NULL, WNOHANG) > 0) // children another program left us (a daemon's first fork exits): zombies keep page tables
        ;
    printf("test: %d failure(s)\n", failures);
    return failures;
}
