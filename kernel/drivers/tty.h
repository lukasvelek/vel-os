#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"

#define TTY_LINE_MAX 256
#define TTY_IN_SIZE  1024 // a power of two

struct file;

// A terminal (M26d): the line discipline between what is typed and the programs reading it,
// with termios settings, a window size, a session and its foreground process group. The console
// is one (typed on the keyboard, echoed on the screen); each pty is another (pty.h), whose master
// side does the typing and gets the output.
struct tty {
    spinlock_t lock;               // guards everything below but refs
    struct sys_termios termios;
    struct sys_winsize winsize;
    int64_t session;               // the session it is the controlling terminal of; 0 = none
    int64_t foreground;            // the process group Ctrl-C goes to; 0 = none
    char line[TTY_LINE_MAX];       // canonical mode: the line being typed
    uint32_t line_len;
    char in[TTY_IN_SIZE];          // what readers get, as a ring
    uint64_t in_head, in_tail;
    uint32_t eofs;                 // canonical mode: Ctrl-Ds on an empty line not read yet
    bool hungup;                   // the typing side is gone (a pty's master closed): reads end
    struct waitq readers;
    // echo, with lock held; must not sleep
    void (*echo)(struct tty *t, const char *s, uint64_t len);
    void (*release)(struct tty *t); // the last reference went (ptys); NULL for the console
    uint32_t refs;                 // atomic: holders of a pointer (files, controlling terminals)
};

extern struct tty console_tty;
void tty_console_init(void); // before the keyboard types

void tty_init(struct tty *t, void (*echo)(struct tty *, const char *, uint64_t));
void tty_ref(struct tty *t);
void tty_put(struct tty *t);

// typed input (the keyboard IRQ, a pty master's write), kernel memory; any context
void tty_input(struct tty *t, const char *s, uint64_t len);
// read(2) on the terminal into the user's buf: a line in canonical mode, else what is there
// (VMIN/VTIME); -errno
int64_t tty_read(struct tty *t, void *buf, uint64_t len, bool nonblock);
int16_t tty_poll(struct tty *t, int16_t events); // SYS_POLLIN and SYS_POLLHUP; the caller adds POLLOUT
// ioctl(2) on the terminal: termios, window size, foreground group, controlling terminal; -ENOTTY
// for requests it doesn't know. arg is a user pointer (or a value for TIOCSCTTY and TCFLSH)
int64_t tty_ioctl(struct tty *t, uint64_t request, uint64_t arg);
// a session leader opening a terminal without O_NOCTTY makes it its controlling terminal, if
// neither has one
void tty_open_ctty(struct tty *t);
// the other side is gone (a pty master closed): readers see the end, the foreground group SIGHUP
void tty_hangup(struct tty *t);

// The console's old system calls (SYS_TCSETPGRP, SYS_TCGETPGRP, SYS_TTY_ECHO), before ioctl
void tty_set_foreground(int64_t pgid);
int64_t tty_foreground(void);
int tty_echo(int on); // 1 or 0: echo typed keys or not; -1 only asks. Returns the old setting
