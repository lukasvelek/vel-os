// make test-linux (M50a): built with the build machine's own C compiler against glibc, once dynamic and once static, and
// the same for 32 bits (M50b) if it can
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <stdbool.h>
#include <stddef.h>
#include <sched.h>
#include <ucontext.h>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(x) do { if (!(x)) { printf("linux: line %d: %s (errno %d)\n", __LINE__, #x, errno); bad++; } } while (0)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static long sum;
static __thread long mine;

static volatile sig_atomic_t alarms;
static void on_alarm(int sig)
{
    (void)sig;
    alarms++;
}

// M50c: what desktop programs lean on: sealed memory to share, and timers
static void check_desktop(void)
{
    int fd = memfd_create("check", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && ftruncate(fd, 8192) == 0);
    char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(m != MAP_FAILED && (m[5000] = 'S', fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE)) == -1 && errno == EBUSY);
    munmap(m, 8192);
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) == 0 && fcntl(fd, F_GET_SEALS) == (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE));
    CHECK(ftruncate(fd, 0) == -1 && errno == EPERM && ftruncate(fd, 16384) == -1 && write(fd, "x", 1) == -1 && errno == EPERM);
    CHECK(mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM);
    m = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(m != MAP_FAILED && m[5000] == 'S' && mprotect(m, 8192, PROT_READ | PROT_WRITE) == -1);
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL) == 0 && fcntl(fd, F_ADD_SEALS, F_SEAL_GROW) == -1 && errno == EPERM);
    close(fd);
    fd = shm_open("/check", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && shm_unlink("/check") == 0);
    close(fd);

    struct itimerspec soon = { { 0, 0 }, { 0, 20000000 } }, left;
    uint64_t times = 0;
    int t = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct pollfd p = { t, POLLIN, 0 };
    CHECK(timerfd_settime(t, 0, &soon, NULL) == 0 && poll(&p, 1, 2000) == 1 && read(t, &times, 8) == 8 && times == 1);
    close(t);

    signal(SIGALRM, on_alarm);
    struct itimerval every = { { 0, 10000 }, { 0, 10000 } }, was;
    CHECK(setitimer(ITIMER_REAL, &every, NULL) == 0);
    while (alarms < 3)
        usleep(1000);
    every = (struct itimerval){ 0 };
    CHECK(setitimer(ITIMER_REAL, &every, &was) == 0 && was.it_interval.tv_usec == 10000 && alarm(100) == 0 && alarm(0) == 100);
    timer_t timer;
    alarms = 0;
    CHECK(timer_create(CLOCK_REALTIME, NULL, &timer) == 0 && timer_settime(timer, 0, &soon, NULL) == 0);
    while (alarms < 1)
        usleep(1000);
    CHECK(timer_gettime(timer, &left) == 0 && left.it_value.tv_nsec == 0 && timer_delete(timer) == 0 && timer_delete(timer) == -1);

    CHECK(mkdir("/proc", 0755) == -1 && errno == EEXIST);
}

