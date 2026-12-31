// Notifications (v1.1.0): any program of the person, also a background service, sends one with vel_notify(). The desktop's
// panel shows it as a banner in the screen's top right corner. Whose it is comes from the kernel (SO_PEERCRED, then the
// program's file), not from the program.
// A live activity is what a program is doing now (a running timer): the panel shows it in its middle until it ends, or the
// program does (vel_activity).
// The panel listens on notify_path() (SOCK_SEQPACKET): a connection sends one struct notify_msg, answered with a byte, or
// struct activity_msg as often as it wants, until it is closed.
#pragma once
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

enum { NOTIFY_NORMAL, // the banner goes away after some seconds
       NOTIFY_URGENT  // it stays until it is clicked or closed
};
enum { NOTIFY_SHOW = 1, NOTIFY_ACTIVITY };
struct notify_msg {
    uint32_t op, urgency;
    char title[96], text[256]; // UTF-8, cut to fit. A title is needed, the text may be ""
    char open[512];            // what a click on it starts: a command, as in wm_spawn (wm.h). "": the app itself, or its window
};

static inline const char *notify_path(void) // a desktop over the network has a panel of its own: wm names its socket
{
    static char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    const char *set = getenv("NOTIFY_SOCKET"), *run = getenv("XDG_RUNTIME_DIR");
    if (set)
        snprintf(path, sizeof(path), "%s", set);
    else
        snprintf(path, sizeof(path), "%s/notify/main", run ? run : "/run"); // a directory of its own: velrun lets apps see it
    return path;
}

// sends it, waiting for nothing: a connection to close, or -1 when no desktop is there. Only for a program that goes on
// running: who sent it is looked up when the panel gets to it. An app without the files permission can't name a command
static inline int notify_send(const char *title, const char *text, int urgency, const char *open)
{
    struct notify_msg m = { .op = NOTIFY_SHOW, .urgency = (uint32_t)urgency };
    snprintf(m.title, sizeof(m.title), "%s", title);
    snprintf(m.text, sizeof(m.text), "%s", text ? text : "");
    if (open && strlen(open) < sizeof(m.open)) // a cut command would be another one
        strcpy(m.open, open);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, notify_path());
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd >= 0 && (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || send(fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m)))
        close(fd), fd = -1;
    return fd;
}

// the same, waiting until the panel has it (a second at most): 0, or -1 when no desktop is there
static inline int vel_notify(const char *title, const char *text, int urgency, const char *open)
{
    int fd = notify_send(title, text, urgency, open);
    if (fd < 0)
        return -1;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    poll(&p, 1, 1000);
    close(fd);
    return 0;
}

#define ACTIVITY_LINES 6
struct activity_line {
    char label[64], value[64];
    int64_t from, until; // until: a time (as time() gives it) that the panel counts down to, in place of the value; from: when it
                         // began, for a progress bar. 0: none
};
struct activity_msg {
    uint32_t op, nlines;
    uint32_t opens_app; // a click shows the app's window at once, not a popup with the lines
    uint32_t pad;
    struct activity_line line[ACTIVITY_LINES]; // the panel itself has room for the first
};

// shows an activity; op is filled in. fd: -1 for a new one, or what the call before returned, which changes it. Returns the
// connection, or -1 when no desktop is there (try again later); close it to end the activity
static inline int vel_activity(int fd, struct activity_msg *m)
{
    m->op = NOTIFY_ACTIVITY;
    if (fd >= 0 && send(fd, m, sizeof(*m), MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)sizeof(*m))
        return fd;
    if (fd >= 0) // the panel started again
        close(fd);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, notify_path());
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd >= 0 && (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || send(fd, m, sizeof(*m), MSG_NOSIGNAL) != (ssize_t)sizeof(*m)))
        close(fd), fd = -1;
    return fd;
}
