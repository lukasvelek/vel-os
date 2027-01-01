#include "drivers/input.h"
#include "drivers/timer.h"
#include "core/spinlock.h"
#include "core/syscall.h"
#include "fs/file.h"
#include "lib/string.h"

static spinlock_t lock = SPINLOCK_INIT; // guards everything below
static struct sys_input_event queue[256];
static uint32_t head, count;
static bool extended;       // the last key byte was the 0xE0 prefix
static uint8_t mouse_buttons;
static int opens;

bool input_active(void) { return __atomic_load_n(&opens, __ATOMIC_RELAXED) > 0; }
void input_open(void) { __atomic_add_fetch(&opens, 1, __ATOMIC_RELAXED); }
void input_close(void) { __atomic_sub_fetch(&opens, 1, __ATOMIC_RELAXED); }

// holding lock
static void push(uint16_t type, uint16_t code, int32_t value)
{
    if (count == sizeof(queue) / sizeof(queue[0])) // full: drop it, nobody is reading
        return;
    uint64_t ns = timer_ns();
    queue[(head + count++) % (sizeof(queue) / sizeof(queue[0]))] = (struct sys_input_event){
        .sec = ns / 1000000000, .usec = ns % 1000000000 / 1000, .type = type, .code = code, .value = value };
}

// Linux key codes are set 1 scancodes for the keys without 0xE0; these are the ones with it
static uint16_t extended_code(uint8_t sc)
{
    switch (sc)
    {
        case 0x1C: return 96;  // keypad enter
        case 0x1D: return 97;  // right ctrl
        case 0x35: return 98;  // keypad /
        case 0x37: return 99;  // print screen
        case 0x38: return 100; // right alt
        case 0x47: return 102; // home
        case 0x48: return 103; // up
        case 0x49: return 104; // page up
        case 0x4B: return 105; // left
        case 0x4D: return 106; // right
        case 0x4F: return 107; // end
        case 0x50: return 108; // down
        case 0x51: return 109; // page down
        case 0x52: return 110; // insert
        case 0x53: return 111; // delete
        case 0x5B: return 125; // left meta
        case 0x5C: return 126; // right meta
        default:   return 0;   // and the fake shifts around print screen
    }
}

void input_key_set1(uint8_t b)
{
    spin_lock(&lock);
    if (b == 0xE0)
    {
        extended = true;
    }
    else
    {
        uint16_t code = extended ? extended_code(b & 0x7F) : b & 0x7F;
        extended = false;
        if (code != 0)
        {
            push(SYS_EV_KEY, code, !(b & 0x80));
            push(SYS_EV_SYN, 0, 0);
        }
    }
    spin_unlock(&lock);
    poll_notify();
}

void input_mouse(uint8_t buttons, bool absolute, int32_t x, int32_t y, int32_t wheel)
{
    static const uint16_t codes[] = { SYS_BTN_LEFT, SYS_BTN_RIGHT, SYS_BTN_MIDDLE };
    static int32_t last_x = -1, last_y = -1;
    spin_lock(&lock);
    if (absolute)
    {
        if (x != last_x)
            push(SYS_EV_ABS, SYS_ABS_X, x);
        if (y != last_y)
            push(SYS_EV_ABS, SYS_ABS_Y, y);
        last_x = x;
        last_y = y;
    }
    else
    {
        if (x != 0)
            push(SYS_EV_REL, SYS_REL_X, x);
        if (y != 0)
            push(SYS_EV_REL, SYS_REL_Y, y);
    }
    if (wheel != 0)
        push(SYS_EV_REL, SYS_REL_WHEEL, wheel);
    for (int i = 0; i < 3; i++)
        if ((buttons ^ mouse_buttons) & 1u << i)
            push(SYS_EV_KEY, codes[i], (buttons >> i) & 1);
    mouse_buttons = buttons;
    push(SYS_EV_SYN, 0, 0);
    spin_unlock(&lock);
    poll_notify();
}

bool input_pending(void)
{
    return __atomic_load_n(&count, __ATOMIC_RELAXED) > 0;
}

// (in and out by a few events: the user's buffer may fault, so it isn't touched under the lock)
int64_t input_read(void *buf, uint64_t len)
{
    struct sys_input_event *out = buf, some[16];
    uint64_t want = len / sizeof(*out), done = 0, n;
    do
    {
        uint64_t flags = spin_lock_irqsave(&lock);
        n = want - done < count ? want - done : count;
        if (n > sizeof(some) / sizeof(some[0]))
            n = sizeof(some) / sizeof(some[0]);
        for (uint64_t i = 0; i < n; i++)
            some[i] = queue[(head + i) % (sizeof(queue) / sizeof(queue[0]))];
        head = (head + n) % (sizeof(queue) / sizeof(queue[0]));
        count -= n;
        spin_unlock_irqrestore(&lock, flags);
        memcpy(out + done, some, n * sizeof(*out));
        done += n;
    } while (n > 0);
    return done * sizeof(*out);
}

// whole events written to /dev/input join the queue as if a device sent them (their time is replaced)
int64_t input_inject(const void *buf, uint64_t len)
{
    const struct sys_input_event *in = buf;
    struct sys_input_event some[16];
    const uint64_t all = len / sizeof(*in);
    for (uint64_t done = 0, n; done < all; done += n)
    {
        n = all - done < sizeof(some) / sizeof(some[0]) ? all - done : sizeof(some) / sizeof(some[0]);
        memcpy(some, in + done, n * sizeof(*in));
        uint64_t flags = spin_lock_irqsave(&lock);
        for (uint64_t i = 0; i < n; i++)
            push(some[i].type, some[i].code, some[i].value);
        spin_unlock_irqrestore(&lock, flags);
    }
    return all * sizeof(*in);
}
