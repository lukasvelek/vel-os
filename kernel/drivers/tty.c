#include <stdint.h>
#include <stdbool.h>
#include "drivers/tty.h"
#include "drivers/console.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "drivers/timer.h"
#include "fs/file.h"
#include "lib/string.h"
#include "mm/uspace.h"

#define CTRL(c) ((c) & 0x1F)

// the console: typed on the keyboard, echoed with kprintf
static void console_echo(struct tty *t, const char *s, uint64_t len)
{
    (void)t;
    char chunk[65];
    while (len > 0)
    {
        uint64_t n = len < 64 ? len : 64;
        memcpy(chunk, s, n);
        chunk[n] = '\0';
        kprintf("%s", chunk);
        s += n;
        len -= n;
    }
}

struct tty console_tty;

void tty_init(struct tty *t, void (*echo)(struct tty *, const char *, uint64_t))
{
    *t = (struct tty){ .lock = SPINLOCK_INIT, .readers = WAITQ_INIT, .echo = echo, .refs = 1 };
    // Linux's defaults (what stty sane gives)
    t->termios.iflag = SYS_ICRNL | SYS_IXON;
    t->termios.oflag = SYS_OPOST | SYS_ONLCR;
    t->termios.cflag = SYS_CS8 | SYS_CREAD | SYS_B38400;
    t->termios.lflag = SYS_ISIG | SYS_ICANON | SYS_ECHO | SYS_ECHOE | SYS_ECHOK | SYS_ECHOCTL | SYS_IEXTEN;
    t->termios.cc[SYS_VINTR] = CTRL('C');
    t->termios.cc[SYS_VQUIT] = CTRL('\\');
    t->termios.cc[SYS_VERASE] = 0x7F;
    t->termios.cc[SYS_VKILL] = CTRL('U');
    t->termios.cc[SYS_VEOF] = CTRL('D');
    t->termios.cc[SYS_VMIN] = 1;
    t->termios.cc[SYS_VSUSP] = CTRL('Z');
    t->winsize = (struct sys_winsize){ .rows = 24, .cols = 80 };
}

void tty_ref(struct tty *t)
{
    __atomic_fetch_add(&t->refs, 1, __ATOMIC_RELAXED);
}

void tty_put(struct tty *t)
{
    if (__atomic_sub_fetch(&t->refs, 1, __ATOMIC_ACQ_REL) == 0 && t->release != NULL)
        t->release(t);
}

static void echo(struct tty *t, const char *s, uint64_t len)
{
    if (t->termios.lflag & SYS_ECHO)
        t->echo(t, s, len);
}

static void push(struct tty *t, char c)
{
    if (t->in_head - t->in_tail < TTY_IN_SIZE)
        t->in[t->in_head++ % TTY_IN_SIZE] = c;
}

// one typed character, with lock held; the process group to signal goes into *sig_group
static void input_locked(struct tty *t, char c, int64_t *sig_group, int *sig)
{
    const struct sys_termios *tm = &t->termios;
    if (c == '\r' && (tm->iflag & SYS_ICRNL))
        c = '\n';

    if ((tm->lflag & SYS_ISIG) && c != 0 && (c == tm->cc[SYS_VINTR] || c == tm->cc[SYS_VQUIT] || c == tm->cc[SYS_VSUSP]))
    {
        *sig = c == tm->cc[SYS_VINTR] ? SIGINT : c == tm->cc[SYS_VQUIT] ? SIGQUIT : SIGTSTP;
        *sig_group = t->foreground;
        if (!(tm->lflag & SYS_NOFLSH))
        {
            t->line_len = 0;
            t->in_tail = t->in_head;
        }
        char shown[3] = { '^', (char)(c + '@'), '\n' };
        echo(t, shown, 3);
        return;
    }
    if (!(tm->lflag & SYS_ICANON))
    {
        push(t, c);
        echo(t, &c, 1);
        wake_all(&t->readers);
        return;
    }

    if (c == tm->cc[SYS_VEOF] && c != 0)
    {
        if (t->line_len == 0)
            t->eofs++;
        for (uint32_t i = 0; i < t->line_len; i++) // like Enter, without the newline
            push(t, t->line[i]);
        t->line_len = 0;
        wake_all(&t->readers);
    }
    else if (c == tm->cc[SYS_VERASE] || c == '\b')
    {
        if (t->line_len > 0)
        {
            t->line_len--;
            if (tm->lflag & SYS_ECHOE)
                echo(t, "\b \b", 3);
        }
    }
    else if (c == tm->cc[SYS_VKILL] && c != 0)
    {
        while (t->line_len > 0)
        {
            t->line_len--;
            if (tm->lflag & SYS_ECHOK)
                echo(t, "\b \b", 3);
        }
    }
    else if (c == '\n' || (uint8_t)c >= ' ' || c == '\t')
    {
        if (t->line_len < TTY_LINE_MAX - 1 || c == '\n') // always leave room for the newline
        {
            t->line[t->line_len++] = c;
            echo(t, &c, 1);
        }
        if (c == '\n')
        {
            for (uint32_t i = 0; i < t->line_len; i++)
                push(t, t->line[i]);
            t->line_len = 0;
            wake_all(&t->readers);
        }
    }
}

