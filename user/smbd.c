// smbd (M58a): folders for Windows, macOS and Linux, over SMB 2.1 (TCP port 445).
//   smbd [SHARES]         /etc/shares, a line for each folder:   NAME PATH USER[,USER...]|* [ro]      films /srv/films anna,user ro
//   smbd -p USER          sets the user's password for this (root), kept in /etc/smbpasswd: NTLM can't use the login's hash
// Who connects logs in as a user of this machine (NTLMv2), and their connection then runs as that user, so files are as open to
// them as when they sit here. Before the login the other side talks to a process that can do nothing; every message after it is
// signed. docs/DESIGN.md, "How M58a works"
// shortcut: no encryption (SMB 3) and no caching by clients (oplocks, leases); share modes, change notices, alternate streams and
// ACLs are not there; names match regardless of case in ASCII only
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <mbedtls/md.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "raw_syscall.h"

#define PASSWORDS "/etc/smbpasswd"
#ifndef SMB_PORT
#define SMB_PORT 445
#endif
#define MAX_IO (1024 * 1024)
#define MAX_MESSAGE (MAX_IO + 65536)
#define MAX_SHARES 32
#define MAX_CONNS 64
#define MAX_OPEN 1024
#define MAX_CREDITS 512

enum { NEGOTIATE, SESSION_SETUP, LOGOFF, TREE_CONNECT, TREE_DISCONNECT, CREATE, CLOSE, FLUSH, READ, WRITE, LOCK, IOCTL, CANCEL, ECHO_, QUERY_DIRECTORY,
       CHANGE_NOTIFY, QUERY_INFO, SET_INFO };
enum { F_RESPONSE = 1, F_RELATED = 4, F_SIGNED = 8 };

#define OK_ 0u
#define NO_MORE_FILES 0x80000006u
#define BUFFER_OVERFLOW_ 0x80000005u
#define NOT_IMPLEMENTED 0xC0000002u
#define INVALID_INFO_CLASS 0xC0000003u
#define INVALID_PARAMETER 0xC000000Du
#define INVALID_REQUEST 0xC0000010u
#define END_OF_FILE_ 0xC0000011u
#define MORE_PROCESSING 0xC0000016u
#define ACCESS_DENIED 0xC0000022u
#define NAME_INVALID 0xC0000033u
#define NOT_FOUND 0xC0000034u
#define COLLISION 0xC0000035u
#define PATH_NOT_FOUND 0xC000003Au
#define LOCK_NOT_GRANTED 0xC0000055u
#define LOGON_FAILURE 0xC000006Du
#define DISK_FULL 0xC000007Fu
#define NOT_SUPPORTED_ 0xC00000BBu
#define IS_DIRECTORY 0xC00000BAu
#define NETWORK_NAME_DELETED 0xC00000C9u
#define BAD_NETWORK_NAME 0xC00000CCu
#define UNEXPECTED_IO 0xC00000E9u
#define DIRECTORY_NOT_EMPTY 0xC0000101u
#define NOT_A_DIRECTORY 0xC0000103u
#define TOO_MANY_OPEN 0xC000011Fu
#define FILE_CLOSED 0xC0000128u
#define INFO_LENGTH_MISMATCH 0xC0000004u

struct share { char name[64], path[PATH_MAX], users[512]; bool ro; };
static struct share shares[MAX_SHARES];
static int nshares;

// ---- numbers and text in messages: little-endian, UTF-16 ----

static uint64_t le(const uint8_t *p, int n)
{
    uint64_t v = 0;
    memcpy(&v, p, (size_t)n);
    return v;
}

struct out { uint8_t *at, *end; bool bad; };

static void put(struct out *o, uint64_t v, int n)
{
    if (o->end - o->at < n)
        o->bad = true;
    else
        memcpy(o->at, &v, (size_t)n), o->at += n;
}

static void put_bytes(struct out *o, const void *p, size_t n)
{
    if ((size_t)(o->end - o->at) < n)
        o->bad = true;
    else if (n > 0)
        memcpy(o->at, p, n), o->at += n;
}

static const uint8_t *find(const uint8_t *p, size_t n, const char *what, size_t len) // (the C library has no memmem)
{
    for (; n >= len; p++, n--)
        if (memcmp(p, what, len) == 0)
            return p;
    return NULL;
}

// a wrong sequence becomes U+FFFD; its length in bytes
static size_t to16(const char *s, uint8_t *out, size_t room)
{
    size_t n = 0;
    for (const uint8_t *p = (const uint8_t *)s; *p;)
    {
        int more = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : -1;
        uint32_t c = more == 0 ? *p : more < 0 ? 0xFFFD : *p & (0x3Fu >> more);
        for (p++; more > 0; more--, p++)
        {
            if ((*p & 0xC0) != 0x80)
            {
                c = 0xFFFD;
                break;
            }
            c = c << 6 | (*p & 0x3F);
        }
        uint16_t u[2] = { (uint16_t)c, 0 };
        int k = 1;
        if (c > 0xFFFF)
            u[0] = (uint16_t)(0xD800 + ((c - 0x10000) >> 10)), u[1] = (uint16_t)(0xDC00 + ((c - 0x10000) & 0x3FF)), k = 2;
        if (n + (size_t)k * 2 > room)
            break;
        memcpy(out + n, u, (size_t)k * 2);
        n += (size_t)k * 2;
    }
    return n;
}

static void put16(struct out *o, const char *s)
{
    size_t n = to16(s, o->at, (size_t)(o->end - o->at));
    o->at += n;
}

// false if it doesn't fit or has a zero in it
static bool from16(const uint8_t *p, size_t bytes, char *out, size_t room)
{
    size_t n = 0;
    for (size_t i = 0; i + 1 < bytes; i += 2)
    {
        uint32_t c = (uint32_t)le(p + i, 2);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < bytes)
        {
            uint32_t d = (uint32_t)le(p + i + 2, 2);
            if (d >= 0xDC00 && d < 0xE000)
                c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00), i += 2;
        }
        if (c == 0 || n + 5 > room)
            return false;
        if (c < 0x80)
            out[n++] = (char)c;
        else if (c < 0x800)
            out[n++] = (char)(0xC0 | c >> 6), out[n++] = (char)(0x80 | (c & 63));
        else if (c < 0x10000)
            out[n++] = (char)(0xE0 | c >> 12), out[n++] = (char)(0x80 | (c >> 6 & 63)), out[n++] = (char)(0x80 | (c & 63));
        else
            out[n++] = (char)(0xF0 | c >> 18), out[n++] = (char)(0x80 | (c >> 12 & 63)), out[n++] = (char)(0x80 | (c >> 6 & 63)), out[n++] = (char)(0x80 | (c & 63));
    }
    out[n] = '\0';
    return true;
}

static uint64_t filetime(const struct timespec *t)
{
    return ((uint64_t)t->tv_sec + 11644473600) * 10000000 + (uint64_t)t->tv_nsec / 100;
}

static struct timespec from_filetime(uint64_t v)
{
    if (v == 0 || v >= UINT64_MAX - 1) // 0 and -1: leave it
        return (struct timespec){ 0, UTIME_OMIT };
    return (struct timespec){ (time_t)(v / 10000000 - 11644473600), (long)(v % 10000000 * 100) };
}

// ---- NTLM ----

static void md4(const uint8_t *in, size_t len, uint8_t out[16])
{
    uint32_t h[4] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476 };
    static const uint8_t order[3][16] = { { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 }, { 0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15 },
                                          { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 } };
    static const uint8_t turn[3][4] = { { 3, 7, 11, 19 }, { 3, 5, 9, 13 }, { 3, 9, 11, 15 } };
    static const uint32_t add[3] = { 0, 0x5A827999, 0x6ED9EBA1 };
    size_t whole = (len + 8) / 64 + 1;
    for (size_t b = 0; b < whole; b++)
    {
        uint8_t block[64] = { 0 };
        size_t at = b * 64, n = at < len ? len - at < 64 ? len - at : 64 : 0;
        memcpy(block, in + at, n);
        if (at <= len && len < at + 64)
            block[len - at] = 0x80;
        if (b == whole - 1)
            memcpy(block + 56, &(uint64_t){ len * 8 }, 8);
        uint32_t x[16], s[4];
        memcpy(x, block, 64);
        memcpy(s, h, 16);
        for (int i = 0; i < 48; i++)
        {
            int r = i / 16, k = turn[r][i % 4];
            uint32_t f = r == 0 ? (s[1] & s[2]) | (~s[1] & s[3]) : r == 1 ? (s[1] & s[2]) | (s[1] & s[3]) | (s[2] & s[3]) : s[1] ^ s[2] ^ s[3];
            uint32_t v = s[0] + f + x[order[r][i % 16]] + add[r];
            v = v << k | v >> (32 - k);
            s[0] = s[3], s[3] = s[2], s[2] = s[1], s[1] = v;
        }
        for (int i = 0; i < 4; i++)
            h[i] += s[i];
    }
    memcpy(out, h, 16);
}

