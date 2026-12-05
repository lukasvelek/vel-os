#include "drivers/input.h"
#include "drivers/timer.h"
#include "core/spinlock.h"
#include "core/syscall.h"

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
}

void input_mouse(uint8_t buttons, int8_t dx, int8_t dy)
{
    static const uint16_t codes[] = { SYS_BTN_LEFT, SYS_BTN_RIGHT, SYS_BTN_MIDDLE };
    spin_lock(&lock);
    if (dx != 0)
        push(SYS_EV_REL, SYS_REL_X, dx);
    if (dy != 0)
        push(SYS_EV_REL, SYS_REL_Y, dy);
    for (int i = 0; i < 3; i++)
        if ((buttons ^ mouse_buttons) & 1u << i)
            push(SYS_EV_KEY, codes[i], (buttons >> i) & 1);
    mouse_buttons = buttons;
    push(SYS_EV_SYN, 0, 0);
    spin_unlock(&lock);
}

int64_t input_read(void *buf, uint64_t len)
{
    struct sys_input_event *out = buf;
    uint64_t flags = spin_lock_irqsave(&lock);
    uint64_t n = len / sizeof(*out) < count ? len / sizeof(*out) : count;
    for (uint64_t i = 0; i < n; i++)
        out[i] = queue[(head + i) % (sizeof(queue) / sizeof(queue[0]))];
    head = (head + n) % (sizeof(queue) / sizeof(queue[0]));
    count -= n;
    spin_unlock_irqrestore(&lock, flags);
    return n * sizeof(*out);
}