// M50b: the calls whose structures differ between 32 and 64 bits
static void check_structures(void)
{
    int pair[2], pipefd[2], got_fd = -1;
    char text[32] = "", control[CMSG_SPACE(sizeof(int)) + CMSG_SPACE(64)];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && pipe(pipefd) == 0);
    struct iovec iov[2] = { { "one ", 4 }, { "two", 3 } };
    struct msghdr m = { .msg_iov = iov, .msg_iovlen = 2, .msg_control = control, .msg_controllen = CMSG_SPACE(sizeof(int)) };
    memset(control, 0, sizeof(control));
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pipefd[1], sizeof(int));
    CHECK(sendmsg(pair[0], &m, 0) == 7);
    memset(control, 0, sizeof(control));
    iov[0] = (struct iovec){ text, 3 }, iov[1] = (struct iovec){ text + 3, 20 };
    m = (struct msghdr){ .msg_iov = iov, .msg_iovlen = 2, .msg_control = control, .msg_controllen = sizeof(control) };
    CHECK(recvmsg(pair[1], &m, 0) == 7 && strcmp(text, "one two") == 0);
    c = CMSG_FIRSTHDR(&m);
    CHECK(c != NULL && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)) && CMSG_NXTHDR(&m, c) == NULL);
    if (c != NULL)
        memcpy(&got_fd, CMSG_DATA(c), sizeof(int));
    CHECK(write(got_fd, "p", 1) == 1 && read(pipefd[0], text, 1) == 1 && text[0] == 'p');
    fd_set set;
    FD_ZERO(&set);
    FD_SET(pair[1], &set);
    struct timeval wait = { 0, 10000 };
    CHECK(select(pair[1] + 1, &set, NULL, NULL, &wait) == 0 && write(pair[0], "x", 1) == 1);
    FD_SET(pair[1], &set);
    CHECK(select(pair[1] + 1, &set, NULL, NULL, NULL) == 1 && FD_ISSET(pair[1], &set));

    int fd = open("/tmp/linux-large", O_RDWR | O_CREAT | O_TRUNC | O_LARGEFILE, 0600);
    struct stat64 st;
    CHECK(lseek64(fd, 5LL << 30, SEEK_SET) == 5LL << 30 && lseek64(fd, -1, SEEK_CUR) == (5LL << 30) - 1 && lseek64(fd, 0, SEEK_SET) == 0);
    CHECK(pwrite64(fd, "abcd", 4, 4096) == 4 && preadv(fd, iov, 2, 4097) == 3 && text[0] == 'b' && fstat64(fd, &st) == 0 && st.st_size == 4100 && st.st_nlink == 1);
    CHECK(ftruncate64(fd, 10000) == 0 && stat64("/tmp/linux-large", &st) == 0 && st.st_size == 10000 && st.st_uid == getuid() && time(NULL) - st.st_mtime < 100);
    struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 100, .l_len = 10 };
    CHECK(fcntl(fd, F_SETLK, &lock) == 0);
    pid_t pid = fork();
    int status = 0;
    if (pid == 0)
    {
        struct flock theirs = { .l_type = F_RDLCK, .l_whence = SEEK_SET };
        _exit(fcntl(fd, F_GETLK, &theirs) == 0 && theirs.l_type == F_WRLCK && theirs.l_start == 100 && theirs.l_len == 10 && theirs.l_pid == getppid() ? 0 : 1);
    }
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    int again = open("/tmp/linux-large", O_RDWR);
    CHECK(flock(fd, LOCK_EX) == 0 && flock(again, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK && flock(fd, LOCK_UN) == 0 && flock(again, LOCK_EX | LOCK_NB) == 0 && close(again) == 0);
    CHECK(unlink("/tmp/linux-large") == 0);

    // a datagram from and into several pieces is still one
    int in = socket(AF_INET, SOCK_DGRAM, 0), out = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t size = sizeof(to);
    CHECK(bind(in, (struct sockaddr *)&to, size) == 0 && getsockname(in, (struct sockaddr *)&to, &size) == 0);
    iov[0] = (struct iovec){ "one ", 4 }, iov[1] = (struct iovec){ "two", 3 };
    m = (struct msghdr){ .msg_name = &to, .msg_namelen = size, .msg_iov = iov, .msg_iovlen = 2 };
    CHECK(sendmsg(out, &m, 0) == 7);
    memset(text, 0, sizeof(text));
    iov[0] = (struct iovec){ text, 3 }, iov[1] = (struct iovec){ text + 3, 20 };
    m = (struct msghdr){ .msg_iov = iov, .msg_iovlen = 2 };
    CHECK(recvmsg(in, &m, 0) == 7 && strcmp(text, "one two") == 0);
    int on = 1;
    CHECK(setsockopt(out, IPPROTO_IP, IP_RECVERR, &on, sizeof(on)) == 0); // glibc looks no name up without it
    close(in), close(out);
    int ends[2], pidfd = 0;
    size = sizeof(pidfd);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0);
    CHECK(getsockopt(ends[0], SOL_SOCKET, 77, &pidfd, &size) < 0 || pidfd > 2); // SO_PEERPIDFD: dbus-daemon closes what it gets
    close(ends[0]), close(ends[1]);

    struct rlimit files;
    struct statfs fs;
    struct sysinfo info;
    CHECK(getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur >= 256 && files.rlim_max >= files.rlim_cur);
    CHECK(statfs("/", &fs) == 0 && fs.f_bsize >= 512 && fs.f_blocks > 1000 && fs.f_namelen >= 60);
    CHECK(sysinfo(&info) == 0 && (unsigned long long)info.totalram * info.mem_unit > 100 << 20);
    int id = shmget(IPC_PRIVATE, 8192, IPC_CREAT | 0600);
    char *shared = shmat(id, NULL, 0);
    struct shmid_ds ds;
    CHECK(id >= 0 && shared != (char *)-1 && (shared[8191] = 1) && shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_segsz == 8192);
    CHECK(shmdt(shared) == 0 && shmctl(id, IPC_RMID, NULL) == 0);
    close(fd), close(got_fd), close(pair[0]), close(pair[1]), close(pipefd[0]), close(pipefd[1]);
}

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

// locks whose word is the owner's thread id (FUTEX_LOCK_PI), which Swift's libdispatch waits on
static pthread_mutex_t pi;
static uint32_t word;
static long futex_pi(int op, const struct timespec *until) { return syscall(SYS_futex, &word, op, 0, until, NULL, 0); }
static volatile sig_atomic_t pi_signals;
static void pi_signal(int sig) { (void)sig, pi_signals++; }
static void *pi_adder(void *arg)
{
    for (int i = 0; i < 10000; i++)
    {
        pthread_mutex_lock(&pi);
        sum += (long)arg;
        pthread_mutex_unlock(&pi);
    }
    return NULL;
}
static void *pi_other(void *arg)
{
    (void)arg;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    CHECK(futex_pi(7, NULL) == -1 && errno == EPERM); // not its own
    CHECK(futex_pi(6, &until) == -1 && errno == ETIMEDOUT);
    CHECK(futex_pi(6, NULL) == 0 && (word & 0x3FFFFFFF) == (uint32_t)syscall(SYS_gettid)); // after main's unlock
    CHECK(futex_pi(7, NULL) == 0);
    return NULL;
}
static void check_pi(void)
{
    pthread_t t[8];
    pthread_mutexattr_t attr;
    CHECK(pthread_mutexattr_init(&attr) == 0 && pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) == 0 && pthread_mutex_init(&pi, &attr) == 0);
    sum = 0;
    for (long i = 0; i < 8; i++)
        CHECK(pthread_create(&t[i], NULL, pi_adder, (void *)(i + 1)) == 0);
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], NULL);
    CHECK(sum == 360000);

    CHECK(futex_pi(6, NULL) == 0 && word == (uint32_t)syscall(SYS_gettid));
    CHECK(futex_pi(6, NULL) == -1 && errno == EDEADLK);
    CHECK(pthread_create(&t[0], NULL, pi_other, NULL) == 0);
    usleep(100000);
    struct sigaction plain = { .sa_handler = pi_signal }; // without SA_RESTART, yet it goes on waiting
    CHECK(sigaction(SIGUSR2, &plain, NULL) == 0 && pthread_kill(t[0], SIGUSR2) == 0);
    usleep(100000);
    CHECK(pi_signals == 1 && futex_pi(7, NULL) == 0 && pthread_join(t[0], NULL) == 0 && word == 0);
    CHECK(futex_pi(7, NULL) == -1 && errno == EPERM);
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

