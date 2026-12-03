#include <stdint.h>
#include <stdbool.h>
#include "drivers/tty.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/spinlock.h"
#include "core/syscall.h"

#define CTRL(c) ((c) & 0x1F)
#define LINE_MAX 256
#define READY_SIZE 1024 // finished lines waiting to be read; a power of two

static spinlock_t tty_lock = SPINLOCK_INIT; // guards everything below
static char line[LINE_MAX];         // the line being typed
static uint32_t line_len;
static char ready[READY_SIZE];      // finished lines, as a ring
static uint64_t ready_head, ready_tail;
static uint32_t eofs;               // Ctrl-Ds on an empty line not read yet
static int64_t foreground;          // process group that gets Ctrl-C; 0 = none
static bool echo = true;            // show typed keys; login turns it off for the password
static struct waitq readers = WAITQ_INIT;

// moves the typed line to the readers; called with tty_lock held
static void finish_line(void)
{
    for (uint32_t i = 0; i < line_len && ready_head - ready_tail < READY_SIZE; i++)
        ready[ready_head++ % READY_SIZE] = line[i];
    line_len = 0;
    wake_all(&readers);
}

void tty_input(char c)
{
    uint64_t flags = spin_lock_irqsave(&tty_lock);
    int64_t interrupt = 0;

    if (c == CTRL('C'))
    {
        line_len = 0;
        kprintf("^C\n");
        interrupt = foreground;
    }
    else if (c == CTRL('D'))
    {
        if (line_len == 0)
        {
            eofs++;
            wake_all(&readers);
        }
        else
        {
            finish_line(); // like Enter, without the newline
        }
    }
    else if (c == '\b')
    {
        if (line_len > 0)
        {
            line_len--;
            if (echo)
                kprintf("\b \b");
        }
    }
    else if (c == '\n' || (c >= ' ' && c <= '~') || c == '\t')
    {
        if (line_len < LINE_MAX - 1 || c == '\n') // always leave room for the newline
        {
            line[line_len++] = c;
            if (echo)
                kprintf("%c", c);
        }
        if (c == '\n')
            finish_line();
    }

    spin_unlock_irqrestore(&tty_lock, flags);

    if (interrupt > 0)
        process_kill_group(interrupt, SIGINT);
}

int64_t tty_read(void *buf, uint64_t len)
{
    char *dst = buf;

    if (len == 0)
        return 0;

    uint64_t flags = spin_lock_irqsave(&tty_lock);

    while (ready_head == ready_tail && eofs == 0)
    {
        if (signal_pending())
        {
            spin_unlock_irqrestore(&tty_lock, flags);
            return -EINTR;
        }
        wait_on(&readers, &tty_lock);
    }

    uint64_t n = 0;
    if (ready_head == ready_tail)
    {
        eofs--; // a lone Ctrl-D: read returns 0, end of file
    }
    else
    {
        while (n < len && ready_tail != ready_head)
        {
            dst[n] = ready[ready_tail++ % READY_SIZE];
            if (dst[n++] == '\n')
                break;
        }
    }

    spin_unlock_irqrestore(&tty_lock, flags);
    return n;
}

void tty_set_foreground(int64_t pgid)
{
    uint64_t flags = spin_lock_irqsave(&tty_lock);
    foreground = pgid;
    spin_unlock_irqrestore(&tty_lock, flags);
}

int64_t tty_foreground(void)
{
    return __atomic_load_n(&foreground, __ATOMIC_RELAXED);
}

int tty_echo(int on)
{
    uint64_t flags = spin_lock_irqsave(&tty_lock);
    int old = echo;
    if (on >= 0)
        echo = on;
    spin_unlock_irqrestore(&tty_lock, flags);
    return old;
}
