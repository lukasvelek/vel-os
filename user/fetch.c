// fetch http://host[:port]/path: gets the page over HTTP/1.0 and writes its body to stdout.
// Exits 0 if the server answered 2xx.
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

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

int main(int argc, char **argv)
{
    const char *url = argc == 2 ? argv[1] : "";
    if (strncmp(url, "http://", 7) != 0)
    {
        fprintf(stderr, "usage: fetch http://host[:port]/path\n");
        return 2;
    }

    char host[256], port[8] = "80";
    const char *h = url + 7;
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
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0 || connect(s, res->ai_addr, res->ai_addrlen) < 0)
    {
        perror("fetch: connect");
        return 1;
    }
    freeaddrinfo(res);

    char req[512];
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: velos-fetch\r\nConnection: close\r\n\r\n", path, host);
    if (n < 0 || (size_t)n >= sizeof(req) || write_all(s, req, n) < 0)
    {
        fprintf(stderr, "fetch: cannot send the request\n");
        return 1;
    }

    // the headers end at an empty line; everything after it is the body
    static char buf[16384];
    size_t len = 0;
    char *body = NULL;
    ssize_t got;
    while (body == NULL && len < sizeof(buf) - 1 && (got = read(s, buf + len, sizeof(buf) - 1 - len)) > 0)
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
    write_all(STDOUT_FILENO, body, len - (body - buf));
    while ((got = read(s, buf, sizeof(buf))) > 0)
        write_all(STDOUT_FILENO, buf, got);
    close(s);

    if (status < 200 || status > 299)
    {
        fprintf(stderr, "fetch: the server answered %d\n", status);
        return 1;
    }
    return 0;
}