static int events(int ep, uint32_t *what)
{
    struct epoll_event e = { 0 };
    int n = epoll_wait(ep, &e, 1, 30);
    *what = e.events;
    return n;
}

// until EPOLLIN; "it can be written to" may be told once more before
static int readable(int ep)
{
    uint32_t what = 0;
    while (!(what & EPOLLIN))
        if (events(ep, &what) != 1)
            return 0;
    return 1;
}

// the calls that Go, tokio and libuv are built on
static void check_servers(void)
{
    // edge-triggered: told once, and again after more came
    int p[2], ep = epoll_create1(EPOLL_CLOEXEC);
    uint32_t what;
    char c[64];
    CHECK(pipe2(p, O_NONBLOCK) == 0 && epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &(struct epoll_event){ .events = EPOLLIN | EPOLLET }) == 0);
    CHECK(events(ep, &what) == 0 && write(p[1], "ab", 2) == 2 && events(ep, &what) == 1 && what == EPOLLIN && events(ep, &what) == 0);
    CHECK(read(p[0], c, 64) == 2 && events(ep, &what) == 0 && write(p[1], "c", 1) == 1 && events(ep, &what) == 1 && events(ep, &what) == 0);
    close(p[1]);
    CHECK(events(ep, &what) == 1 && (what & EPOLLHUP) && events(ep, &what) == 0);
    close(p[0]);
    // a socket that can always be written to is news once
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof(a);
    int l = socket(AF_INET, SOCK_STREAM, 0), one = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(l, (void *)&a, sizeof(a)) == 0 && listen(l, 1) == 0 && getsockname(l, (void *)&a, &al) == 0 && connect(one, (void *)&a, al) == 0);
    int two = accept(l, NULL, NULL);
    // the second of two small writes would wait for the first one's acknowledgement, longer than events() does
    setsockopt(one, IPPROTO_TCP, TCP_NODELAY, &(int){ 1 }, sizeof(int));
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, two, &(struct epoll_event){ .events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET }) == 0);
    CHECK(events(ep, &what) == 1 && (what & EPOLLOUT) && !(what & EPOLLIN) && events(ep, &what) == 0);
    CHECK(write(one, "x", 1) == 1 && readable(ep));
    CHECK(read(two, c, 64) == 1 && write(one, "y", 1) == 1 && readable(ep));
    // sendfile, to a socket and with an offset
    int f = open("/tmp/linux-sendfile", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(write(f, "0123456789", 10) == 10 && read(two, c, 64) == 1);
    off_t at = 4;
    CHECK(sendfile(one, f, &at, 100) == 6 && at == 10 && read(two, c, 64) == 6 && memcmp(c, "456789", 6) == 0);
    CHECK(lseek(f, 7, SEEK_SET) == 7 && sendfile(one, f, NULL, 2) == 2 && lseek(f, 0, SEEK_CUR) == 9 && read(two, c, 64) == 2 && memcmp(c, "78", 2) == 0);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, f, &(struct epoll_event){ .events = EPOLLIN }) == -1 && errno == EPERM);
    struct stat st;
    CHECK(syscall(SYS_fchmodat2, AT_FDCWD, "/tmp/linux-sendfile", 0640, 0) == 0 && fstat(f, &st) == 0 && (st.st_mode & 07777) == 0640);
#ifndef __i386__
    struct statx sx;
    CHECK(statx(AT_FDCWD, "/tmp/linux-sendfile", 0, STATX_BASIC_STATS, &sx) == 0 && sx.stx_size == 10 && sx.stx_mode == st.st_mode && sx.stx_ino == st.st_ino);
#endif
    unlink("/tmp/linux-sendfile");
    close(f), close(one), close(two), close(l);

    // signalfd: a blocked signal wakes epoll and is read
    sigset_t set, old;
    sigemptyset(&set), sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, &old);
    int sfd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    struct signalfd_siginfo si;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &(struct epoll_event){ .events = EPOLLIN }) == 0 && read(sfd, &si, sizeof(si)) == -1 && errno == EAGAIN);
    CHECK(events(ep, &what) == 0 && kill(getpid(), SIGUSR2) == 0 && events(ep, &what) == 1);
    CHECK(read(sfd, &si, sizeof(si)) == sizeof(si) && si.ssi_signo == SIGUSR2 && events(ep, &what) == 0);
    sigprocmask(SIG_SETMASK, &old, NULL);
    close(sfd), close(ep);

    // waitid: look, then take
    siginfo_t info = { 0 };
    pid_t pid = fork();
    if (pid == 0)
        _exit(9);
    CHECK(waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0 && info.si_pid == pid && info.si_code == CLD_EXITED && info.si_status == 9);
    CHECK(waitid(P_ALL, 0, &info, WEXITED) == 0 && info.si_pid == pid && waitid(P_PID, pid, &info, WEXITED) == -1 && errno == ECHILD);

    // memory given back reads as zeros; an address asked for is the one that comes, if it is free
    char *m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(m, 7, 65536);
    CHECK(madvise(m + 4096, 8192, MADV_DONTNEED) == 0 && m[4095] == 7 && m[4096] == 0 && m[12287] == 0 && m[12288] == 7);
    unsigned char in[16];
    CHECK(mincore(m, 65536, in) == 0 && (in[0] & 1));
    munmap(m, 65536);
    CHECK(mmap(m, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == m && mmap(m, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != m);
}

// what Chromium's sandbox needs: seccomp's filters, a pid namespace that counts from 1, no network, a root changed for the
// process next door, and who sent a message. The programs are 64-bit ones
#ifdef __x86_64__
static int in_child(int (*fn)(void *), void *arg) // its wait status
{
    int status = -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0)
    {
        bad = fn(arg);
        fflush(stdout);
        _exit(bad != 0);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
    return status;
}

static int install(struct sock_filter *f, unsigned short n)
{
    struct sock_fprog p = { n, f };
    return (int)syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &p);
}

