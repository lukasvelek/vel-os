// IPP (M43): driverless printing. A printer is a URI, ipp://host[:port]/path (port 631 by default), and takes a PDF
// over IPP: an HTTP POST of an IPP request (RFC 8010/8011), the document after it. Print-Job sends one, Get-Jobs lists
// the jobs not done yet. The default printer is $PRINTER, else the first line of /etc/printer. Shared by lp, lpstat,
// Edit and the image viewer; header-only, as auth.h is.
// shortcut: plain HTTP (no ipps://), no printer discovery (DNS-SD), and the document is always a PDF
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define IPP_PRINT_JOB 0x0002
#define IPP_GET_JOBS  0x000A

// the default printer's URI into uri; 0 if none is set
__attribute__((unused)) static int ipp_default(char *uri, size_t size)
{
    const char *env = getenv("PRINTER");
    if (env != NULL && env[0])
    {
        snprintf(uri, size, "%s", env);
        return 1;
    }
    FILE *f = fopen("/etc/printer", "r");
    int ok = f != NULL && fgets(uri, (int)size, f) != NULL;
    if (f)
        fclose(f);
    if (ok)
        uri[strcspn(uri, "\r\n")] = '\0';
    return ok && uri[0];
}

// a growing byte buffer for the request
struct ipp_buf { uint8_t *p; size_t n, cap; };

static void ipp_put(struct ipp_buf *b, const void *data, size_t len)
{
    if (b->n + len > b->cap)
    {
        size_t cap = (b->n + len) * 2 + 256;
        uint8_t *p = realloc(b->p, cap);
        if (p == NULL)
            return;
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, data, len);
    b->n += len;
}

static void ipp_u16(struct ipp_buf *b, unsigned v) { uint8_t x[2] = { (uint8_t)(v >> 8), (uint8_t)v }; ipp_put(b, x, 2); }

static void ipp_attr(struct ipp_buf *b, uint8_t tag, const char *name, const char *value)
{
    ipp_put(b, &tag, 1);
    ipp_u16(b, (unsigned)strlen(name));
    ipp_put(b, name, strlen(name));
    ipp_u16(b, (unsigned)strlen(value));
    ipp_put(b, value, strlen(value));
}

// splits ipp://host[:port]/path; 0 if uri is not one
static int ipp_parse_uri(const char *uri, char *host, size_t hsize, char *port, size_t psize, const char **path)
{
    if (strncmp(uri, "ipp://", 6) != 0)
        return 0;
    const char *h = uri + 6, *slash = strchr(h, '/'), *colon = strchr(h, ':');
    if (slash == NULL)
        slash = h + strlen(h);
    if (colon != NULL && colon > slash)
        colon = NULL;
    size_t hl = (size_t)((colon ? colon : slash) - h);
    if (hl == 0 || hl >= hsize)
        return 0;
    memcpy(host, h, hl);
    host[hl] = '\0';
    snprintf(port, psize, "%.*s", colon ? (int)(slash - colon - 1) : 3, colon ? colon + 1 : "631");
    *path = *slash ? slash : "/";
    return 1;
}