struct part { const void *p; size_t n; };

static void hmac(mbedtls_md_type_t type, const uint8_t key[16], const struct part *parts, int n, uint8_t *out)
{
    static mbedtls_md_context_t c[2]; // one for each kind, kept: every message needs it
    mbedtls_md_context_t *m = &c[type == MBEDTLS_MD_MD5];
    if (mbedtls_md_info_from_ctx(m) == NULL && mbedtls_md_setup(m, mbedtls_md_info_from_type(type), 1) != 0)
        exit(1);
    mbedtls_md_hmac_starts(m, key, 16);
    for (int i = 0; i < n; i++)
        mbedtls_md_hmac_update(m, parts[i].p, parts[i].n);
    mbedtls_md_hmac_finish(m, out);
}

static void nt_hash(const char *password, uint8_t out[16])
{
    uint8_t text[1024];
    md4(text, to16(password, text, sizeof(text)), out);
    explicit_bzero(text, sizeof(text));
}

// a field of an NTLM message: 2 bytes of length, 2 of room, 4 of where
static const uint8_t *field(const uint8_t *m, size_t len, size_t at, size_t *n)
{
    *n = 0;
    if (at + 8 > len)
        return NULL;
    size_t size = le(m + at, 2), off = le(m + at + 4, 4);
    if (off > len || size > len - off)
        return NULL;
    *n = size;
    return m + off;
}

// what the process before the login hands to the one after it
struct login { uint32_t hello_len, reply_len, auth_len; uint64_t message_id; uint8_t challenge[8]; uint8_t raw, hello[1024], reply[1024], auth[8192]; };

// the key of the session if the login is right; user is the name that was sent
static bool verify(const struct login *l, char *user, size_t size, uint8_t key[16])
{
    const uint8_t *m = l->auth;
    size_t n = l->auth_len, nt_len, domain_len, name_len;
    const uint8_t *nt = field(m, n, 20, &nt_len), *domain = field(m, n, 28, &domain_len), *name = field(m, n, 36, &name_len);
    uint8_t hash[16], v2[16], proof[16], upper[512];
    if (n < 64 || nt == NULL || nt_len < 16 + 28 || name == NULL || name_len > sizeof(upper) || !from16(name, name_len, user, size))
        return false;
    // the user's hash
    char line[256], hex[33] = "";
    size_t ul = strlen(user);
    FILE *f = fopen(PASSWORDS, "r");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (ul > 0 && strncasecmp(line, user, ul) == 0 && line[ul] == ':' && strlen(line + ul + 1) >= 32)
        {
            memcpy(hex, line + ul + 1, 32);
            memcpy(user, line, ul); // as it is written here
        }
    if (f != NULL)
        fclose(f);
    for (int i = 0; i < 16; i++)
    {
        unsigned b = 0;
        if (sscanf(hex + (hex[0] != '\0' ? i * 2 : 0), "%2x", &b) != 1)
            return false;
        hash[i] = (uint8_t)b;
    }
    memcpy(upper, name, name_len);
    for (size_t i = 0; i + 1 < name_len; i += 2)
        if (upper[i + 1] == 0)
            upper[i] = (uint8_t)toupper(upper[i]);
    hmac(MBEDTLS_MD_MD5, hash, (struct part[]){ { upper, name_len }, { domain, domain_len } }, 2, v2);
    hmac(MBEDTLS_MD_MD5, v2, (struct part[]){ { l->challenge, 8 }, { nt + 16, nt_len - 16 } }, 2, proof);
    uint8_t wrong = 0;
    for (int i = 0; i < 16; i++)
        wrong |= proof[i] ^ nt[i];
    if (wrong != 0)
        return false;
    hmac(MBEDTLS_MD_MD5, v2, (struct part[]){ { proof, 16 } }, 1, key);
    // the client says in its (proven) answer whether it sealed the three messages against changes
    const uint8_t *av = nt + 16 + 28, *end = nt + nt_len;
    for (; end - av >= 4 && le(av, 2) != 0; av += 4 + le(av + 2, 2))
        if (le(av, 2) == 6 && end - av >= 8 && (le(av + 4, 4) & 2))
        {
            uint8_t none[16] = { 0 }, seal[16];
            if (n < 88)
                return false;
            hmac(MBEDTLS_MD_MD5, key, (struct part[]){ { l->hello, l->hello_len }, { l->reply, l->reply_len }, { m, 72 }, { none, 16 }, { m + 88, n - 88 } }, 5, seal);
            if (memcmp(seal, m + 72, 16) != 0)
                return false;
        }
    return true;
}

static size_t challenge_message(uint8_t *out, size_t room, const uint8_t challenge[8])
{
    char host[64] = "VELOS";
    gethostname(host, sizeof(host) - 1);
    struct out o = { out + 56, out + room, false };
    uint8_t name[128];
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    size_t n = to16(host, name, sizeof(name));
    put_bytes(&o, name, n);
    size_t info = (size_t)(o.at - out);
    for (int id = 1; id <= 4; id++) // machine and domain, short and long: all the same
        put(&o, (uint64_t)id, 2), put(&o, n, 2), put_bytes(&o, name, n);
    put(&o, 7, 2), put(&o, 8, 2), put(&o, filetime(&now), 8);
    put(&o, 0, 4);
    struct out h = { out, out + 56, false };
    put_bytes(&h, "NTLMSSP\0\2\0\0\0", 12);
    put(&h, n, 2), put(&h, n, 2), put(&h, 56, 4);
    put(&h, 0xA2828215 | 0x80000, 4); // UTF-16, NTLM, signing, session security, 128 bits, the information below, a version
    put_bytes(&h, challenge, 8);
    put(&h, 0, 8);
    put(&h, (size_t)(o.at - out) - info, 2), put(&h, (size_t)(o.at - out) - info, 2), put(&h, info, 4);
    put(&h, 0x0A | 0x0Full << 56, 8);
    return (size_t)(o.at - out);
}

// ---- SPNEGO: NTLM's messages in ASN.1 ----

static const uint8_t spnego_hello[] = { 0x60, 0x1C, 6, 6, 0x2B, 6, 1, 5, 5, 2, 0xA0, 0x12, 0x30, 0x10, 0xA0, 0x0E, 0x30, 0x0C, 6, 10, 0x2B, 6, 1, 4, 1, 0x82, 0x37, 2, 2, 10 };

static size_t der(uint8_t *out, uint8_t tag, const uint8_t *body, size_t n) // out may be body - 4 or anything apart
{
    out[0] = tag, out[1] = 0x82;
    memmove(out + 4, body, n);
    out[2] = (uint8_t)(n >> 8), out[3] = (uint8_t)n;
    return n + 4;
}

static size_t spnego_challenge(uint8_t *out, const uint8_t *msg, size_t n)
{
    static const uint8_t front[] = { 0xA0, 3, 10, 1, 1, 0xA1, 12, 6, 10, 0x2B, 6, 1, 4, 1, 0x82, 0x37, 2, 2, 10 };
    uint8_t body[2048];
    memcpy(body, front, sizeof(front));
    uint8_t token[1100];
    size_t k = der(token, 4, msg, n);
    k = sizeof(front) + der(body + sizeof(front), 0xA2, token, k);
    uint8_t whole[2048];
    k = der(whole, 0x30, body, k);
    return der(out, 0xA1, whole, k);
}

static const uint8_t spnego_done[] = { 0xA1, 7, 0x30, 5, 0xA0, 3, 10, 1, 0 };

// ---- messages ----

static int sock;
static uint8_t *in, *out_buf; // whole messages, without the 4 bytes of length
static uint8_t session_key[16], guid[16];
static bool logged_in;
static int credits = 1;

static bool read_all(int fd, void *buf, size_t n)
{
    for (uint8_t *p = buf; n > 0;)
    {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        p += r, n -= (size_t)r;
    }
    return true;
}

static bool write_all(int fd, const void *buf, size_t n)
{
    for (const uint8_t *p = buf; n > 0;)
    {
        ssize_t r = write(fd, p, n);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        p += r, n -= (size_t)r;
    }
    return true;
}

static void sign(uint8_t *m, size_t n, uint8_t out[16])
{
    static const uint8_t none[16];
    uint8_t full[32];
    hmac(MBEDTLS_MD_SHA256, session_key, (struct part[]){ { m, 48 }, { none, 16 }, { m + 64, n - 64 } }, 3, full);
    memcpy(out, full, 16);
}

// the next message: its length, 0 at the end of the connection
static size_t receive(void)
{
    uint8_t head[4];
    size_t n;
    if (!read_all(sock, head, 4) || head[0] != 0 || (n = (size_t)head[1] << 16 | (size_t)head[2] << 8 | head[3]) < 36 || n > MAX_MESSAGE || !read_all(sock, in, n))
        return 0;
    return n;
}