#define ON(nr, what) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, 1), BPF_STMT(BPF_RET | BPF_K, what)
#define LOAD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field))
#define ALLOW BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static volatile int trapped;
static void on_sys(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    greg_t *r = uc->uc_mcontext.gregs;
    trapped = sig == SIGSYS && si->si_code == 1 && si->si_errno == 77 && si->si_syscall == SYS_getppid && r[REG_RAX] == SYS_getppid
           && si->si_arch == AUDIT_ARCH_X86_64 && si->si_call_addr == (void *)r[REG_RIP] && r[REG_RDI] == 11 && r[REG_R9] == 16;
    r[REG_RAX] = 4242;
}

static void *thread_filtered(void *arg)
{
    (void)arg;
    return (void *)(long)(syscall(SYS_getpgid, 0) == -1 && errno == 99);
}

static int filtered(void *arg)
{
    (void)arg;
    bad = 0;
    struct sock_filter f[] = { LOAD(arch), BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0), BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        LOAD(nr), ON(SYS_getpgid, SECCOMP_RET_ERRNO | 99), ON(SYS_getppid, SECCOMP_RET_TRAP | 77), ON(SYS_getsid, SECCOMP_RET_ERRNO | 0),
        ON(SYS_getpriority, SECCOMP_RET_TRACE | 1), ON(SYS_getrusage, SECCOMP_RET_KILL_THREAD),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_close, 0, 3), LOAD(args[0]), ON(123456, SECCOMP_RET_ERRNO | 5), ALLOW };
    CHECK(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, NULL) == -1 && errno == EFAULT); // how programs ask whether there are any
    CHECK(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, NULL) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 1 << 20, NULL) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_seccomp, 77, 0, NULL) == -1 && errno == EINVAL);
    CHECK(setresuid(1000, 1000, 1000) == 0 && install(f, COUNT(f)) == -1 && errno == EACCES);
    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);

    struct sock_filter wrong[][3] = {
        { ALLOW, LOAD(nr), LOAD(nr) },                                               // runs off its end
        { BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 64), ALLOW, ALLOW },                    // looks past the call
        { BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 2), ALLOW, ALLOW },
        { BPF_STMT(BPF_JMP | BPF_JA, 2), ALLOW, ALLOW },                             // jumps out
        { BPF_STMT(BPF_JMP | BPF_JA, 0xFFFFFFFF), ALLOW, ALLOW },                    // back
        { BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 2), ALLOW, ALLOW },
        { BPF_STMT(BPF_ST, 16), ALLOW, ALLOW },                                      // writes past its memory
        { BPF_STMT(BPF_LD | BPF_W | BPF_MEM, 0x80000000), ALLOW, ALLOW },
        { BPF_STMT(BPF_ALU | BPF_DIV | BPF_K, 0), ALLOW, ALLOW },
        { BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 0), ALLOW, ALLOW },
        { BPF_STMT(BPF_LD | BPF_W | BPF_IND, 0), ALLOW, ALLOW },
    };
    for (size_t i = 0; i < COUNT(wrong); i++)
        if (install(wrong[i], 3) != -1 || errno != EINVAL)
            printf("linux: wrong filter %zu was taken\n", i), bad++;
    CHECK(install(f, 0) == -1 && errno == EINVAL && install((void *)16, 3) == -1 && errno == EFAULT);

    struct sigaction sa = { .sa_sigaction = on_sys, .sa_flags = SA_SIGINFO | SA_NODEFER };
    CHECK(sigaction(SIGSYS, &sa, NULL) == 0 && prctl(PR_GET_SECCOMP) == 0 && install(f, COUNT(f)) == 0 && prctl(PR_GET_SECCOMP) == 2);
    CHECK(syscall(SYS_getpgid, 0) == -1 && errno == 99 && syscall(SYS_getsid, 0) == 0);
    CHECK(syscall(SYS_getppid, 11L, 12L, 13L, 14L, 15L, 16L) == 4242 && trapped);
    CHECK(syscall(SYS_getpriority, 0, 0) == -1 && errno == ENOSYS);
    CHECK(close(123456) == -1 && errno == EIO && close(123457) == -1 && errno == EBADF);
    pthread_t t;
    void *r = NULL;
    CHECK(pthread_create(&t, NULL, thread_filtered, NULL) == 0 && pthread_join(t, &r) == 0 && r != NULL);

    // a child has the filter; the strictest of several counts, and none can take back what another forbids
    struct sock_filter all[] = { ALLOW }, strict[] = { LOAD(nr), ON(SYS_getsid, SECCOMP_RET_ERRNO | 7), ON(SYS_getpgid, SECCOMP_RET_ERRNO | 98), ALLOW };
    int status = 0;
    pid_t pid = fork();
    if (pid == 0)
    {
        CHECK(syscall(SYS_getpgid, 0) == -1 && errno == 99 && install(all, 1) == 0 && syscall(SYS_getpgid, 0) == -1 && errno == 99);
        CHECK(install(strict, COUNT(strict)) == 0 && syscall(SYS_getsid, 0) == -1 && errno == 7 && syscall(SYS_getpgid, 0) == -1 && errno == 98);
        // a program of VEL OS's would make calls with other numbers; one of Linux's keeps the filter
        CHECK(execl("/bin/taskman", "taskman", NULL) == -1 && errno == EPERM);
        fflush(stdout);
        execl("/proc/self/exe", "check", "filtered", NULL);
        _exit(100);
    }
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if ((pid = fork()) == 0)
    {
        signal(SIGSYS, SIG_IGN); // nothing survives a trap without a handler
        syscall(SYS_getppid);
        _exit(0);
    }
    CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS);
    if ((pid = fork()) == 0)
    {
        syscall(SYS_getrusage, 0, NULL);
        _exit(0);
    }
    CHECK(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS);
    return bad;
}