void tty_input(struct tty *t, const char *s, uint64_t len)
{
    if (t == &console_tty && len == 1 && s[0] == 27 && console_details()) // Esc while the boot logo is shown
        return;
    int64_t group = 0;
    int sig = 0;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    for (uint64_t i = 0; i < len; i++)
    {
        int64_t g = 0;
        int sg = 0;
        input_locked(t, s[i], &g, &sg);
        if (sg != 0)
        {
            group = g;
            sig = sg;
        }
    }
    spin_unlock_irqrestore(&t->lock, flags);
    poll_notify();
    if (sig != 0 && group > 0)
        process_kill_group(group, sig);
}

// what a read may take now (with lock held): bytes, or 0 with *eof for an end of file
static uint64_t readable(struct tty *t, bool *eof)
{
    *eof = false;
    uint64_t n = t->in_head - t->in_tail;
    if (n == 0 && ((t->termios.lflag & SYS_ICANON) && t->eofs > 0))
        *eof = true;
    if (n == 0 && t->hungup)
        *eof = true;
    return n;
}

int64_t tty_read(struct tty *t, void *buf, uint64_t len, bool nonblock)
{
    char chunk[TTY_LINE_MAX];
    if (len == 0)
        return 0;
    if (t == &console_tty)
        console_details();
    if (len > sizeof(chunk))
        len = sizeof(chunk);
    int64_t bg = process_tty_background(t, SIGTTIN);
    if (bg != 0)
        return bg;

    uint64_t flags = spin_lock_irqsave(&t->lock);
    bool canon = t->termios.lflag & SYS_ICANON;
    uint8_t vmin = t->termios.cc[SYS_VMIN], vtime = t->termios.cc[SYS_VTIME];
    // shortcut: VMIN above 1 is taken as 1 and VTIME is only a timeout for the first byte (VMIN 0);
    // count bytes and the time between them if a program needs it
    uint64_t deadline = !canon && vmin == 0 && vtime > 0 ? timer_ns() + vtime * 100000000ULL : UINT64_MAX;
    bool eof;
    while (readable(t, &eof) == 0 && !eof)
    {
        if (!canon && vmin == 0 && (vtime == 0 || timer_ns() >= deadline))
            break; // a poll: nothing there
        if (nonblock)
        {
            spin_unlock_irqrestore(&t->lock, flags);
            return -EAGAIN;
        }
        if (signal_pending())
        {
            spin_unlock_irqrestore(&t->lock, flags);
            return -EINTR;
        }
        if (deadline != UINT64_MAX)
            wait_on_until(&t->readers, &t->lock, deadline);
        else
            wait_on(&t->readers, &t->lock);
    }

    uint64_t n = 0;
    if (t->in_head == t->in_tail)
    {
        if (eof && canon && t->eofs > 0)
            t->eofs--; // a lone Ctrl-D: read returns 0, end of file
    }
    else
    {
        while (n < len && t->in_tail != t->in_head)
        {
            chunk[n] = t->in[t->in_tail++ % TTY_IN_SIZE];
            if (chunk[n++] == '\n' && canon)
                break;
        }
    }
    spin_unlock_irqrestore(&t->lock, flags);

    memcpy(buf, chunk, n); // the user's buffer, checked by the caller, outside the lock (it may fault)
    return (int64_t)n;
}

int16_t tty_poll(struct tty *t, int16_t events)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    bool eof;
    bool in = readable(t, &eof) > 0 || eof;
    bool hup = t->hungup;
    spin_unlock_irqrestore(&t->lock, flags);
    return (int16_t)((in ? events & SYS_POLLIN : 0) | (hup ? SYS_POLLHUP : 0));
}

