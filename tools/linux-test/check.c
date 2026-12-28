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
    close(p[0]), close(p[1]), close(u[0]), close(u[1]), close(d[0]), close(d[1]);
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
    check_pi();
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

    // realloc of a big block, whose mremap fails; a big stack
    char *big = malloc(1 << 20);
    memset(big, 5, 1 << 20);
    big = realloc(big, 8 << 20);
    CHECK(big != NULL && big[(1 << 20) - 1] == 5);
    printf("linux: %s: %d failed\n", argv[0], bad);
    return bad != 0;
}