struct jail { int outside, proc, sock; pid_t parent; };

static int count_dir(int at, const char *path)
{
    int n = 0, fd = openat(at, path, O_RDONLY | O_DIRECTORY);
    DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
    if (d == NULL)
        return -1;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
    {
        struct stat st;
        n += e->d_name[0] != '.' && fstatat(fd, e->d_name, &st, 0) == 0;
    }
    closedir(d);
    return n;
}

static void *just_wait(void *arg)
{
    sem_wait(arg);
    return NULL;
}

static int jailed(void *arg) // the first process of its namespace
{
    struct jail *j = arg;
    struct stat st;
    char text[64];
    bad = 0;
    CHECK(getpid() == 1 && syscall(SYS_gettid) == 1 && getppid() == 0);
    CHECK(kill(j->parent, 0) == -1 && errno == ESRCH && kill(12345678, 0) == -1);
    CHECK(syscall(SYS_clone, CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EINVAL);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(1), .sin_addr.s_addr = htonl(0x0A000202) };
    CHECK(s < 0 || (connect(s, (struct sockaddr *)&to, sizeof(to)) == -1 && errno != ECONNREFUSED));

    // the numbers of a child, by every call that tells one
    int status = 0, tid = 0;
    siginfo_t si = { 0 };
    pid_t pid = (pid_t)syscall(SYS_clone, CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | SIGCHLD, 0, &tid, &tid, 0);
    if (pid == 0)
    {
        CHECK(tid == getpid() && getpid() > 1 && getppid() == 1 && setsid() == getpid() && getsid(0) == getpid() && getpgrp() == getpid());
        pause();
        _exit(0);
    }
    CHECK(pid > 1 && tid == pid && kill(pid, 0) == 0 && kill(pid, SIGKILL) == 0);
    CHECK(waitid(P_PID, (id_t)pid, &si, WEXITED | WNOWAIT) == 0 && si.si_pid == pid && waitpid(pid, &status, 0) == pid && WTERMSIG(status) == SIGKILL);

    // threads and descriptors, counted through a descriptor of /proc
    sem_t go;
    pthread_t t;
    CHECK(sem_init(&go, 0, 0) == 0 && fstatat(j->proc, "self/task/", &st, 0) == 0 && st.st_nlink == 3);
    CHECK(pthread_create(&t, NULL, just_wait, &go) == 0 && fstatat(j->proc, "self/task/", &st, 0) == 0 && st.st_nlink == 4);
    CHECK(sem_post(&go) == 0 && pthread_join(t, NULL) == 0);
    int fds = count_dir(j->proc, "self/fd");
    int more = dup(0);
    CHECK(fds > 3 && count_dir(j->proc, "self/fd") == fds + 1 && close(more) == 0);
    snprintf(text, sizeof(text), "self/fd/%d", j->outside);
    CHECK(fstatat(j->proc, text, &st, 0) == 0 && S_ISDIR(st.st_mode));

    // the helper, which shares nothing but the root and working directory with us, shuts us in; that lasts
    pid = (pid_t)syscall(SYS_clone, CLONE_FS | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0)
        _exit(chdir("/proc/self/fdinfo") != 0 || chroot("/proc/self/fdinfo") != 0 || chdir("/") != 0);
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0);
    CHECK(getcwd(text, sizeof(text)) != NULL && strcmp(text, "/") == 0);
    static const char *const gone[] = { "/", "/etc/passwd", "/bin/sh", "/test", "..", "../..", "/..", "/proc", "/proc/self/exe", "/proc/1/root/etc", "/dev/null", "/compat/linux/etc/passwd" };
    for (size_t i = 0; i < COUNT(gone); i++)
        if (i != 0 && (open(gone[i], O_RDONLY) != -1 || stat(gone[i], &st) != -1) && strcmp(gone[i], "..") != 0 && strcmp(gone[i], "../..") != 0 && strcmp(gone[i], "/..") != 0)
            printf("linux: %s opens in the jail\n", gone[i]), bad++;
    CHECK(count_dir(AT_FDCWD, "/") <= 0 && count_dir(AT_FDCWD, "../../..") <= 0);
    CHECK(open("/new", O_RDWR | O_CREAT, 0600) == -1 && mkdir("/new", 0700) == -1 && symlink("/etc", "/new") == -1);
    CHECK(readlink("/proc/self/exe", text, sizeof(text)) == -1 && execl("/bin/sh", "sh", "-c", "exit 0", NULL) == -1);
    CHECK(execl("/proc/self/exe", "check", NULL) == -1);
    // what was open stays good downwards, and not upwards
    CHECK(fstatat(j->proc, "self/task/", &st, 0) == 0 && openat(j->proc, ".", O_RDONLY) >= 0 && count_dir(j->proc, "self/fd") > 3);
    CHECK(fstatat(j->outside, "check.py", &st, 0) == 0);
    CHECK(openat(j->outside, "../etc/passwd", O_RDONLY) == -1 && openat(j->outside, "..", O_RDONLY) == -1 && openat(j->outside, "/test/check.py", O_RDONLY) == -1);
    CHECK(openat(j->outside, "../testing", O_RDONLY) == -1 && openat(j->outside, "x/../../test/../bin/sh", O_RDONLY) == -1);
    // a second chroot (we are root still) gets nowhere either
    CHECK(chroot("..") == -1 || open("/etc/passwd", O_RDONLY) == -1);

    // who sends: we do, by the number the reader knows
    CHECK(setresgid(1000, 1000, 1000) == 0 && setresuid(1000, 1000, 1000) == 0 && chroot("/") == -1 && errno == EPERM);
    CHECK(prctl(PR_SET_DUMPABLE, 0) == 0 && prctl(PR_GET_DUMPABLE) == 0);
    CHECK(send(j->sock, "from 1", 6, 0) == 6 && read(j->sock, text, 1) == 1);
    if (fork() == 0)
        for (;;)
            pause(); // ends with us
    if (fork() == 0)
        for (;;)
            pause();
    CHECK(send(j->sock, "ends", 4, 0) == 4);
    fflush(stdout);
    return bad;
}

