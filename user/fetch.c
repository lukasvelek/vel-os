// fetch URL: gets the page over HTTP/1.0 and writes its body to stdout. Exits 0 if the server answered 2xx. A file it writes to is
// marked as downloaded (user.xdg.origin.url).
//   fetch http://host[:port]/path
//   fetch https://host[:port]/path   TLS (Mbed TLS, M31a): the certificate must chain to a root in
//                                    /etc/ssl/certs/ca-certificates.crt (or the file $FETCH_CA names), be valid now and
//                                    name the host (a DNS name or an IP address), or nothing is fetched
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

static int tls;                  // the connection is TLS
static mbedtls_ssl_context ssl;
static int sock;

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    ssize_t n = write(*(int *)ctx, buf, len);
    return n < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : (int)n;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    ssize_t n = read(*(int *)ctx, buf, len);
    return n < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : (int)n; // 0: the peer closed
}

// the connection's read and write, TLS or plain; read returns 0 at the end of the stream
static ssize_t conn_read(void *buf, size_t len)
{
    if (!tls)
        return read(sock, buf, len);
    int n = mbedtls_ssl_read(&ssl, buf, len);
    return n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || n == MBEDTLS_ERR_SSL_CONN_EOF ? 0 : n;
}

static int conn_write(const char *p, size_t len)
{
    while (len > 0)
    {
        ssize_t n = tls ? mbedtls_ssl_write(&ssl, (const unsigned char *)p, len) : write(sock, p, len);
        if (n <= 0)
            return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static int write_all(int fd, const char *p, size_t len)
{
    while (len > 0)
    {
        ssize_t n = write(fd, p, len);
        if (n <= 0)
            return -1;
        p += n;
        len -= n;
    }
    return 0;
}

// the TLS handshake with host over sock, verifying the certificate; 0, or -1 with the reason printed
static int tls_connect(const char *host)
{
    static mbedtls_ssl_config conf;
    static mbedtls_x509_crt ca;
    static mbedtls_entropy_context entropy;
    static mbedtls_ctr_drbg_context drbg;
    char msg[160];

    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_x509_crt_init(&ca);
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    int r = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, (const unsigned char *)"velos-fetch", 11);
    const char *ca_file = getenv("FETCH_CA") ? getenv("FETCH_CA") : "/etc/ssl/certs/ca-certificates.crt";
    if (r == 0 && mbedtls_x509_crt_parse_file(&ca, ca_file) < 0) // some certificates may not parse; none at all is fatal
        r = MBEDTLS_ERR_X509_FILE_IO_ERROR;
    if (r == 0)
        r = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (r != 0)
        goto failed;
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&conf, &ca, NULL);
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    if ((r = mbedtls_ssl_setup(&ssl, &conf)) != 0 || (r = mbedtls_ssl_set_hostname(&ssl, host)) != 0)
        goto failed;
    mbedtls_ssl_set_bio(&ssl, &sock, bio_send, bio_recv, NULL);
    while ((r = mbedtls_ssl_handshake(&ssl)) != 0)
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE)
            goto failed;
    return 0;

failed:
    mbedtls_strerror(r, msg, sizeof(msg));
    fprintf(stderr, "fetch: TLS to %s failed: %s\n", host, msg);
    if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED)
    {
        char why[256];
        mbedtls_x509_crt_verify_info(why, sizeof(why), "  ", mbedtls_ssl_get_verify_result(&ssl));
        fprintf(stderr, "%s", why);
    }
    return -1;
}

int main(int argc, char **argv)
{
    const char *url = argc == 2 ? argv[1] : "";
    char port[8] = "80";
    if (strncmp(url, "https://", 8) == 0)
        tls = 1, strcpy(port, "443");
    else if (strncmp(url, "http://", 7) != 0)
    {
        fprintf(stderr, "usage: fetch http[s]://host[:port]/path\n");
        return 2;
    }

    char host[256];
    const char *h = url + (tls ? 8 : 7);
    size_t hlen = strcspn(h, ":/");
    const char *path = h + hlen + strcspn(h + hlen, "/");
    if (hlen == 0 || hlen >= sizeof(host))
    {
        fprintf(stderr, "fetch: bad host in %s\n", url);
        return 2;
    }
    memcpy(host, h, hlen);
    host[hlen] = '\0';
    if (h[hlen] == ':')
    {
        size_t plen = path - (h + hlen + 1);
        if (plen == 0 || plen >= sizeof(port))
        {
            fprintf(stderr, "fetch: bad port in %s\n", url);
            return 2;
        }
        memcpy(port, h + hlen + 1, plen);
        port[plen] = '\0';
    }
    if (*path == '\0')
        path = "/";

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res;
    int e = getaddrinfo(host, port, &hints, &res);
    if (e != 0)
    {
        fprintf(stderr, "fetch: %s: %s\n", host, gai_strerror(e));
        return 1;
    }
    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0 || connect(sock, res->ai_addr, res->ai_addrlen) < 0)
    {
        perror("fetch: connect");
        return 1;
    }
    freeaddrinfo(res);
    if (tls && tls_connect(host) < 0)
        return 1;

    char req[512];
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: velos-fetch\r\nConnection: close\r\n\r\n", path, host);
    if (n < 0 || (size_t)n >= sizeof(req) || conn_write(req, n) < 0)
    {
        fprintf(stderr, "fetch: cannot send the request\n");
        return 1;
    }

    // the headers end at an empty line; everything after it is the body
    static char buf[16384];
    size_t len = 0;
    char *body = NULL;
    ssize_t got;
    while (body == NULL && len < sizeof(buf) - 1 && (got = conn_read(buf + len, sizeof(buf) - 1 - len)) > 0)
    {
        len += got;
        buf[len] = '\0';
        body = strstr(buf, "\r\n\r\n");
    }
    int status = 0;
    if (body == NULL || sscanf(buf, "HTTP/%*d.%*d %d", &status) != 1)
    {
        fprintf(stderr, "fetch: no HTTP answer from %s\n", host);
        return 1;
    }
    body += 4;
    struct stat st;
    if (fstat(STDOUT_FILENO, &st) == 0 && S_ISREG(st.st_mode)) // M54b: where the file is from, without a name and password or a query
        fsetxattr(STDOUT_FILENO, "user.xdg.origin.url", url, strcspn(url, "?#@"), 0);
    write_all(STDOUT_FILENO, body, len - (body - buf));
    while ((got = conn_read(buf, sizeof(buf))) > 0)
        write_all(STDOUT_FILENO, buf, got);
    close(sock);

    if (status < 200 || status > 299)
    {
        fprintf(stderr, "fetch: the server answered %d\n", status);
        return 1;
    }
    return 0;
}
