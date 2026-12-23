// make test-linux (M50a): built with the build machine's own C compiler against glibc, once dynamic and once static
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(x) do { if (!(x)) { printf("linux: line %d: %s (errno %d)\n", __LINE__, #x, errno); bad++; } } while (0)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static long sum;
static __thread long mine;

static void *adder(void *arg)
{
    for (int i = 0; i < 10000; i++)
    {
        pthread_mutex_lock(&lock);
        sum += (long)arg;
        mine++;
        pthread_mutex_unlock(&lock);
    }
    return (void *)mine;
}

static int cleaned;
static void clean(void *arg) { cleaned = *(int *)arg; }
static void *sleeper(void *arg)
{
    pthread_cleanup_push(clean, arg);
    for (;;)
        sleep(100);
    pthread_cleanup_pop(0);
}

static char alt[65536];
static sigjmp_buf back;
static volatile int on_alt, got;
static void segv(int sig, siginfo_t *si, void *uc)
{
    (void)sig, (void)uc;
    char here;
    on_alt = &here > alt && &here < alt + sizeof(alt) && si->si_addr == (void *)16;
    siglongjmp(back, 1);
}
static void count(int sig) { got += sig; }

int main(int argc, char **argv)
{
    (void)argc;
    struct utsname u;
    CHECK(uname(&u) == 0 && strcmp(u.sysname, "Linux") == 0);

    pthread_t t[8];
    long total = 0;
    void *r;
    for (long i = 0; i < 8; i++)
        CHECK(pthread_create(&t[i], NULL, adder, (void *)(i + 1)) == 0);
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], &r), total += (long)r;
    CHECK(sum == 360000 && total == 80000);

    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 50000000;
    if (until.tv_nsec >= 1000000000)
        until.tv_sec++, until.tv_nsec -= 1000000000;
    pthread_mutex_lock(&lock);
    CHECK(pthread_cond_timedwait(&cond, &lock, &until) == ETIMEDOUT);
    pthread_mutex_unlock(&lock);

    int want = 7;
    pthread_create(&t[0], NULL, sleeper, &want);
    usleep(20000);
    CHECK(pthread_cancel(t[0]) == 0 && pthread_join(t[0], &r) == 0 && r == PTHREAD_CANCELED && cleaned == 7);

    stack_t ss = { .ss_sp = alt, .ss_size = sizeof(alt) };
    struct sigaction sa = { .sa_sigaction = segv, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    CHECK(sigaltstack(&ss, NULL) == 0 && sigaction(SIGSEGV, &sa, NULL) == 0);
    if (sigsetjmp(back, 1) == 0)
        *(volatile int *)16 = 1;
    CHECK(on_alt);

    // a blocked signal waits for sigsuspend and for pselect's mask; the mask is back afterwards
    sigset_t block, none, now;
    sigemptyset(&none);
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    signal(SIGUSR1, count);
    sigprocmask(SIG_BLOCK, &block, NULL);
    raise(SIGUSR1);
    CHECK(got == 0);
    CHECK(sigsuspend(&none) == -1 && errno == EINTR && got == SIGUSR1);
    raise(SIGUSR1);
    CHECK(pselect(0, NULL, NULL, NULL, &(struct timespec){ 5, 0 }, &none) == -1 && errno == EINTR && got == 2 * SIGUSR1);
    sigprocmask(SIG_SETMASK, NULL, &now);
    CHECK(sigismember(&now, SIGUSR1) == 1);

    int status = 0;
    pid_t pid;
    char *args[] = { "sh", "-c", "exit 5", NULL };
    CHECK(posix_spawn(&pid, "/no/such/program", NULL, NULL, args, environ) == ENOENT);
    CHECK(posix_spawn(&pid, "/bin/sh", NULL, NULL, args, environ) == 0 && waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 5);
    FILE *p = popen("echo from $0 | tr a-z A-Z", "r");
    char line[64] = "";
    CHECK(p != NULL && fgets(line, sizeof(line), p) != NULL && strcmp(line, "FROM SH\n") == 0 && pclose(p) == 0);

    // paths: Linux's own tree first, then VEL OS's; the *at calls
    struct stat a, b;
    CHECK(stat("/test/check.py", &a) == 0 && S_ISREG(a.st_mode) && a.st_size > 100);
    int dir = open("/test", O_RDONLY | O_DIRECTORY);
    CHECK(fstatat(dir, "check.py", &b, 0) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev);
    CHECK(fstatat(dir, "", &b, AT_EMPTY_PATH) == 0 && S_ISDIR(b.st_mode));
    CHECK(fchdir(dir) == 0 && getcwd(line, sizeof(line)) != NULL && strcmp(line, "/test") == 0);
    CHECK(chdir("..") == 0 && getcwd(line, sizeof(line)) != NULL && strcmp(line, "/") == 0);
    CHECK(access("/bin/taskman", X_OK) == 0); // VEL OS's
    CHECK(openat(9999, "x", O_RDONLY) == -1 && errno == EBADF && open((char *)16, O_RDONLY) == -1 && errno == EFAULT);
    int seen = 0;
    DIR *d = fdopendir(dir);
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;)
        seen += strcmp(e->d_name, "check.py") == 0 || strcmp(e->d_name, "check") == 0;
    CHECK(seen == 2);
    ssize_t n = readlink("/proc/self/exe", line, sizeof(line) - 1);
    CHECK(n > 0 && (line[n] = '\0', strncmp(line, "/test/check", 11) == 0));

    int fd = open("/tmp/linux-file", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
    CHECK(fd >= 0 && write(fd, "abcdef", 6) == 6 && fchmod(fd, 0600) == 0 && fstat(fd, &a) == 0 && (a.st_mode & 07777) == 0600);
    char *m = mmap(NULL, 6, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(m != MAP_FAILED && (m[0] = 'X', munmap(m, 6)) == 0 && pread(fd, line, 6, 0) == 6 && line[0] == 'X');
    CHECK(rename("/tmp/linux-file", "/tmp/linux-file2") == 0 && unlink("/tmp/linux-file2") == 0);

    int master = posix_openpt(O_RDWR | O_NOCTTY);
    struct termios tm;
    CHECK(master >= 0 && tcgetattr(master, &tm) == 0 && (tm.c_lflag & ICANON));
    cfmakeraw(&tm);
    CHECK(tcsetattr(master, TCSANOW, &tm) == 0 && tcgetattr(master, &tm) == 0 && !(tm.c_lflag & ICANON) && tm.c_cc[VMIN] == 1);

    // realloc of a big block, whose mremap fails; a big stack
    char *big = malloc(1 << 20);
    memset(big, 5, 1 << 20);
    big = realloc(big, 8 << 20);
    CHECK(big != NULL && big[(1 << 20) - 1] == 5);
    printf("linux: %s: %d failed\n", argv[0], bad);
    return bad != 0;
}
