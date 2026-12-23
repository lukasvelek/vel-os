// The screen reader's protocol (M64). /bin/reader listens on reader_socket(); libvui and wm send it lines of text, the
// first byte saying how: READER_NOW stops what is being said, READER_THEN is said after it, READER_STOP only stops.
// The socket is the session's own (mode 0600 in its 0700 directory): what is sent shows what is on the screen.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define READER_NOW  '!'
#define READER_THEN '+'
#define READER_STOP '.'
#define READER_LINE 512 // the longest line, its end included; a longer text is cut

static inline void reader_socket(char *path, size_t n)
{
    const char *run = getenv("XDG_RUNTIME_DIR"); // none at the greeter, which is root's
    snprintf(path, n, "%s/reader", run ? run : "/run");
}

// Never waits and never fails loudly: without a reader (the usual case) it is one refused connect.
static inline void reader_send(char how, const char *text)
{
    static int fd = -1;
    char line[READER_LINE];
    int n = snprintf(line, sizeof(line) - 1, "%c%s", how, text);
    n = n < (int)sizeof(line) - 1 ? n : (int)sizeof(line) - 2;
    for (int i = 0; i < n; i++)
        if (line[i] == '\n' || line[i] == '\t')
            line[i] = ' ';
    line[n++] = '\n';
    if (fd < 0)
    {
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        reader_socket(a.sun_path, sizeof(a.sun_path));
        if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) >= 0 && connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0)
            close(fd), fd = -1;
    }
    if (fd >= 0 && send(fd, line, n, MSG_NOSIGNAL) < 0 && errno != EAGAIN && errno != EINTR) // it went away
        close(fd), fd = -1;
}
