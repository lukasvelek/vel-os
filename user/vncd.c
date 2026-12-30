// vncd (M55b): the desktop over the network, for any VNC client. Each connection gets the login screen in a wm without a
// screen (remote.h), and after the password a session of its own, or the one the user left when a connection ended.
// It listens on this machine only (127.0.0.1:5900): VNC neither encrypts nor asks for a real password, so it is
// reached through SSH, `ssh -L 5900:127.0.0.1:5900 user@machine`; `vncd --any` listens everywhere.
// Two kinds of process: vncd itself (root) starts sessions and never reads a byte a client sent; for each connection a
// viewer (rfb.h) speaks the protocol as nobody, with a system call filter, holding only the picture and wm's socket.
// `vncd --rdp` (M55c) does the same for Windows' Remote Desktop (rdp.h) on port 3389, on every address: RDP is encrypted.
// shortcut: one viewer per session (a second connection takes it over); a session belongs to the protocol it began with
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include "remote.h"
#include "seat.h"
#include "rfb.h"
#include "rdp.h"

#define MAX_CONNS 8
#define MAX_SESSIONS 16
#define LOGIN_SECONDS 180 // a connection that has not logged in by then is closed
#define FIRST_W 1024
#define FIRST_H 768

// the picture's file, open for wm and for the viewer; both ends of wm's socket, and of the one the session's soundd fills
struct display { int draw, show, wm_end, ctl, play, hear; };

struct conn {
    pid_t viewer, greeter;
    int chan, result; // to the viewer; the name of whoever logged in, from the greeter
    struct display d; // the greeter's
    time_t since;
    int session;      // -1: not logged in yet
};

struct session {
    char user[64];
    uid_t uid;
    long login;
    pid_t wm, services;
    struct display d;
    time_t ended;     // wm is gone since; its other processes get SIGKILL two seconds later
};

static struct conn conns[MAX_CONNS];
static struct session sessions[MAX_SESSIONS];
static bool rdp;
static mbedtls_x509_crt cert;
static mbedtls_pk_context cert_key;

static void note(const char *what, const char *user)
{
    printf("%s: %s%s%s\n", rdp ? "rdp" : "vncd", what, user[0] ? ": " : "", user);
    fflush(stdout);
}

// RDP's certificate, made at the first start and signed by itself: the client asks once whether to trust it. Its
// fingerprint goes to /run/rdp-fingerprint, to compare (Settings -> Sharing)
static bool certificate(void)
{
    static const char key_path[] = "/etc/rdp/key.pem", cert_path[] = "/etc/rdp/cert.pem";
    static unsigned char buf[8192];
    mbedtls_x509_crt_init(&cert);
    mbedtls_pk_init(&cert_key);
    if (mbedtls_pk_parse_keyfile(&cert_key, key_path, NULL, rdp_random, NULL) != 0 || mbedtls_x509_crt_parse_file(&cert, cert_path) != 0)
    {
        mbedtls_pk_free(&cert_key);
        mbedtls_x509_crt_free(&cert);
        mkdir("/etc/rdp", 0700);
        umask(077);
        mbedtls_x509write_cert w;
        mbedtls_x509write_crt_init(&w);
        unsigned char serial[16];
        rdp_random(NULL, serial, sizeof(serial));
        serial[0] = (serial[0] & 0x7f) | 1;
        char from[16];
        time_t now = time(NULL) - 86400; // the clock may be a little behind the client's
        strftime(from, sizeof(from), "%Y%m%d%H%M%S", gmtime(&now));
        mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_subject_key(&w, &cert_key);
        mbedtls_x509write_crt_set_issuer_key(&w, &cert_key);
        FILE *f = NULL;
        bool ok = mbedtls_pk_setup(&cert_key, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) == 0
            && mbedtls_rsa_gen_key(mbedtls_pk_rsa(cert_key), rdp_random, NULL, 2048, 65537) == 0
            && mbedtls_pk_write_key_pem(&cert_key, buf, sizeof(buf)) == 0 && (f = fopen(key_path, "w")) != NULL
            && fputs((char *)buf, f) >= 0 && fclose(f) == 0
            && mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof(serial)) == 0
            && mbedtls_x509write_crt_set_validity(&w, from, "20491231235959") == 0
            && mbedtls_x509write_crt_set_subject_name(&w, "CN=VEL OS") == 0 && mbedtls_x509write_crt_set_issuer_name(&w, "CN=VEL OS") == 0
            && mbedtls_x509write_crt_pem(&w, buf, sizeof(buf), rdp_random, NULL) == 0 && (f = fopen(cert_path, "w")) != NULL
            && fputs((char *)buf, f) >= 0 && fclose(f) == 0 && mbedtls_x509_crt_parse_file(&cert, cert_path) == 0;
        mbedtls_x509write_crt_free(&w);
        umask(022);
        if (!ok)
            return false;
    }
    unsigned char hash[32];
    mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), cert.raw.p, cert.raw.len, hash); // SHA-1 is what Windows shows
    FILE *f = fopen("/run/rdp-fingerprint", "w");
    for (int i = 0; i < 20 && f; i++)
        fprintf(f, "%02X", hash[i]);
    if (f)
        fclose(f);
    return true;
}

