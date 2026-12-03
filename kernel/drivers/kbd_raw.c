#include "drivers/kbd_raw.h"
#include "core/spinlock.h"

static spinlock_t lock = SPINLOCK_INIT;
static uint8_t queue[256];
static uint32_t head, count;
static int opens;

bool kbd_raw_active(void) { return __atomic_load_n(&opens, __ATOMIC_RELAXED) > 0; }
void kbd_raw_open(void) { __atomic_add_fetch(&opens, 1, __ATOMIC_RELAXED); }
void kbd_raw_close(void) { __atomic_sub_fetch(&opens, 1, __ATOMIC_RELAXED); }

void kbd_raw_push(uint8_t b)
{
    spin_lock(&lock);
    if (count < sizeof(queue)) // full: drop it, nobody is reading
        queue[(head + count++) % sizeof(queue)] = b;
    spin_unlock(&lock);
}

int64_t kbd_raw_read(void *buf, uint64_t len)
{
    uint8_t *out = buf;
    uint64_t flags = spin_lock_irqsave(&lock);
    uint64_t n = len < count ? len : count;
    
    for (uint64_t i = 0; i < n; i++)
        out[i] = queue[(head + i) % sizeof(queue)];

    head = (head + n) % sizeof(queue);
    count -= n;

    spin_unlock_irqrestore(&lock, flags);
    
    return n;
}