static ssize_t with_creds(int sock, char *text, size_t len, struct ucred *who, int *fd)
{
    char control[CMSG_SPACE(sizeof(*who)) + CMSG_SPACE(sizeof(int))];
    struct iovec iov = { text, len };
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    ssize_t n = recvmsg(sock, &m, 0);
    *who = (struct ucred){ -1, (uid_t)-1, (gid_t)-1 };
    *fd = -1;
    for (struct cmsghdr *c = n < 0 ? NULL : CMSG_FIRSTHDR(&m); c != NULL; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_type == SCM_CREDENTIALS && c->cmsg_len == CMSG_LEN(sizeof(*who)))
            memcpy(who, CMSG_DATA(c), sizeof(*who));
        else if (c->cmsg_type == SCM_RIGHTS)
            memcpy(fd, CMSG_DATA(c), sizeof(*fd));
    return m.msg_flags & MSG_CTRUNC ? -2 : n;
}

static int not_root(void *arg)
{
    (void)arg;
    bad = 0;
    CHECK(setresuid(1000, 1000, 1000) == 0 && chroot("/tmp") == -1 && errno == EPERM);
    CHECK(syscall(SYS_clone, CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EPERM);
    struct __user_cap_header_struct cap = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct data[2] = { 0 };
    CHECK(syscall(SYS_capset, &cap, data) == 0 && (data[0].permitted = 1, syscall(SYS_capset, &cap, data)) == -1 && errno == EPERM);
    CHECK(syscall(SYS_clone, CLONE_NEWUSER | SIGCHLD, 0, 0, 0, 0) == -1 && errno == EINVAL);
    return bad;
}

static int rooted(void *arg) // chroot to somewhere real
{
    (void)arg;
    struct stat st;
    char text[64];
    bad = 0;
    int proc = open("/proc", O_RDONLY | O_DIRECTORY);
    CHECK(mkdir("/tmp/linux-jail", 0755) == 0 && mkdir("/tmp/linux-jail/in", 0755) == 0 && mkdir("/tmp/linux-jailbreak", 0755) == 0);
    CHECK(symlink("/../../etc/passwd", "/tmp/linux-jail/out") == 0 && chdir("/tmp/linux-jail/in") == 0);
    CHECK(chroot("/tmp/nothing") == -1 && errno == ENOENT && chroot("/test/check.py") == -1 && errno == ENOTDIR && chroot("/tmp/linux-jail") == 0);
    CHECK(getcwd(text, sizeof(text)) != NULL && strcmp(text, "/in") == 0 && stat("/in", &st) == 0 && stat("/tmp", &st) == -1);
    // a link stays inside, whether it says so with a slash or with dots, and so does one an open directory leads to
    CHECK(symlink("/in", "/link") == 0 && symlink("../../../../../../in", "/dots") == 0 && stat("/link", &st) == 0 && stat("/dots", &st) == 0);
    CHECK(symlink("../../../../../../etc/passwd", "/out2") == 0 && open("/out2", O_RDONLY) == -1);
    CHECK(unlink("/link") == 0 && unlink("/dots") == 0 && unlink("/out2") == 0);
    CHECK(count_dir(proc, "self/cwd") <= 4);
    CHECK(open("/out", O_RDONLY) == -1 && open("/../linux-jailbreak", O_RDONLY) == -1 && open("/proc/self/exe", O_RDONLY) == -1);
    CHECK(chroot(".") == 0 && getcwd(text, sizeof(text)) != NULL && strcmp(text, "/") == 0 && stat("/in", &st) == -1);
    return bad;
}

static void check_sandbox(void)
{
    CHECK(in_child(filtered, NULL) == 0);
    CHECK(in_child(not_root, NULL) == 0);
    CHECK(in_child(rooted, NULL) == 0);
    rmdir("/tmp/linux-jail/in"), unlink("/tmp/linux-jail/out"), rmdir("/tmp/linux-jail"), rmdir("/tmp/linux-jailbreak");

    int pair[2], status = 0, on = 1, fd = -1;
    socklen_t len = sizeof(on);
    struct ucred who;
    char text[64];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    CHECK(setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0 && (on = 0, getsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &on, &len)) == 0 && on == 1);
    CHECK(getsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &on, &len) == 0 && on == 0);
    // files and sender together, and neither cut short; the other end, which didn't ask, isn't told
    char control[CMSG_SPACE(sizeof(int))] = { 0 };
    struct iovec iov = { "f", 1 };
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pair[1], sizeof(int));
    CHECK(sendmsg(pair[1], &m, 0) == 1 && with_creds(pair[0], text, sizeof(text), &who, &fd) == 1 && who.pid == getpid() && who.uid == getuid() && fd > pair[1] && close(fd) == 0);
    CHECK(send(pair[0], "g", 1, 0) == 1 && with_creds(pair[1], text, sizeof(text), &who, &fd) == 1 && who.pid == -1 && fd == -1);
    CHECK(send(pair[1], "h", 1, 0) == 1 && read(pair[0], text, sizeof(text)) == 1);

    int watch[2];
    CHECK(pipe(watch) == 0);
    struct jail j = { open("/test", O_RDONLY | O_DIRECTORY), open("/proc", O_RDONLY | O_DIRECTORY), pair[1], getpid() };
    fflush(stdout);
    pid_t pid = (pid_t)syscall(SYS_clone, CLONE_NEWPID | CLONE_NEWNET | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0)
        _exit(jailed(&j) != 0);
    close(watch[1]);
    CHECK(pid > 1 && with_creds(pair[0], text, sizeof(text), &who, &fd) == 6 && who.pid == pid && who.uid == 1000 && write(pair[0], "x", 1) == 1);
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    struct pollfd p = { watch[0], POLLIN, 0 };
    CHECK(poll(&p, 1, 5000) == 1 && read(watch[0], text, 1) == 0); // its children, who held the other end, went with it
    close(watch[0]), close(j.outside), close(j.proc), close(pair[0]), close(pair[1]);
}
#else
static void check_sandbox(void) {}
#endif