static bool send_out(size_t n)
{
    uint8_t *head = out_buf - 4;
    head[0] = 0, head[1] = (uint8_t)(n >> 16), head[2] = (uint8_t)(n >> 8), head[3] = (uint8_t)n;
    return write_all(sock, head, n + 4);
}

// the header of an answer to the message at q
static void header(uint8_t *r, const uint8_t *q, uint32_t status, uint32_t tree, uint64_t session)
{
    int charge = (int)le(q + 6, 2), want = (int)le(q + 14, 2), grant;
    credits -= charge > 0 ? charge : 1;
    grant = want < 1 ? 1 : want;
    grant = grant > MAX_CREDITS - credits ? MAX_CREDITS - credits : grant;
    grant = grant < 1 ? 1 : grant;
    credits += grant;
    memset(r, 0, 64);
    memcpy(r, "\xFESMB\x40\0", 6);
    memcpy(r + 6, q + 6, 2);
    memcpy(r + 8, &status, 4);
    memcpy(r + 12, q + 12, 2);
    memcpy(r + 14, &grant, 2);
    r[16] = (uint8_t)(F_RESPONSE | (q[16] & F_RELATED));
    memcpy(r + 24, q + 24, 8);
    memcpy(r + 36, &tree, 4);
    memcpy(r + 40, &session, 8);
}

static uint32_t negotiate(const uint8_t *q, size_t n, struct out *o)
{
    uint16_t dialect = 0;
    struct timespec now;
    if (q[0] == 0xFF) // SMB 1's way to ask whether there is something newer
        dialect = find(q, n, "SMB 2.???", 9) != NULL ? 0x02FF : find(q, n, "SMB 2.002", 9) != NULL ? 0x0202 : 0;
    else
        for (size_t i = 0; i < le(q + 66, 2) && 64 + 36 + i * 2 + 2 <= n; i++)
        {
            uint16_t d = (uint16_t)le(q + 64 + 36 + i * 2, 2);
            if ((d == 0x0202 || d == 0x0210) && d > dialect)
                dialect = d;
        }
    if (dialect == 0)
        return NOT_SUPPORTED_;
    clock_gettime(CLOCK_REALTIME, &now);
    put(o, 65, 2), put(o, 3, 2), put(o, dialect, 2), put(o, 0, 2); // signing: possible and required
    put_bytes(o, guid, 16);
    uint32_t most = dialect == 0x0202 ? 65536 : MAX_IO;
    put(o, dialect == 0x0202 ? 0 : 4, 4), put(o, most, 4), put(o, most, 4), put(o, most, 4);
    put(o, filetime(&now), 8), put(o, 0, 8);
    put(o, 64 + 64, 2), put(o, sizeof(spnego_hello), 2), put(o, 0, 4);
    put_bytes(o, spnego_hello, sizeof(spnego_hello));
    return OK_;
}

static void error_body(struct out *o)
{
    put(o, 9, 2), put(o, 0, 6), put(o, 0, 1);
}

// Until somebody has logged in: runs as nobody in an empty root, and only collects the three NTLM messages. The last one goes
// up the pipe, for the process that may read the passwords
static int stranger(int pipe_fd, const uint8_t challenge[8])
{
    static struct login l;
    memcpy(l.challenge, challenge, 8);
    signal(SIGALRM, SIG_DFL);
    alarm(60);
    for (size_t n; (n = receive()) > 0;)
    {
        bool old = in[0] == 0xFF && memcmp(in + 1, "SMB\x72", 4) == 0;
        if (!old && (n < 66 || memcmp(in, "\xFESMB", 4) != 0))
            return 1;
        uint8_t q[64] = { 0 };
        if (!old)
            memcpy(q, in, 64);
        struct out o = { out_buf + 64, out_buf + 4096, false };
        uint32_t status = ACCESS_DENIED;
        int command = old ? NEGOTIATE : (int)le(q + 12, 2);
        if (command == NEGOTIATE && (old || n >= 64 + 36))
            status = negotiate(in, n, &o);
        else if (command == SESSION_SETUP && n >= 64 + 24)
        {
            size_t at = le(in + 76, 2), len = le(in + 78, 2);
            const uint8_t *m = at <= n && len <= n - at ? find(in + at, len, "NTLMSSP", 8) : NULL;
            size_t left = m != NULL ? len - (size_t)(m - in - at) : 0;
            uint32_t type = left >= 12 ? (uint32_t)le(m + 8, 4) : 0;
            l.raw = m == in + at;
            if (type == 1 && left >= 16)
            {
                // SPNEGO puts nothing after the first message, NTLM's own length isn't in it: up to the end of what its fields name
                size_t used = 32, d, w;
                const uint8_t *df = field(m, left, 16, &d), *wf = field(m, left, 24, &w);
                used = left >= 40 && (le(m + 12, 4) & 0x02000000) ? 40 : left < 32 ? left : 32;
                if (df != NULL && d > 0 && (size_t)(df + d - m) > used)
                    used = (size_t)(df + d - m);
                if (wf != NULL && w > 0 && (size_t)(wf + w - m) > used)
                    used = (size_t)(wf + w - m);
                if (used > sizeof(l.hello))
                    return 1;
                memcpy(l.hello, m, used);
                l.hello_len = (uint32_t)used;
                l.reply_len = (uint32_t)challenge_message(l.reply, sizeof(l.reply), challenge);
                uint8_t blob[2048];
                size_t k = l.raw ? l.reply_len : spnego_challenge(blob, l.reply, l.reply_len);
                put(&o, 9, 2), put(&o, 0, 2), put(&o, 64 + 8, 2), put(&o, k, 2);
                put_bytes(&o, l.raw ? l.reply : blob, k);
                status = MORE_PROCESSING;
            }
            else if (type == 3 && l.reply_len != 0)
            {
                // its end: the farthest of its fields (a SPNEGO seal may follow)
                size_t used = 64;
                for (size_t f = 12; f <= 52; f += 8)
                {
                    size_t k;
                    const uint8_t *p = field(m, left, f, &k);
                    if (p != NULL && k > 0 && (size_t)(p + k - m) > used)
                        used = (size_t)(p + k - m);
                }
                if (used > left || used > sizeof(l.auth))
                    return 1;
                memcpy(l.auth, m, used);
                l.auth_len = (uint32_t)used;
                l.message_id = le(q + 24, 8);
                return write_all(pipe_fd, q, 64) && write_all(pipe_fd, &credits, sizeof(credits)) && write_all(pipe_fd, &l, sizeof(l)) ? 0 : 1;
            }
        }
        if (status != OK_ && status != MORE_PROCESSING)
            error_body(&o);
        header(out_buf, q, status, 0, command == SESSION_SETUP ? 1 : 0);
        if (!send_out((size_t)(o.at - out_buf)))
            return 1;
        if (status != OK_ && status != MORE_PROCESSING)
            return 1;
    }
    return 1;
}

// ---- files ----

struct open { bool used, directory, doomed, pipe, listed, may_write; int fd; uint32_t gen; struct share *share; char path[PATH_MAX], pattern[NAME_MAX + 1];
              struct dirent *names; size_t n, at; uint8_t *answer; size_t answer_len; };
static struct open opens[MAX_OPEN];
static struct share *trees[64]; // a share, or ipc
static struct share ipc = { .name = "IPC$" };

static uint32_t status_of(int err)
{
    switch (err)
    {
    case 0: return OK_;
    case ENOENT: return NOT_FOUND;
    case ENOTDIR: return PATH_NOT_FOUND;
    case EACCES: case EPERM: case EROFS: return ACCESS_DENIED;
    case EEXIST: return COLLISION;
    case EISDIR: return IS_DIRECTORY;
    case ENOTEMPTY: return DIRECTORY_NOT_EMPTY;
    case ENOSPC: case EDQUOT: return DISK_FULL;
    case EMFILE: case ENFILE: return TOO_MANY_OPEN;
    case EINVAL: return INVALID_PARAMETER;
    case ENAMETOOLONG: return NAME_INVALID;
    }
    return UNEXPECTED_IO;
}