int64_t tty_ioctl(struct tty *t, uint64_t request, uint64_t arg)
{
    uint64_t flags;
    size_t tm_size = sizeof(struct sys_termios);
    if (request >= SYS_LINUX_TCGETS && request <= SYS_LINUX_TCSETSF)
    {
        request -= SYS_LINUX_TCGETS - SYS_TCGETS;
        tm_size = offsetof(struct sys_termios, cc) + 19; // the same, cut short
    }
    switch (request)
    {
        case SYS_TCGETS:
        {
            if (!user_writable(arg, tm_size))
                return -EFAULT;
            flags = spin_lock_irqsave(&t->lock);
            struct sys_termios tm = t->termios;
            spin_unlock_irqrestore(&t->lock, flags);
            memcpy((void *)arg, &tm, tm_size);
            return 0;
        }
        case SYS_TCSETS:
        case SYS_TCSETSW: // output is never queued: nothing to drain
        case SYS_TCSETSF:
        {
            if (!user_readable(arg, tm_size))
                return -EFAULT;
            struct sys_termios tm, given;
            memcpy(&given, (const void *)arg, tm_size);
            flags = spin_lock_irqsave(&t->lock);
            tm = t->termios;
            memcpy(&tm, &given, tm_size);
            if (request == SYS_TCSETSF)
                t->in_tail = t->in_head;
            bool was_canon = t->termios.lflag & SYS_ICANON;
            t->termios = tm;
            if (was_canon && !(tm.lflag & SYS_ICANON))
            {
                // the line typed so far becomes readable bytes
                for (uint32_t i = 0; i < t->line_len; i++)
                    push(t, t->line[i]);
                t->line_len = 0;
            }
            wake_all(&t->readers);
            spin_unlock_irqrestore(&t->lock, flags);
            poll_notify();
            return 0;
        }
        case SYS_TIOCGWINSZ:
        {
            if (!user_writable(arg, sizeof(struct sys_winsize)))
                return -EFAULT;
            flags = spin_lock_irqsave(&t->lock);
            struct sys_winsize ws = t->winsize;
            spin_unlock_irqrestore(&t->lock, flags);
            memcpy((void *)arg, &ws, sizeof(ws));
            return 0;
        }
        case SYS_TIOCSWINSZ:
        {
            if (!user_readable(arg, sizeof(struct sys_winsize)))
                return -EFAULT;
            struct sys_winsize ws;
            memcpy(&ws, (const void *)arg, sizeof(ws));
            flags = spin_lock_irqsave(&t->lock);
            bool changed = memcmp(&ws, &t->winsize, sizeof(ws)) != 0;
            t->winsize = ws;
            int64_t group = t->foreground;
            spin_unlock_irqrestore(&t->lock, flags);
            if (changed && group > 0)
                process_kill_group(group, SIGWINCH);
            return 0;
        }
        case SYS_TIOCGPGRP:
        {
            if (!user_writable(arg, sizeof(int32_t)))
                return -EFAULT;
            int32_t g = (int32_t)__atomic_load_n(&t->foreground, __ATOMIC_RELAXED);
            memcpy((void *)arg, &g, sizeof(g));
            return 0;
        }
        case SYS_TIOCSPGRP:
        {
            if (!user_readable(arg, sizeof(int32_t)))
                return -EFAULT;
            int32_t g;
            memcpy(&g, (const void *)arg, sizeof(g));
            if (g <= 0)
                return -EINVAL;
            if (!process_has_ctty(t))
                return -ENOTTY; // only the session's own terminal
            flags = spin_lock_irqsave(&t->lock);
            t->foreground = g;
            spin_unlock_irqrestore(&t->lock, flags);
            return 0;
        }
        case SYS_TIOCSCTTY:
            return process_acquire_ctty(t, arg == 1);
        case SYS_TIOCNOTTY:
            return process_drop_ctty(t);
        case SYS_FIONREAD:
        {
            if (!user_writable(arg, sizeof(int32_t)))
                return -EFAULT;
            flags = spin_lock_irqsave(&t->lock);
            int32_t n = (int32_t)(t->in_head - t->in_tail);
            spin_unlock_irqrestore(&t->lock, flags);
            memcpy((void *)arg, &n, sizeof(n));
            return 0;
        }
        case SYS_TCFLSH:
            if (arg > 2)
                return -EINVAL;
            if (arg != 1) // TCIFLUSH or TCIOFLUSH; output is never queued
            {
                flags = spin_lock_irqsave(&t->lock);
                t->in_tail = t->in_head;
                t->line_len = 0;
                spin_unlock_irqrestore(&t->lock, flags);
            }
            return 0;
        default:
            return -ENOTTY;
    }
}

void tty_open_ctty(struct tty *t)
{
    process_acquire_ctty(t, false); // not being able to is no error for open
}

void tty_hangup(struct tty *t)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    t->hungup = true;
    int64_t group = t->foreground;
    wake_all(&t->readers);
    spin_unlock_irqrestore(&t->lock, flags);
    poll_notify();
    if (group > 0)
        process_kill_group(group, SIGHUP);
}

void tty_set_foreground(int64_t pgid)
{
    uint64_t flags = spin_lock_irqsave(&console_tty.lock);
    console_tty.foreground = pgid;
    spin_unlock_irqrestore(&console_tty.lock, flags);
}

int64_t tty_foreground(void)
{
    return __atomic_load_n(&console_tty.foreground, __ATOMIC_RELAXED);
}

int tty_echo(int on)
{
    uint64_t flags = spin_lock_irqsave(&console_tty.lock);
    int old = (console_tty.termios.lflag & SYS_ECHO) != 0;
    if (on == 1)
        console_tty.termios.lflag |= SYS_ECHO;
    else if (on == 0)
        console_tty.termios.lflag &= ~SYS_ECHO;
    spin_unlock_irqrestore(&console_tty.lock, flags);
    return old;
}

void tty_console_init(void)
{
    tty_init(&console_tty, console_echo);
}