// a page that another thread gives back while the kernel copies to or from it: it faults in the middle of the system call
static char *busy_page;
static volatile bool busy_done;

static void *give_back(void *arg)
{
    while (!busy_done)
        madvise(busy_page, 4096, MADV_DONTNEED);
    return arg;
}

static void check_busy_page(void)
{
    int p[2];
    pthread_t t;
    struct timespec from, now;
    busy_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(busy_page != MAP_FAILED && pipe(p) == 0 && pthread_create(&t, NULL, give_back, NULL) == 0);
    clock_gettime(CLOCK_MONOTONIC, &from);
    do
    {
        CHECK(write(p[1], busy_page, 4096) == 4096 && read(p[0], busy_page, 100) == 100 && read(p[0], busy_page, 4096) == 3996);
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - from.tv_sec < 2);
    busy_done = true;
    CHECK(pthread_join(t, NULL) == 0 && munmap(busy_page, 4096) == 0 && close(p[0]) == 0 && close(p[1]) == 0);

    // and what goes through a pipe in pieces of odd sizes, around its end, comes out as it was
    static unsigned char in[150000], out[sizeof(in)];
    for (size_t i = 0; i < sizeof(in); i++)
        in[i] = (unsigned char)(i * 7 + i / 251);
    CHECK(pipe(p) == 0);
    pid_t pid = fork();
    if (pid == 0)
    {
        size_t done = 0;
        for (size_t k = 1; done < sizeof(in); k = k * 3 % 70001)
        {
            size_t n = sizeof(in) - done < k ? sizeof(in) - done : k;
            if (write(p[1], in + done, n) != (ssize_t)n)
                _exit(1);
            done += n;
        }
        _exit(0);
    }
    close(p[1]);
    size_t done = 0;
    int status;
    for (ssize_t n, k = 1; (n = read(p[0], out + done, sizeof(out) - done < (size_t)k ? sizeof(out) - done : (size_t)k)) > 0; k = k * 5 % 50021)
        done += (size_t)n;
    CHECK(done == sizeof(in) && memcmp(in, out, sizeof(in)) == 0 && waitpid(pid, &status, 0) == pid && status == 0 && close(p[0]) == 0);
}

static int fault_code;
static void fault(int sig, siginfo_t *si, void *uc)
{
    (void)sig, (void)uc;
    fault_code = si->si_code;
    siglongjmp(back, 1);
}
#define FAULT(x) (fault_code = 0, sigsetjmp(back, 1) == 0 ? (void)(x) : (void)0, fault_code)

static int waiting(int fd)
{
    int n = -1;
    return ioctl(fd, FIONREAD, &n) == 0 ? n : -1;
}