// A name from the client ("dir\\file") as a path of ours: "/srv/films/dir/file". Each part is taken as it is written if there is
// such a file, otherwise as one that differs in case only. A part that leads out of the share, by a symlink, doesn't exist.
static uint32_t resolve(const struct share *s, char *name, char *out, bool *there)
{
    snprintf(out, PATH_MAX, "%s", s->path);
    size_t root = strlen(out);
    *there = true;
    for (char *save, *part = strtok_r(name, "\\", &save), *next; part != NULL; part = next)
    {
        next = strtok_r(NULL, "\\", &save);
        if (strcmp(part, ".") == 0 || strcmp(part, "..") == 0 || strpbrk(part, "/:*?\"<>|") != NULL || strlen(part) > NAME_MAX)
            return NAME_INVALID;
        size_t n = strlen(out);
        struct stat st;
        if (n + strlen(part) + 2 > PATH_MAX)
            return NAME_INVALID;
        if (strcmp(out, "/") == 0)
            n = 0;
        sprintf(out + n, "/%s", part);
        if (lstat(out, &st) < 0)
        {
            out[n] = '\0';
            DIR *d = opendir(n == 0 ? "/" : out);
            bool found = false;
            for (struct dirent *e; d != NULL && !found && (e = readdir(d)) != NULL;)
                if (strcasecmp(e->d_name, part) == 0 && n + strlen(e->d_name) + 2 <= PATH_MAX)
                    sprintf(out + n, "/%s", e->d_name), found = true;
            if (d != NULL)
                closedir(d);
            if (!found)
            {
                out[n] = '\0';
                sprintf(out + n, "/%s", part);
                *there = false;
                return next == NULL ? OK_ : PATH_NOT_FOUND;
            }
            if (lstat(out, &st) < 0)
                return NOT_FOUND;
        }
        if (S_ISLNK(st.st_mode))
        {
            char real[PATH_MAX];
            if (realpath(out, real) == NULL || strncmp(real, s->path, root) != 0 || (root > 1 && real[root] != '/' && real[root] != '\0'))
                return NOT_FOUND;
            strcpy(out, real);
        }
    }
    return OK_;
}

static uint32_t attributes(const struct stat *st, const char *path)
{
    const char *name = strrchr(path, '/');
    uint32_t a = S_ISDIR(st->st_mode) ? 0x10 : 0x20;
    if (name != NULL && name[1] == '.' && name[2] != '\0' && name[2] != '.')
        a |= 2; // hidden, as here
    if (!S_ISDIR(st->st_mode) && !(st->st_mode & 0200))
        a |= 1;
    return a;
}

static void put_times(struct out *o, const struct stat *st)
{
    const struct timespec *born = st->st_mtim.tv_sec < st->st_ctim.tv_sec ? &st->st_mtim : &st->st_ctim; // the earliest that is known
    put(o, filetime(born), 8), put(o, filetime(&st->st_atim), 8), put(o, filetime(&st->st_mtim), 8), put(o, filetime(&st->st_ctim), 8);
}

static uint64_t size_of(const struct stat *st)
{
    return S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_size;
}

static struct open *open_new(uint64_t *id)
{
    static uint32_t gen;
    for (uint32_t i = 0; i < MAX_OPEN; i++)
        if (!opens[i].used)
        {
            opens[i] = (struct open){ .used = true, .fd = -1, .gen = ++gen };
            *id = (uint64_t)gen << 32 | (i + 1);
            return &opens[i];
        }
    return NULL;
}

static uint64_t last_id; // the file a related message means

static struct open *open_of(const uint8_t *p)
{
    uint64_t id = le(p + 8, 8);
    if (id == UINT64_MAX)
        id = last_id;
    uint32_t i = (uint32_t)id;
    if (i < 1 || i > MAX_OPEN || !opens[i - 1].used || opens[i - 1].gen != id >> 32)
        return NULL;
    last_id = id;
    return &opens[i - 1];
}

static uint32_t open_close(struct open *f)
{
    uint32_t status = OK_;
    if (f->fd >= 0)
        close(f->fd);
    if (f->doomed && (f->directory ? rmdir(f->path) : unlink(f->path)) < 0)
        status = status_of(errno);
    free(f->names);
    free(f->answer);
    f->used = false;
    return status;
}

static bool look(const struct open *f, struct stat *st)
{
    return (f->fd >= 0 ? fstat(f->fd, st) : stat(f->path, st)) == 0;
}

static uint32_t do_create(const uint8_t *q, size_t n, struct share *s, struct out *o)
{
    char name[PATH_MAX], path[PATH_MAX];
    size_t at = le(q + 64 + 44, 2), len = le(q + 64 + 46, 2);
    uint32_t access_ = (uint32_t)le(q + 64 + 24, 4), attr = (uint32_t)le(q + 64 + 28, 4), how = (uint32_t)le(q + 64 + 36, 4), options = (uint32_t)le(q + 64 + 40, 4);
    if ((len > 0 && (at > n || len > n - at)) || !from16(q + at, len > 0 ? len : 0, name, sizeof(name)) || how > 5)
        return INVALID_PARAMETER;
    uint64_t id;
    struct open *f;
    if (s == &ipc)
    {
        if (strcasecmp(name[0] == '\\' ? name + 1 : name, "srvsvc") != 0)
            return NOT_FOUND;
        if ((f = open_new(&id)) == NULL)
            return TOO_MANY_OPEN;
        f->pipe = true;
        f->share = s;
        put(o, 89, 2), put(o, 0, 2), put(o, 1, 4);
        for (int i = 0; i < 6; i++)
            put(o, 0, 8);
        put(o, 0x80, 4), put(o, 0, 4), put(o, id, 8), put(o, id, 8), put(o, 0, 8);
        last_id = id;
        return OK_;
    }
    bool there, wants_write = access_ & (0x2 | 0x4 | 0x10000000 | 0x40000000), deletes = access_ & (0x10000 | 0x10000000), created = false;
    uint32_t status = resolve(s, name, path, &there);
    struct stat st;
    if (status != OK_)
        return status;
    if (!there && (how == 1 || how == 4))
        return NOT_FOUND;
    if (there && how == 2)
        return COLLISION;
    if (s->ro && (!there || wants_write || how == 0 || how >= 4 || (options & 0x1000)))
        return ACCESS_DENIED;
    if (!there)
    {
        int fd = -1;
        if (options & 1)
        {
            if (mkdir(path, 0777) < 0)
                return status_of(errno);
        }
        else if ((fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, attr & 1 ? 0444 : 0666)) < 0)
            return status_of(errno);
        close(fd);
        created = true;
    }
    if (stat(path, &st) < 0)
        return status_of(errno);
    if (S_ISDIR(st.st_mode) && (options & 0x40))
        return IS_DIRECTORY;
    if (!S_ISDIR(st.st_mode) && (options & 1))
        return NOT_A_DIRECTORY;
    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
        return ACCESS_DENIED;
    int fd = -1;
    bool empties = there && (how == 0 || how >= 4);
    if (S_ISREG(st.st_mode))
    {
        bool most = access_ & 0x02000000; // as much as may be
        int flags = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        if (wants_write || empties || (most && !s->ro))
            fd = open(path, O_RDWR | flags | (empties ? O_TRUNC : 0));
        if (fd < 0 && (wants_write || empties) && !(errno == EACCES && !(access_ & 1) && (fd = open(path, O_WRONLY | flags | (empties ? O_TRUNC : 0))) >= 0))
            return status_of(errno);
        if (fd < 0 && (fd = open(path, O_RDONLY | flags)) < 0 && (access_ & (1 | 0x20 | 0x80000000)))
            return status_of(errno); // without these it only asks about the file
        fstat(fd >= 0 ? fd : -1, &st);
    }
    if ((f = open_new(&id)) == NULL)
        return close(fd), TOO_MANY_OPEN;
    f->fd = fd;
    f->share = s;
    f->directory = S_ISDIR(st.st_mode);
    f->may_write = !s->ro;
    f->doomed = (options & 0x1000) && deletes;
    strcpy(f->path, path);
    put(o, 89, 2), put(o, 0, 2), put(o, created ? 2 : empties ? how == 0 ? 0 : 3 : 1, 4);
    put_times(o, &st);
    put(o, (uint64_t)st.st_blocks * 512, 8), put(o, size_of(&st), 8), put(o, attributes(&st, path), 4), put(o, 0, 4);
    put(o, id, 8), put(o, id, 8), put(o, 0, 8);
    last_id = id;
    return OK_;
}

// "*", "?" and the odd ones Windows makes of them for old programs
static bool matches(const char *p, const char *s)
{
    for (; *p != '\0'; p++, s++)
    {
        if (*p == '*' || *p == '<')
        {
            while (p[1] == '*' || p[1] == '<')
                p++;
            for (const char *t = s;; t++)
                if (matches(p + 1, t))
                    return true;
                else if (*t == '\0')
                    return false;
        }
        if (*p == '"' && *s == '\0')
            return matches(p + 1, s);
        if (*s == '\0')
            return *p == '>' && matches(p + 1, s);
        if (*p != '?' && *p != '>' && !(*p == '"' && *s == '.') && tolower((unsigned char)*p) != tolower((unsigned char)*s))
            return false;
    }
    return *s == '\0';
}