static void display_close(struct display *d)
{
    close(d->draw), close(d->show), close(d->wm_end), close(d->ctl), close(d->play), close(d->hear);
}

static bool display_open(struct display *d)
{
    char path[64];
    static unsigned serial;
    int pair[2], sound[2];
    snprintf(path, sizeof(path), "/run/vncd/%d.%u", (int)getpid(), ++serial); // root's directory; the file has no name for long
    d->draw = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    d->show = open(path, O_RDONLY | O_CLOEXEC); // a place in the file of its own
    unlink(path);
    if (d->draw < 0 || d->show < 0 || ftruncate(d->draw, REMOTE_BYTES) < 0
        || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0)
    {
        close(d->draw), close(d->show);
        return false;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sound) < 0)
    {
        close(d->draw), close(d->show), close(pair[0]), close(pair[1]);
        return false;
    }
    d->wm_end = pair[0], d->ctl = pair[1];
    d->play = sound[0], d->hear = sound[1];
    return true;
}

// in the child that becomes a display's wm
static void display_exec(const struct display *d, char **argv)
{
    char how[64]; // above the descriptors wm gives its programs
    snprintf(how, sizeof(how), "%d,%d,%d,%d", fcntl(d->draw, F_DUPFD, 40), fcntl(d->wm_end, F_DUPFD, 40), FIRST_W, FIRST_H);
    setenv("WM_HEADLESS", how, 1);
    execv(argv[0], argv);
    _exit(127);
}

static bool display_give(int chan, const struct display *d) // to the viewer
{
    char byte = 'D';
    int fds[3] = { d->show, d->ctl, d->hear };
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(fds))]; } u;
    memset(&u, 0, sizeof(u));
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof(fds));
    memcpy(CMSG_DATA(h), fds, sizeof(fds));
    return sendmsg(chan, &m, MSG_NOSIGNAL) == 1;
}

static void conn_close(struct conn *c)
{
    if (c->viewer > 0)
        kill(c->viewer, SIGKILL);
    if (c->greeter > 0)
        kill(c->greeter, SIGTERM);
    close(c->chan);
    if (c->result >= 0)
        close(c->result);
    if (c->session < 0)
        display_close(&c->d);
    *c = (struct conn){ 0 };
}