// what Java leans on: why a fault happened, and how much there is to read
static void check_java(void)
{
    struct sigaction sa = { .sa_sigaction = fault, .sa_flags = SA_SIGINFO }, segv_was, fpe_was;
    CHECK(sigaction(SIGSEGV, &sa, &segv_was) == 0 && sigaction(SIGFPE, &sa, &fpe_was) == 0);
    volatile int zero = 0;
    char *page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(FAULT(zero = 7 / zero) == FPE_INTDIV);
    CHECK(FAULT(*(volatile char *)page = 1) == SEGV_ACCERR);
    munmap(page, 4096);
    CHECK(FAULT(*(volatile char *)page = 1) == SEGV_MAPERR);
    uint16_t traps = 0x37B; // x87 that minds a division by zero (QEMU without KVM never raises SSE's exceptions)
    CHECK(FAULT(({ __asm__ volatile ("fldcw %0; fld1; fldz; fdivrp; fwait; fninit" : : "m"(traps)); })) == FPE_FLTDIV);
    sigaction(SIGSEGV, &segv_was, NULL), sigaction(SIGFPE, &fpe_was, NULL);

    char c[16];
    int p[2], u[2], d[2];
    CHECK(pipe(p) == 0 && waiting(p[0]) == 0 && write(p[1], "abc", 3) == 3 && waiting(p[0]) == 3 && read(p[0], c, 2) == 2 && waiting(p[0]) == 1);
    CHECK(ioctl(p[0], FIONREAD, (void *)16) == -1 && errno == EFAULT && ioctl(p[0], TCGETS, c) == -1 && errno == ENOTTY);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, u) == 0 && waiting(u[0]) == 0 && write(u[1], "abc", 3) == 3 && waiting(u[0]) == 3);
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, d) == 0 && write(d[1], "abc", 3) == 3 && write(d[1], "de", 2) == 2 && waiting(d[0]) == 3);
    CHECK(read(d[0], c, 16) == 3 && waiting(d[0]) == 2);
    // to shut down what the other side has closed already is no error: Chromium's sandbox helper would give up
    CHECK(close(u[1]) == 0 && shutdown(u[0], SHUT_RD) == 0 && shutdown(u[0], SHUT_WR) == 0 && read(u[0], c, 16) == 3 && read(u[0], c, 16) == 0);
    close(p[0]), close(p[1]), close(u[0]), close(d[0]), close(d[1]);
    for (int type = SOCK_STREAM; type <= SOCK_DGRAM; type += SOCK_DGRAM - SOCK_STREAM)
    {
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        socklen_t al = sizeof(a);
        int in = socket(AF_INET, type, 0), out = socket(AF_INET, type, 0), size = 1;
        CHECK(setsockopt(in, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) == 0 && bind(in, (void *)&a, al) == 0 && getsockname(in, (void *)&a, &al) == 0);
        CHECK((type == SOCK_DGRAM || listen(in, 1) == 0) && connect(out, (void *)&a, al) == 0);
        int from = type == SOCK_DGRAM ? in : accept(in, NULL, NULL);
        CHECK(waiting(from) == 0 && write(out, "abc", 3) == 3 && poll(&(struct pollfd){ from, POLLIN, 0 }, 1, 2000) == 1 && waiting(from) == 3);
        CHECK(poll(&(struct pollfd){ from, POLLIN, 0 }, 1, 0) == 1 && read(from, c, type == SOCK_DGRAM ? 16 : 2) == (type == SOCK_DGRAM ? 3 : 2));
        CHECK(waiting(from) == (type == SOCK_DGRAM ? 0 : 1));
        close(in), close(out);
        if (from != in)
            close(from);
    }

    // sigtimedwait, which coreutils's timeout is built on
    sigset_t set, old;
    siginfo_t si;
    sigemptyset(&set), sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, &old);
    CHECK(sigtimedwait(&set, &si, &(struct timespec){ 0, 20000000 }) == -1 && errno == EAGAIN);
    CHECK(kill(getpid(), SIGUSR2) == 0 && sigtimedwait(&set, &si, &(struct timespec){ 5, 0 }) == SIGUSR2 && si.si_signo == SIGUSR2);
    CHECK(kill(getpid(), SIGUSR2) == 0 && sigwaitinfo(&set, NULL) == SIGUSR2);
    CHECK(sigtimedwait(&set, NULL, &(struct timespec){ -1, 0 }) == -1 && errno == EINVAL);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "filtered") == 0) // check_sandbox: the filters are still there after execve
        return syscall(SYS_getpgid, 0) == -1 && errno == 98 ? 0 : 1;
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
    check_pi();
    check_busy_page();
    check_java();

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
    CHECK(m != MAP_FAILED && (m[0] = 'X', msync(m, 6, MS_SYNC)) == 0 && pread(fd, line, 6, 0) == 6 && line[0] == 'X');
    CHECK((m[1] = 'Y', munmap(m, 6)) == 0 && pread(fd, line, 6, 0) == 6 && line[1] == 'Y');
    CHECK(rename("/tmp/linux-file", "/tmp/linux-file2") == 0 && unlink("/tmp/linux-file2") == 0);

    int master = posix_openpt(O_RDWR | O_NOCTTY);
    struct termios tm;
    CHECK(master >= 0 && tcgetattr(master, &tm) == 0 && (tm.c_lflag & ICANON));
    cfmakeraw(&tm);
    CHECK(tcsetattr(master, TCSANOW, &tm) == 0 && tcgetattr(master, &tm) == 0 && !(tm.c_lflag & ICANON) && tm.c_cc[VMIN] == 1);

    check_servers();
    check_desktop();
    check_structures();
    check_sandbox();

    // realloc of a big block, whose mremap fails; a big stack
    char *big = malloc(1 << 20);
    memset(big, 5, 1 << 20);
    big = realloc(big, 8 << 20);
    CHECK(big != NULL && big[(1 << 20) - 1] == 5);
    printf("linux: %s: %d failed\n", argv[0], bad);
    return bad != 0;
}