static uint32_t do_query_directory(const uint8_t *q, size_t n, struct out *o)
{
    struct open *f = open_of(q + 64 + 8);
    int class = q[64 + 2], flags = q[64 + 3];
    size_t at = le(q + 64 + 24, 2), len = le(q + 64 + 26, 2), room = le(q + 64 + 28, 4);
    static const struct { int class, fixed; } kinds[] = { { 1, 64 }, { 2, 68 }, { 3, 94 }, { 12, 12 }, { 37, 104 }, { 38, 80 } };
    int fixed = 0;
    for (int i = 0; i < 6; i++)
        if (kinds[i].class == class)
            fixed = kinds[i].fixed;
    if (f == NULL)
        return FILE_CLOSED;
    if (!f->directory || (len > 0 && (at > n || len > n - at)))
        return INVALID_PARAMETER;
    if (fixed == 0)
        return INVALID_INFO_CLASS;
    if (!f->listed || (flags & (1 | 0x10)))
    {
        if (!f->listed || (flags & 0x10))
            if (!from16(q + at, len, f->pattern, sizeof(f->pattern)))
                return NAME_INVALID;
        DIR *d = opendir(f->path);
        if (d == NULL)
            return status_of(errno);
        free(f->names);
        f->names = NULL;
        f->n = f->at = 0;
        size_t space = 0;
        for (struct dirent *e; (e = readdir(d)) != NULL;)
        {
            if (!matches(f->pattern[0] != '\0' ? f->pattern : "*", e->d_name))
                continue;
            if (f->n == space && (f->names = realloc(f->names, (space = space * 2 + 32) * sizeof(*e))) == NULL)
                exit(1);
            size_t k = offsetof(struct dirent, d_name) + strlen(e->d_name) + 1;
            memcpy(&f->names[f->n++], e, k);
        }
        closedir(d);
        if (f->n == 0 && !f->listed)
            return NOT_FOUND;
        f->listed = true;
    }
    put(o, 9, 2), put(o, 64 + 8, 2);
    uint8_t *length = o->at;
    put(o, 0, 4);
    uint8_t *start = o->at, *last = NULL;
    if (room < (size_t)(o->end - o->at))
        o->end = o->at + room;
    for (; f->at < f->n; f->at++)
    {
        const char *name = f->names[f->at].d_name;
        char path[PATH_MAX];
        uint8_t wide[NAME_MAX * 2 + 2];
        size_t k = to16(name, wide, sizeof(wide)), pad = (size_t)(-(o->at - start) & 7);
        struct stat st;
        if (snprintf(path, sizeof(path), "%s/%s", strcmp(f->path, "/") == 0 ? "" : f->path, name) >= PATH_MAX
            || (stat(path, &st) < 0 && lstat(path, &st) < 0))
            continue; // gone meanwhile
        if ((size_t)(o->end - o->at) < pad + (size_t)fixed + k)
            break;
        o->at += pad;
        uint8_t *e = o->at;
        if (last != NULL)
            memcpy(last, &(uint32_t){ (uint32_t)(e - last) }, 4);
        last = e;
        memset(e, 0, (size_t)fixed);
        struct out x = { e + 8, e + fixed, false };
        if (class != 12)
        {
            put_times(&x, &st);
            put(&x, size_of(&st), 8), put(&x, (uint64_t)st.st_blocks * 512, 8), put(&x, attributes(&st, path), 4);
        }
        put(&x, k, 4);
        if (class == 37 || class == 38)
            memcpy(e + fixed - 8, &st.st_ino, 8);
        memcpy(e + fixed, wide, k);
        o->at = e + fixed + k;
        if (flags & 2)
        {
            f->at++;
            break;
        }
    }
    uint32_t used = (uint32_t)(o->at - start);
    memcpy(length, &used, 4);
    return last != NULL ? OK_ : f->at < f->n ? INFO_LENGTH_MISMATCH : NO_MORE_FILES;
}

static uint32_t do_query_info(const uint8_t *q, struct out *o)
{
    struct open *f = open_of(q + 64 + 24);
    int type = q[64 + 2], class = q[64 + 3];
    size_t room = le(q + 64 + 4, 4);
    struct stat st;
    struct statvfs v;
    if (f == NULL)
        return FILE_CLOSED;
    if (f->pipe)
        return NOT_SUPPORTED_;
    if (!look(f, &st))
        return status_of(errno);
    put(o, 9, 2), put(o, 64 + 8, 2);
    uint8_t *length = o->at;
    put(o, 0, 4);
    uint8_t *start = o->at;
    uint32_t attr = attributes(&st, f->path);
    if (type == 1)
    {
        const char *name = f->path + strlen(f->share->path);
        char wire[PATH_MAX];
        snprintf(wire, sizeof(wire), "%s", name[0] == '/' ? name + 1 : name);
        for (char *c = wire; *c; c++)
            *c = *c == '/' ? '\\' : *c;
        if (class == 4 || class == 18)
            put_times(o, &st), put(o, attr, 8);
        if (class == 5 || class == 18)
            put(o, (uint64_t)st.st_blocks * 512, 8), put(o, size_of(&st), 8), put(o, st.st_nlink, 4), put(o, f->doomed, 1), put(o, f->directory, 1), put(o, 0, 2);
        if (class == 6 || class == 18)
            put(o, st.st_ino, 8);
        if (class == 7 || class == 18)
            put(o, 0, 4); // extended attributes
        if (class == 8 || class == 18)
            put(o, f->may_write ? 0x1F01FF : 0x1200A9, 4);
        if (class == 14 || class == 18)
            put(o, 0, 8); // position
        if (class == 16 || class == 18)
            put(o, 0, 4); // mode
        if (class == 17 || class == 18)
            put(o, 0, 4); // alignment
        if (class == 18 || class == 48 || class == 9)
        {
            uint8_t *at = o->at;
            put(o, 0, 4);
            if (class != 48)
                put(o, '\\', 2);
            put16(o, wire);
            if (!o->bad)
                memcpy(at, &(uint32_t){ (uint32_t)(o->at - at - 4) }, 4);
        }
        if (class == 22 && !f->directory) // the one stream there is
        {
            put(o, 0, 4), put(o, 14, 4), put(o, size_of(&st), 8), put(o, (uint64_t)st.st_blocks * 512, 8);
            put16(o, "::$DATA");
        }
        if (class == 34)
            put_times(o, &st), put(o, (uint64_t)st.st_blocks * 512, 8), put(o, size_of(&st), 8), put(o, attr, 8);
        if (class == 35)
            put(o, attr, 8);
        if (o->at == start && class != 22)
            return INVALID_INFO_CLASS;
    }
    else if (type == 2)
    {
        if (statvfs(f->share->path, &v) < 0)
            return status_of(errno);
        uint32_t per = (uint32_t)(v.f_frsize / 512);
        if (class == 1)
        {
            uint8_t wide[128];
            size_t k = to16(f->share->name, wide, sizeof(wide));
            put(o, 0, 8), put(o, st.st_dev ^ 0x56454C4F, 4), put(o, k, 4), put(o, 0, 2), put_bytes(o, wide, k);
        }
        else if (class == 3)
            put(o, v.f_blocks, 8), put(o, v.f_bavail, 8), put(o, per, 4), put(o, 512, 4);
        else if (class == 4)
            put(o, 7, 4), put(o, 0x20, 4);
        else if (class == 5)
        {
            put(o, 0x2 | 0x4 | (f->share->ro ? 0x80000 : 0), 4), put(o, NAME_MAX, 4), put(o, 8, 4); // keeps case, UTF-16
            put16(o, "NTFS"); // Windows programs look for this name before they use long files
        }
        else if (class == 7)
            put(o, v.f_blocks, 8), put(o, v.f_bavail, 8), put(o, v.f_bfree, 8), put(o, per, 4), put(o, 512, 4);
        else if (class == 11)
            put(o, 512, 4), put(o, 4096, 4), put(o, 4096, 4), put(o, 4096, 4), put(o, 0, 4), put(o, 0, 8);
        else
            return INVALID_INFO_CLASS;
    }
    else if (type == 3) // everybody may everything, says the list: what really goes is told when a file is opened
    {
        static const uint8_t all[] = { 1, 0, 4, 0x80, 20, 0, 0, 0, 32, 0, 0, 0, 0, 0, 0, 0, 44, 0, 0, 0,
                                       1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
                                       2, 0, 28, 0, 1, 0, 0, 0, 0, 3, 20, 0, 0xFF, 1, 0x1F, 0, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 };
        if (room < sizeof(all))
        {
            o->at = length - 4;
            return 0xC0000023; // too small; shortcut: without the length it should be
        }
        put_bytes(o, all, sizeof(all));
    }
    else
        return NOT_SUPPORTED_;
    uint32_t used = (uint32_t)(o->at - start);
    bool cut = used > room;
    if (cut)
        used = (uint32_t)room, o->at = start + room;
    memcpy(length, &used, 4);
    return cut ? BUFFER_OVERFLOW_ : OK_;
}