static void conn_open(int s)
{
    struct conn *c = NULL;
    for (int i = 0; i < MAX_CONNS && c == NULL; i++)
        if (conns[i].viewer == 0)
            c = &conns[i];
    int chan[2], result[2] = { -1, -1 };
    struct display d;
    if (c == NULL || !display_open(&d))
    {
        close(s);
        return;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, chan) < 0 || pipe2(result, O_CLOEXEC) < 0)
    {
        display_close(&d);
        close(s);
        return;
    }
    *c = (struct conn){ .chan = chan[0], .result = result[0], .d = d, .since = time(NULL), .session = -1 };
    if ((c->greeter = fork()) == 0)
    {
        char fd[16];
        snprintf(fd, sizeof(fd), "%d", fcntl(result[1], F_DUPFD, 40));
        setsid();
        display_exec(&d, (char *[]){ "/bin/wm", "/bin/greeter", fd, "remote", NULL });
    }
    if ((c->viewer = fork()) == 0)
    {
        // nothing of vncd's but the connection, the channel and this picture
        int keep[4] = { fcntl(s, F_DUPFD, 100), fcntl(chan[1], F_DUPFD, 100), fcntl(d.show, F_DUPFD, 100), fcntl(d.ctl, F_DUPFD, 100) };
        for (int i = 0; i < 4; i++)
            if (keep[i] < 0)
                _exit(1);
        for (int i = 3; i < 100; i++)
            close(i);
        if (setgroups(0, NULL) < 0 || setgid(65534) < 0 || setuid(65534) < 0)
            _exit(1);
        if (rdp)
            rdp_serve(keep[0], keep[1], keep[2], keep[3], FIRST_W, FIRST_H, &cert, &cert_key);
        else
            rfb_serve(keep[0], keep[1], keep[2], keep[3], FIRST_W, FIRST_H);
        _exit(0);
    }
    close(s), close(chan[1]), close(result[1]);
    if (c->greeter < 0 || c->viewer < 0)
        conn_close(c);
}

// the user's session that is there, or a new one; its number or -1
static int session_for(const struct passwd *pw)
{
    int free_one = -1;
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i].wm > 0 && sessions[i].uid == pw->pw_uid)
            return i;
        else if (sessions[i].login == 0 && free_one < 0)
            free_one = i;
    if (free_one < 0)
        return -1;
    struct session *s = &sessions[free_one];
    *s = (struct session){ .uid = pw->pw_uid };
    if (!display_open(&s->d))
        return -1;
    if ((s->login = session_open(pw)) < 0)
    {
        s->login = 0;
        display_close(&s->d);
        return -1;
    }
    snprintf(s->user, sizeof(s->user), "%s", pw->pw_name);
    s->services = session_services(pw, s->login);
    char sound[64];
    snprintf(sound, sizeof(sound), "/run/user/%u/sound-%ld", (unsigned)pw->pw_uid, s->login);
    if (fork() == 0) // M55c: a sound server of its own; it ends with the session's other processes
    {
        char fd[16];
        snprintf(fd, sizeof(fd), "%d", fcntl(s->d.play, F_DUPFD, 40));
        session_become(pw, s->login);
        setenv("SOUND_SOCKET", sound, 1);
        execl("/bin/soundd", "soundd", "to", fd, (char *)NULL);
        _exit(127);
    }
    s->wm = fork();
    if (s->wm == 0)
    {
        setsid();
        setenv("SOUND_SOCKET", sound, 1);
        int up[2] = { fcntl(s->d.draw, F_DUPFD, 40), fcntl(s->d.wm_end, F_DUPFD, 40) };
        session_become(pw, s->login);
        display_exec(&(struct display){ .draw = up[0], .wm_end = up[1] },
                     (char *[]){ "/bin/wm", "/bin/panel", "+", "/bin/files", "--desktop", "+", "/bin/ime", "+", "/bin/term", NULL });
    }
    if (s->wm < 0)
        s->ended = time(NULL);
    note("new session", s->user);
    return free_one;
}

// the greeter said who logged in, or ended without a name
static void logged_in(struct conn *c)
{
    char name[64];
    long n = read(c->result, name, sizeof(name) - 1);
    name[n > 0 ? n : 0] = '\0';
    name[strcspn(name, "\n")] = '\0';
    struct passwd *pw = name[0] ? getpwnam(name) : NULL;
    int k = pw != NULL && pw->pw_uid != 0 ? session_for(pw) : -1;
    if (k < 0)
    {
        conn_close(c);
        return;
    }
    for (int i = 0; i < MAX_CONNS; i++) // who looked at it until now
        if (&conns[i] != c && conns[i].viewer > 0 && conns[i].session == k)
        {
            kill(conns[i].viewer, SIGKILL);
            waitpid(conns[i].viewer, NULL, 0); // it must not read what is meant for the next one
            conns[i].viewer = -1;
            conn_close(&conns[i]);
        }
    close(c->result);
    c->result = -1;
    bool given = display_give(c->chan, &sessions[k].d);
    display_close(&c->d);
    c->session = k;
    if (!given)
        conn_close(c);
}

