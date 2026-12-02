#pragma once
#include <stdbool.h>

#define IRQ_BASE 32 // IRQ 0-15 arrive as interrupt vectors 32-47

void pic_init(void);
void pic_unmask(int irq);
void pic_eoi(int irq);
bool pic_is_spurious(int irq);