// sends the request (operation op, its attributes already in attrs) and the document; the IPP response's bytes into
// *resp (malloc'd, *rlen long). 0, or -1 after saying why
static int ipp_call(const char *uri, struct ipp_buf *body, uint8_t **resp, size_t *rlen)
{
    char host[128], port[8];
    const char *path;
    if (!ipp_parse_uri(uri, host, sizeof(host), port, sizeof(port), &path))
    {
        fprintf(stderr, "%s: not an ipp:// printer\n", uri);
        return -1;
    }
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *ai;
    if (getaddrinfo(host, port, &hints, &ai) != 0)
    {
        fprintf(stderr, "%s: no such host\n", host);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int ok = fd >= 0 && connect(fd, ai->ai_addr, ai->ai_addrlen) == 0;
    freeaddrinfo(ai);
    if (!ok)
    {
        fprintf(stderr, "%s: the printer does not answer\n", uri);
        if (fd >= 0)
            close(fd);
        return -1;
    }
    char head[512];
    int hn = snprintf(head, sizeof(head), "POST %s HTTP/1.1\r\nHost: %s:%s\r\nContent-Type: application/ipp\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n", path, host, port, body->n);
    for (size_t done = 0, total = (size_t)hn + body->n; ok && done < total;)
    {
        const uint8_t *from = done < (size_t)hn ? (const uint8_t *)head + done : body->p + (done - (size_t)hn);
        size_t left = done < (size_t)hn ? (size_t)hn - done : total - done;
        ssize_t n = write(fd, from, left);
        ok = n > 0;
        done += ok ? (size_t)n : 0;
    }
    struct ipp_buf in = { 0 };
    uint8_t chunk[4096];
    for (ssize_t n; ok && (n = read(fd, chunk, sizeof(chunk))) > 0;)
        ipp_put(&in, chunk, (size_t)n);
    close(fd);
    uint8_t *start = NULL;
    for (size_t i = 0; in.p != NULL && i + 4 <= in.n; i++)
        if (memcmp(in.p + i, "\r\n\r\n", 4) == 0)
        {
            start = in.p + i + 4;
            break;
        }
    if (!ok || start == NULL || strncmp((char *)in.p, "HTTP/1.", 7) != 0 || strncmp((char *)in.p + 9, "200", 3) != 0
        || in.n - (size_t)(start - in.p) < 8)
    {
        fprintf(stderr, "%s: the printer's answer is not IPP\n", uri);
        free(in.p);
        return -1;
    }
    *rlen = in.n - (size_t)(start - in.p);
    *resp = malloc(*rlen);
    if (*resp != NULL)
        memcpy(*resp, start, *rlen);
    free(in.p);
    return *resp ? 0 : -1;
}

// the request's header: version 2.0, the operation, a request id, and the operation attributes every request has
static void ipp_begin(struct ipp_buf *b, unsigned op, const char *uri)
{
    static uint32_t id = 1;
    uint8_t h[8] = { 2, 0, (uint8_t)(op >> 8), (uint8_t)op, (uint8_t)(id >> 24), (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id };
    id++;
    ipp_put(b, h, sizeof(h));
    uint8_t group = 0x01; // operation-attributes-tag
    ipp_put(b, &group, 1);
    ipp_attr(b, 0x47, "attributes-charset", "utf-8");
    ipp_attr(b, 0x48, "attributes-natural-language", "en");
    ipp_attr(b, 0x45, "printer-uri", uri);
    const char *user = getenv("USER");
    ipp_attr(b, 0x42, "requesting-user-name", user && user[0] ? user : "user");
}

// calls each(group, tag, name, value, len) for every attribute of the response; its status code, or -1
typedef void (*ipp_each)(int group, int tag, const char *name, const uint8_t *value, int len, void *ctx);
static int ipp_walk(const uint8_t *r, size_t n, ipp_each each, void *ctx)
{
    if (n < 8)
        return -1;
    int status = r[2] << 8 | r[3], group = 0;
    char name[128] = "";
    for (size_t i = 8; i < n;)
    {
        int tag = r[i++];
        if (tag == 0x03) // end-of-attributes-tag
            break;
        if (tag < 0x10)
        {
            group = tag;
            continue;
        }
        if (i + 2 > n)
            return -1;
        int nl = r[i] << 8 | r[i + 1];
        i += 2;
        if (i + (size_t)nl + 2 > n)
            return -1;
        if (nl > 0) // an empty name: another value of the attribute before
            snprintf(name, sizeof(name), "%.*s", nl < 127 ? nl : 127, (const char *)r + i);
        i += (size_t)nl;
        int vl = r[i] << 8 | r[i + 1];
        i += 2;
        if (i + (size_t)vl > n)
            return -1;
        if (each)
            each(group, tag, name, r + i, vl, ctx);
        i += (size_t)vl;
    }
    return status;
}

static int ipp_int(const uint8_t *v, int len)
{
    return len == 4 ? (int)((uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3]) : 0;
}

static void ipp_job_id(int group, int tag, const char *name, const uint8_t *value, int len, void *ctx)
{
    (void)group;
    if (tag == 0x21 && strcmp(name, "job-id") == 0)
        *(int *)ctx = ipp_int(value, len);
}

// prints pdf (len bytes) on the printer at uri as a job called name; the job's id, or -1 after saying why
__attribute__((unused)) static int ipp_print(const char *uri, const char *name, const void *pdf, size_t len)
{
    struct ipp_buf b = { 0 };
    ipp_begin(&b, IPP_PRINT_JOB, uri);
    ipp_attr(&b, 0x42, "job-name", name);
    ipp_attr(&b, 0x49, "document-format", "application/pdf");
    uint8_t end = 0x03;
    ipp_put(&b, &end, 1);
    ipp_put(&b, pdf, len);
    uint8_t *r = NULL;
    size_t rn = 0;
    int job = -1;
    if (b.p != NULL && ipp_call(uri, &b, &r, &rn) == 0)
    {
        int status = ipp_walk(r, rn, ipp_job_id, &job);
        if (status < 0 || status >= 0x0100) // successful-ok is 0x0000-0x00ff
        {
            fprintf(stderr, "%s: the printer refused the job (status 0x%04x)\n", uri, status);
            job = -1;
        }
    }
    free(b.p);
    free(r);
    return job;
}

// one job of Get-Jobs' answer, gathered from its attributes
struct ipp_job { int id, state; char name[96]; };
struct ipp_jobs { struct ipp_job v[64]; int n; };

static void ipp_job_attr(int group, int tag, const char *name, const uint8_t *value, int len, void *ctx)
{
    struct ipp_jobs *jobs = ctx;
    if (group != 0x02) // job-attributes-tag
        return;
    if (tag == 0x21 && strcmp(name, "job-id") == 0 && jobs->n < 64)
        jobs->v[jobs->n++] = (struct ipp_job){ .id = ipp_int(value, len) };
    else if (jobs->n > 0 && tag == 0x23 && strcmp(name, "job-state") == 0)
        jobs->v[jobs->n - 1].state = ipp_int(value, len);
    else if (jobs->n > 0 && (tag == 0x42 || tag == 0x36) && strcmp(name, "job-name") == 0)
        snprintf(jobs->v[jobs->n - 1].name, sizeof(jobs->v[0].name), "%.*s", len, (const char *)value);
}

// the jobs on the printer that are not done; 0, or -1 after saying why
__attribute__((unused)) static int ipp_get_jobs(const char *uri, struct ipp_jobs *jobs)
{
    struct ipp_buf b = { 0 };
    ipp_begin(&b, IPP_GET_JOBS, uri);
    ipp_attr(&b, 0x44, "which-jobs", "not-completed");
    uint8_t end = 0x03;
    ipp_put(&b, &end, 1);
    uint8_t *r = NULL;
    size_t rn = 0;
    jobs->n = 0;
    int status = b.p != NULL && ipp_call(uri, &b, &r, &rn) == 0 ? ipp_walk(r, rn, ipp_job_attr, jobs) : -1;
    free(b.p);
    free(r);
    if (status >= 0x0100)
        fprintf(stderr, "%s: the printer refused to list its jobs (status 0x%04x)\n", uri, status);
    return status >= 0 && status < 0x0100 ? 0 : -1;
}

__attribute__((unused)) static const char *ipp_state_name(int state)
{
    static const char *const names[] = { "pending", "held", "processing", "stopped", "canceled", "aborted", "completed" };
    return state >= 3 && state <= 9 ? names[state - 3] : "unknown";
}