static uint32_t do_set_info(const uint8_t *q, size_t n, struct out *o)
{
    struct open *f = open_of(q + 64 + 16);
    int type = q[64 + 2], class = q[64 + 3];
    size_t len = le(q + 64 + 4, 4), at = le(q + 64 + 8, 2);
    const uint8_t *d = q + at;
    struct stat st;
    if (f == NULL)
        return FILE_CLOSED;
    if (f->pipe || at > n || len > n - at)
        return INVALID_PARAMETER;
    if (!f->may_write)
        return ACCESS_DENIED;
    put(o, 2, 2);
    if (type == 3)
        return OK_; // no ACLs: programs that copy them go on
    if (type != 1)
        return NOT_SUPPORTED_;
    if (class == 4 && len >= 36)
    {
        struct timespec t[2] = { from_filetime(le(d + 8, 8)), from_filetime(le(d + 16, 8)) };
        uint32_t attr = (uint32_t)le(d + 32, 4);
        if ((t[0].tv_nsec != UTIME_OMIT || t[1].tv_nsec != UTIME_OMIT) && utimensat(AT_FDCWD, f->path, t, 0) < 0)
            return status_of(errno);
        if (attr != 0 && !f->directory && look(f, &st) && (attr & 1) != !(st.st_mode & 0200)
            && chmod(f->path, attr & 1 ? st.st_mode & 0555 : (st.st_mode & 0777) | 0200) < 0)
            return status_of(errno);
        return OK_;
    }
    if ((class == 13 || class == 64) && len >= 1)
    {
        f->doomed = d[0] & 1;
        if (f->doomed && f->directory) // it is told now, not when the file is closed
        {
            DIR *dir = opendir(f->path);
            int names = 0;
            while (dir != NULL && readdir(dir) != NULL)
                names++;
            if (dir != NULL)
                closedir(dir);
            if (names > 2)
                return f->doomed = false, DIRECTORY_NOT_EMPTY;
        }
        return OK_;
    }
    if ((class == 10 || class == 11 || class == 65) && len >= 20)
    {
        char name[PATH_MAX], to[PATH_MAX];
        size_t k = le(d + 16, 4);
        bool there;
        if (k > len - 20 || !from16(d + 20, k, name, sizeof(name)))
            return INVALID_PARAMETER;
        uint32_t status = resolve(f->share, name, to, &there);
        if (status != OK_)
            return status;
        // the same file in another spelling: the name it asked for, not the one that was found
        char *slash = strrchr(to, '/'), *want = name;
        struct stat a, b;
        if (there && stat(f->path, &a) == 0 && stat(to, &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev)
        {
            for (char *p = want = name; p < name + sizeof(name) && *p; p += strlen(p) + 1) // strtok_r cut it up: its last part
                want = p;
            if (strlen(want) == strlen(slash + 1))
                strcpy(slash + 1, want);
        }
        else if (there && !(d[0] & 1))
            return COLLISION;
        if ((class == 11 ? link(f->path, to) : rename(f->path, to)) < 0)
            return status_of(errno);
        if (class != 11)
        {
            size_t old = strlen(f->path);
            char from[PATH_MAX];
            strcpy(from, f->path);
            for (int i = 0; i < MAX_OPEN; i++) // what is open below it moved too
                if (opens[i].used && strncmp(opens[i].path, from, old) == 0 && (opens[i].path[old] == '/' || opens[i].path[old] == '\0'))
                {
                    char rest[PATH_MAX];
                    strcpy(rest, opens[i].path + old);
                    if (strlen(to) + strlen(rest) < PATH_MAX)
                        sprintf(opens[i].path, "%s%s", to, rest);
                }
        }
        return OK_;
    }
    if (class == 19) // room to keep for it: only shrinking means something
        return len < 8 || f->fd < 0 || !look(f, &st) ? INVALID_PARAMETER : le(d, 8) < (uint64_t)st.st_size && ftruncate(f->fd, (off_t)le(d, 8)) < 0 ? status_of(errno) : OK_;
    if (class == 20)
        return len < 8 || f->fd < 0 || le(d, 8) > INT64_MAX ? INVALID_PARAMETER : ftruncate(f->fd, (off_t)le(d, 8)) < 0 ? status_of(errno) : OK_;
    return class == 14 || class == 16 ? OK_ : INVALID_INFO_CLASS;
}

// ---- the list of shares: a remote procedure call through the pipe "srvsvc" ----

static bool may_use(const struct share *s, const char *user)
{
    char list[sizeof(s->users)];
    strcpy(list, s->users);
    for (char *save, *u = strtok_r(list, ",", &save); u != NULL; u = strtok_r(NULL, ",", &save))
        if (strcmp(u, "*") == 0 || strcmp(u, user) == 0)
            return true;
    return false;
}

static char user_name[128];

static void put_ndr_text(struct out *o, const char *s)
{
    uint8_t wide[256];
    size_t k = to16(s, wide, sizeof(wide) - 2) / 2 + 1;
    memset(wide + k * 2 - 2, 0, 2);
    put(o, k, 4), put(o, 0, 4), put(o, k, 4);
    put_bytes(o, wide, k * 2);
    if (k & 1)
        put(o, 0, 2);
}

static uint32_t pipe_ask(struct open *f, const uint8_t *d, size_t n)
{
    static uint8_t buf[8192];
    struct out o = { buf + 16, buf + sizeof(buf), false };
    int type;
    free(f->answer);
    f->answer = NULL;
    f->answer_len = 0;
    if (n < 24)
        return INVALID_PARAMETER;
    if (d[2] == 11) // bind
    {
        type = 12;
        put(&o, 4280, 2), put(&o, 4280, 2), put(&o, 0x53F0, 4);
        put(&o, 13, 2), put_bytes(&o, "\\PIPE\\srvsvc", 13);
        while ((o.at - buf) & 3)
            put(&o, 0, 1);
        put(&o, 1, 4), put(&o, 0, 4); // accepted, with NDR
        put_bytes(&o, "\x04\x5D\x88\x8A\xEB\x1C\xC9\x11\x9F\xE8\x08\x00\x2B\x10\x48\x60\x02\0\0\0", 20);
    }
    else if (d[2] == 0 && le(d + 22, 2) == 15) // NetrShareEnum
    {
        type = 2;
        int all = 0;
        for (int i = 0; i < nshares; i++)
            all += may_use(&shares[i], user_name);
        put(&o, 0, 8); // length and context
        uint8_t *stub = o.at;
        put(&o, 1, 4), put(&o, 1, 4), put(&o, 0x20000, 4), put(&o, (uint64_t)all, 4), put(&o, 0x20004, 4), put(&o, (uint64_t)all, 4);
        for (int i = 0; i < all; i++)
            put(&o, 0x20010 + (uint64_t)i * 8, 4), put(&o, 0, 4), put(&o, 0x20014 + (uint64_t)i * 8, 4);
        for (int i = 0; i < nshares; i++)
            if (may_use(&shares[i], user_name))
                put_ndr_text(&o, shares[i].name), put_ndr_text(&o, "");
        put(&o, (uint64_t)all, 4), put(&o, 0, 4), put(&o, 0, 4);
        memcpy(stub - 8, &(uint32_t){ (uint32_t)(o.at - stub) }, 4);
    }
    else
    {
        type = 3; // a fault: no such procedure
        put(&o, 0, 8), put(&o, 0x1C010002, 4), put(&o, 0, 4);
    }
    struct out h = { buf, buf + 16, false };
    put(&h, 5, 2), put(&h, (uint64_t)type, 1), put(&h, 3, 1), put(&h, 0x10, 4), put(&h, (uint64_t)(o.at - buf), 2), put(&h, 0, 2);
    put_bytes(&h, d + 12, 4);
    if (o.bad)
        return UNEXPECTED_IO;
    f->answer_len = (size_t)(o.at - buf);
    f->answer = malloc(f->answer_len);
    memcpy(f->answer, buf, f->answer_len);
    return OK_;
}

static size_t pipe_take(struct open *f, struct out *o, size_t room)
{
    size_t n = f->answer_len < room ? f->answer_len : room;
    put_bytes(o, f->answer, n);
    f->answer_len -= n;
    if (f->answer_len > 0)
        memmove(f->answer, f->answer + n, f->answer_len);
    return n;
}

// ---- after the login ----

static uint32_t do_lock(const uint8_t *q, size_t n, struct out *o)
{
    struct open *f = open_of(q + 64 + 8);
    size_t count = le(q + 64 + 2, 2);
    if (f == NULL)
        return FILE_CLOSED;
    if (f->fd < 0 || count == 0 || 64 + 24 + count * 24 > n)
        return INVALID_PARAMETER;
    for (size_t i = 0; i < count; i++)
    {
        const uint8_t *l = q + 64 + 24 + i * 24;
        uint64_t at = le(l, 8), len = le(l + 8, 8);
        uint32_t flags = (uint32_t)le(l + 16, 4);
        if (at > INT64_MAX || len == 0)
            continue; // Office locks bytes past any file, to tell programs apart; here they mean nothing
        // these are fcntl's: they hold between connections and against VEL OS's own programs that ask
        struct flock w = { .l_type = flags & 4 ? F_UNLCK : flags & 2 ? F_WRLCK : F_RDLCK, .l_whence = SEEK_SET, .l_start = (off_t)at,
                           .l_len = len > INT64_MAX - at ? 0 : (off_t)len };
        if (fcntl(f->fd, F_SETLK, &w) < 0 && !(errno == EBADF && !(flags & 4))) // (a write lock on a file open for reading)
        {
            for (size_t k = 0; k < i; k++)
            {
                w = (struct flock){ .l_type = F_UNLCK, .l_whence = SEEK_SET, .l_start = (off_t)le(q + 64 + 24 + k * 24, 8), .l_len = (off_t)le(q + 64 + 24 + k * 24 + 8, 8) };
                fcntl(f->fd, F_SETLK, &w);
            }
            return LOCK_NOT_GRANTED;
        }
    }
    put(o, 4, 2), put(o, 0, 2);
    return OK_;
}

static uint32_t do_ioctl(const uint8_t *q, size_t n, struct out *o)
{
    uint32_t code = (uint32_t)le(q + 64 + 4, 4);
    size_t at = le(q + 64 + 24, 4), len = le(q + 64 + 28, 4), room = le(q + 64 + 44, 4);
    if (at > n || len > n - at)
        return INVALID_PARAMETER;
    put(o, 49, 2), put(o, 0, 2), put(o, code, 4), put_bytes(o, q + 64 + 8, 16);
    put(o, 64 + 48, 4), put(o, 0, 4), put(o, 64 + 48, 4);
    uint8_t *length = o->at;
    put(o, 0, 4), put(o, 0, 8);
    uint8_t *start = o->at;
    if (code == 0x140204) // what was agreed at the start, now signed: nobody in between made it weaker
        put(o, 4, 4), put_bytes(o, guid, 16), put(o, 3, 2), put(o, 0x0210, 2);
    else if (code == 0x11C017)
    {
        struct open *f = open_of(q + 64 + 8);
        uint32_t status = f == NULL ? FILE_CLOSED : !f->pipe ? INVALID_REQUEST : pipe_ask(f, q + at, len);
        if (status != OK_)
            return status;
        pipe_take(f, o, room);
        memcpy(length, &(uint32_t){ (uint32_t)(o->at - start) }, 4);
        return f->answer_len > 0 ? BUFFER_OVERFLOW_ : OK_;
    }
    else
        return code == 0x60194 || code == 0x601B0 ? NOT_FOUND : INVALID_REQUEST; // (no DFS here)
    memcpy(length, &(uint32_t){ (uint32_t)(o->at - start) }, 4);
    return OK_;
}

// one request: fills in the answer's body
static uint32_t request(const uint8_t *q, size_t n, uint32_t *tree, struct out *o)
{
    static const uint8_t fixed[] = { 36, 24, 4, 8, 4, 56, 24, 24, 48, 48, 24, 56, 4, 4, 32, 32, 40, 32 };
    int command = (int)le(q + 12, 2);
    if (command > SET_INFO || n < 64 + (size_t)fixed[command])
        return INVALID_PARAMETER;
    struct share *s = *tree >= 1 && *tree <= 64 ? trees[*tree - 1] : NULL;
    if (command >= TREE_DISCONNECT && command != ECHO_ && s == NULL)
        return NETWORK_NAME_DELETED;
    struct open *f;
    struct stat st;
    switch (command)
    {
    case LOGOFF:
    case ECHO_:
        put(o, 4, 2), put(o, 0, 2);
        return OK_;
    case TREE_CONNECT:
    {
        char name[256];
        size_t at = le(q + 64 + 4, 2), len = le(q + 64 + 6, 2);
        if (at > n || len > n - at || !from16(q + at, len, name, sizeof(name)))
            return INVALID_PARAMETER;
        char *slash = strrchr(name, '\\');
        const char *want = slash != NULL ? slash + 1 : name;
        s = strcasecmp(want, "IPC$") == 0 ? &ipc : NULL;
        for (int i = 0; i < nshares && s == NULL; i++)
            if (strcasecmp(shares[i].name, want) == 0)
                s = &shares[i];
        if (s == NULL)
            return BAD_NETWORK_NAME;
        if (s != &ipc && !may_use(s, user_name))
            return ACCESS_DENIED;
        for (uint32_t i = 0; i < 64; i++)
            if (trees[i] == NULL)
            {
                trees[i] = s;
                *tree = i + 1;
                put(o, 16, 2), put(o, s == &ipc ? 2 : 1, 2), put(o, s == &ipc ? 0x30 : 0, 4), put(o, 0, 4), put(o, s->ro ? 0x1200A9 : 0x1F01FF, 4);
                return OK_;
            }
        return TOO_MANY_OPEN;
    }
    case TREE_DISCONNECT:
        for (int i = 0; i < MAX_OPEN; i++)
            if (opens[i].used && opens[i].share == s)
                open_close(&opens[i]);
        trees[*tree - 1] = NULL;
        put(o, 4, 2), put(o, 0, 2);
        return OK_;
    case CREATE:
        return do_create(q, n, s, o);
    case CLOSE:
    {
        if ((f = open_of(q + 64 + 8)) == NULL)
            return FILE_CLOSED;
        bool tell = (q[64 + 2] & 1) && !f->pipe && look(f, &st);
        put(o, 60, 2), put(o, tell, 2), put(o, 0, 4);
        if (tell)
            put_times(o, &st), put(o, (uint64_t)st.st_blocks * 512, 8), put(o, size_of(&st), 8), put(o, attributes(&st, f->path), 4);
        else
            memset(o->at, 0, 52), o->at += 52;
        return open_close(f);
    }
    case FLUSH:
        if ((f = open_of(q + 64 + 8)) == NULL)
            return FILE_CLOSED;
        if (f->fd >= 0 && fsync(f->fd) < 0)
            return status_of(errno);
        put(o, 4, 2), put(o, 0, 2);
        return OK_;
    case READ:
    {
        size_t want = le(q + 64 + 4, 4);
        uint64_t at = le(q + 64 + 8, 8);
        if ((f = open_of(q + 64 + 16)) == NULL)
            return FILE_CLOSED;
        want = want < MAX_IO ? want : MAX_IO;
        put(o, 17, 2), put(o, 64 + 16, 2);
        uint8_t *length = o->at;
        put(o, 0, 4), put(o, 0, 8);
        ssize_t got;
        if (f->pipe)
            got = (ssize_t)pipe_take(f, o, want);
        else if (f->fd < 0)
            return f->directory ? INVALID_REQUEST : ACCESS_DENIED;
        else if ((got = at > INT64_MAX ? 0 : pread(f->fd, o->at, want < (size_t)(o->end - o->at) ? want : (size_t)(o->end - o->at), (off_t)at)) > 0)
            o->at += got;
        if (got < 0)
            return status_of(errno);
        if (got == 0 && want > 0)
            return END_OF_FILE_;
        memcpy(length, &(uint32_t){ (uint32_t)got }, 4);
        return OK_;
    }
    case WRITE:
    {
        size_t from = le(q + 64 + 2, 2), len = le(q + 64 + 4, 4);
        uint64_t at = le(q + 64 + 8, 8);
        if ((f = open_of(q + 64 + 16)) == NULL)
            return FILE_CLOSED;
        if (from > n || len > n - from)
            return INVALID_PARAMETER;
        if (f->pipe)
        {
            uint32_t status = pipe_ask(f, q + from, len);
            if (status != OK_)
                return status;
        }
        else if (f->fd < 0 || !f->may_write)
            return ACCESS_DENIED;
        else
            for (size_t done = 0; done < len;)
            {
                ssize_t w = at + done > INT64_MAX ? (errno = EINVAL, -1) : pwrite(f->fd, q + from + done, len - done, (off_t)(at + done));
                if (w <= 0)
                    return status_of(w == 0 ? ENOSPC : errno == EBADF ? EACCES : errno);
                done += (size_t)w;
            }
        put(o, 17, 2), put(o, 0, 2), put(o, len, 4), put(o, 0, 8);
        return OK_;
    }
    case LOCK:
        return do_lock(q, n, o);
    case IOCTL:
        return do_ioctl(q, n, o);
    case QUERY_DIRECTORY:
        return do_query_directory(q, n, o);
    case QUERY_INFO:
        return do_query_info(q, o);
    case SET_INFO:
        return do_set_info(q, n, o);
    }
    return NOT_SUPPORTED_;
}

// a frame may hold several messages, each naming the next
static bool serve_frame(size_t n)
{
    uint8_t *q = in, *r = out_buf;
    uint32_t tree = 0, before = OK_;
    bool any = false;
    for (;;)
    {
        size_t left = (size_t)(in + n - q), next = left >= 64 ? le(q + 20, 4) : 0, len = next != 0 ? next : left;
        if (left < 64 || memcmp(q, "\xFESMB", 4) != 0 || next > left || (next & 7) != 0 || (next != 0 && next < 64))
            return false;
        uint8_t mine[16], theirs[16];
        memcpy(theirs, q + 48, 16);
        sign(q, len, mine);
        if (!(q[16] & F_SIGNED) || memcmp(mine, theirs, 16) != 0)
            return false; // not from who logged in
        int command = (int)le(q + 12, 2);
        bool related = q[16] & F_RELATED;
        if (!related)
            tree = (uint32_t)le(q + 36, 4);
        if (command != CANCEL)
        {
            struct out o = { r + 64, out_buf + MAX_MESSAGE, false };
            uint32_t status = related && before != OK_ && before != BUFFER_OVERFLOW_ && command != CREATE ? before : request(q, len, &tree, &o);
            if (o.bad)
                status = UNEXPECTED_IO;
            if (status != OK_ && status != BUFFER_OVERFLOW_)
            {
                o = (struct out){ r + 64, out_buf + MAX_MESSAGE, false };
                error_body(&o);
            }
            before = status;
            header(r, q, status, tree, 1);
            r[16] |= F_SIGNED;
            size_t size = (size_t)(o.at - r);
            if (next != 0)
            {
                while (size & 7)
                    r[size++] = 0;
                memcpy(r + 20, &(uint32_t){ (uint32_t)size }, 4);
            }
            sign(r, size, r + 48);
            r += size;
            any = true;
            if (out_buf + MAX_MESSAGE - r < 65536 && next != 0)
                return false; // nobody asks for so much at once
        }
        if (next == 0)
            break;
        q += next;
    }
    return !any || send_out((size_t)(r - out_buf));
}

static bool confine(uid_t uid, gid_t gid)
{
    mkdir("/var/empty", 0755);
    return RAW1(SYS_UNSHARE, SYS_CLONE_NEWNS) == 0 && RAW2(SYS_PIVOT_ROOT, "/var/empty", 0) == 0 && chdir("/") == 0
        && (getuid() != 0 || (setgroups(0, NULL) == 0 && setgid(gid) == 0 && setuid(uid) == 0)) && RAW0(SYS_NO_NEW_PRIVS) == 0;
}

static int connection(void)
{
    uint8_t challenge[8], q[64], *space = malloc(MAX_MESSAGE + 8);
    static struct login l;
    int p[2];
    in = malloc(MAX_MESSAGE);
    out_buf = space + 4;
    if (in == NULL || space == NULL || getentropy(challenge, 8) != 0 || pipe(p) < 0)
        return 1;
    pid_t pid = fork();
    if (pid == 0)
    {
        close(p[0]);
        if (!confine(65534, 65534))
            _exit(1);
        _exit(stranger(p[1], challenge));
    }
    close(p[1]);
    bool came = read_all(p[0], q, 64) && read_all(p[0], &credits, sizeof(credits)) && read_all(p[0], &l, sizeof(l));
    close(p[0]);
    waitpid(pid, NULL, 0);
    if (!came || l.auth_len > sizeof(l.auth) || l.hello_len > sizeof(l.hello) || l.reply_len > sizeof(l.reply))
        return 1;
    memcpy(l.challenge, challenge, 8);
    struct out o = { out_buf + 64, out_buf + 4096, false };
    logged_in = verify(&l, user_name, sizeof(user_name), session_key);
    struct passwd *pw = logged_in ? getpwnam(user_name) : NULL;
    if (pw == NULL)
    {
        sleep(2); // guessing takes its time
        error_body(&o);
        header(out_buf, q, LOGON_FAILURE, 0, 0);
        send_out((size_t)(o.at - out_buf));
        return 1;
    }
    if (getuid() == 0 && (initgroups(pw->pw_name, pw->pw_gid) != 0 || setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0))
        return 1;
    RAW0(SYS_NO_NEW_PRIVS);
    umask(022);
    put(&o, 9, 2), put(&o, 0, 2), put(&o, 64 + 8, 2), put(&o, l.raw ? 0 : sizeof(spnego_done), 2);
    put_bytes(&o, spnego_done, l.raw ? 0 : sizeof(spnego_done));
    header(out_buf, q, OK_, 0, 1);
    out_buf[16] |= F_SIGNED;
    sign(out_buf, (size_t)(o.at - out_buf), out_buf + 48);
    if (!send_out((size_t)(o.at - out_buf)))
        return 1;
    for (size_t n; (n = receive()) > 0 && serve_frame(n);)
        ;
    for (int i = 0; i < MAX_OPEN; i++)
        if (opens[i].used)
            open_close(&opens[i]);
    return 0;
}

// ---- the program ----

static int set_password(const char *user)
{
    char a[256] = "", b[256] = "", line[256];
    struct termios t, quiet;
    bool tty = tcgetattr(0, &t) == 0;
    if (getpwnam(user) == NULL)
        return fprintf(stderr, "smbd: no user %s\n", user), 1;
    if (tty)
    {
        quiet = t;
        quiet.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSANOW, &quiet);
        printf("Password for shared folders: ");
        fflush(stdout);
    }
    bool ok = fgets(a, sizeof(a), stdin) != NULL;
    if (tty)
    {
        printf("\nAgain: ");
        fflush(stdout);
        ok = ok && fgets(b, sizeof(b), stdin) != NULL && strcmp(a, b) == 0;
        tcsetattr(0, TCSANOW, &t);
        printf("\n");
    }
    a[strcspn(a, "\n")] = '\0';
    if (!ok || a[0] == '\0')
        return fprintf(stderr, "smbd: %s\n", ok ? "no password" : "they differ"), 1;
    uint8_t hash[16];
    nt_hash(a, hash);
    explicit_bzero(a, sizeof(a));
    explicit_bzero(b, sizeof(b));
    FILE *old = fopen(PASSWORDS, "r");
    int fd = open(PASSWORDS ".new", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *new = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (new == NULL)
        return perror("smbd: " PASSWORDS), 1;
    size_t n = strlen(user);
    while (old != NULL && fgets(line, sizeof(line), old) != NULL)
        if (strncmp(line, user, n) != 0 || line[n] != ':')
            fputs(line, new);
    fprintf(new, "%s:", user);
    for (int i = 0; i < 16; i++)
        fprintf(new, "%02x", hash[i]);
    fprintf(new, "\n");
    if (fflush(new) != 0 || fsync(fd) != 0 || rename(PASSWORDS ".new", PASSWORDS) != 0)
        return perror("smbd: " PASSWORDS), 1;
    return 0;
}

static bool load(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[PATH_MAX + 1024], more[16], real[PATH_MAX];
    if (f == NULL)
        return perror(path), false;
    for (int n = 1; fgets(line, sizeof(line), f) != NULL; n++)
    {
        struct share *s = &shares[nshares];
        if (line[strspn(line, " \t\n")] == '\0' || line[0] == '#')
            continue;
        more[0] = '\0';
        int got = nshares < MAX_SHARES ? sscanf(line, "%63s %4095s %511s %15s", s->name, s->path, s->users, more) : 0;
        if (got < 3 || s->path[0] != '/' || (got == 4 && strcmp(more, "ro") != 0) || strpbrk(s->name, "/\\") != NULL)
            return fprintf(stderr, "smbd: %s, line %d: NAME PATH USER[,USER...]|* [ro]\n", path, n), fclose(f), false;
        if (realpath(s->path, real) == NULL)
            return fprintf(stderr, "smbd: %s: %s\n", s->path, strerror(errno)), fclose(f), false;
        strcpy(s->path, real);
        s->ro = got == 4;
        nshares++;
    }
    fclose(f);
    if (nshares == 0)
        fprintf(stderr, "smbd: %s names no folder\n", path);
    return nshares > 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "-p") == 0)
        return set_password(argv[2]);
    int l = socket(AF_INET, SOCK_STREAM, 0), one = 1, running = 0;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(SMB_PORT) };
    if (!load(argc > 1 ? argv[1] : "/etc/shares") || getentropy(guid, 16) != 0)
        return 1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(l, 16) < 0)
        return fprintf(stderr, "smbd: port %d: %s\n", SMB_PORT, strerror(errno)), 1;
    signal(SIGPIPE, SIG_IGN);
    printf("smbd: %d folders\n", nshares);
    fflush(stdout);
    for (;;)
    {
        sock = accept(l, NULL, NULL);
        while (waitpid(-1, NULL, WNOHANG) > 0)
            running--;
        if (sock < 0)
        {
            usleep(100000);
            continue;
        }
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        pid_t pid = running < MAX_CONNS ? fork() : -1;
        if (pid == 0)
        {
            close(l);
            _exit(connection());
        }
        running += pid > 0;
        close(sock);
    }
}