static void reap(void)
{
    int status;
    for (pid_t p; (p = waitpid(-1, &status, WNOHANG)) > 0;)
    {
        for (int i = 0; i < MAX_CONNS; i++)
        {
            struct conn *c = &conns[i];
            if (c->greeter == p)
                c->greeter = 0; // what it wrote is still in the pipe
            else if (c->viewer == p)
            {
                c->viewer = -1;
                conn_close(c);
            }
        }
        for (int i = 0; i < MAX_SESSIONS; i++)
        {
            struct session *s = &sessions[i];
            if (s->services == p)
                s->services = 0;
            if (s->wm != p)
                continue;
            // shortcut: Restart and Shut down in the vel menu only log out here; others may be using the machine
            s->wm = 0;
            s->ended = time(NULL);
            if (s->services > 0)
                kill(s->services, SIGTERM);
            session_signal(s->login, SIGTERM);
            note("session ended", s->user);
            for (int j = 0; j < MAX_CONNS; j++)
                if (conns[j].viewer > 0 && conns[j].session == i)
                    conn_close(&conns[j]);
        }
    }
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i].login > 0 && sessions[i].wm <= 0 && time(NULL) - sessions[i].ended >= 2)
        {
            session_signal(sessions[i].login, SIGKILL);
            session_close(sessions[i].uid, sessions[i].login);
            display_close(&sessions[i].d);
            sessions[i] = (struct session){ 0 };
        }
    for (int i = 0; i < MAX_CONNS; i++)
        if (conns[i].viewer > 0 && conns[i].session < 0 && time(NULL) - conns[i].since > LOGIN_SECONDS)
            conn_close(&conns[i]);
}

int main(int argc, char **argv)
{
    rdp = argc > 1 && strcmp(argv[1], "--rdp") == 0;
    bool any = rdp || (argc > 1 && strcmp(argv[1], "--any") == 0);
    int port = rdp ? 3389 : 5900;
    if (getuid() != 0 || argc > 2 || (argc == 2 && !any))
    {
        fprintf(stderr, "usage: vncd [--any | --rdp] (as root)\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    mkdir("/run/vncd", 0700);
    if (rdp && !certificate())
    {
        fprintf(stderr, "rdp: cannot make a certificate in /etc/rdp\n");
        return 1;
    }
    struct sockaddr_in at = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(any ? INADDR_ANY : INADDR_LOOPBACK) };
    int one = 1, l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (l < 0 || bind(l, (struct sockaddr *)&at, sizeof(at)) < 0 || listen(l, 4) < 0)
    {
        perror(rdp ? "rdp: port 3389" : "vncd: port 5900");
        return 1;
    }
    note(rdp ? "listening on port 3389" : "listening on port 5900", any ? "every address" : "this machine only");
    for (;;)
    {
        struct pollfd p[1 + MAX_CONNS] = { { .fd = l, .events = POLLIN } };
        for (int i = 0; i < MAX_CONNS; i++)
            p[1 + i] = (struct pollfd){ .fd = conns[i].viewer > 0 && conns[i].session < 0 ? conns[i].result : -1, .events = POLLIN };
        poll(p, 1 + MAX_CONNS, 1000); // a child's end interrupts it, or is seen a second later
        for (int i = 0; i < MAX_CONNS; i++)
            if (p[1 + i].fd >= 0 && p[1 + i].revents)
                logged_in(&conns[i]);
        reap();
        if (p[0].revents & POLLIN)
        {
            int s = accept4(l, NULL, NULL, SOCK_CLOEXEC);
            if (s >= 0)
                conn_open(s);
        }
    }
}
