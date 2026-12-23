#pragma once
#include <stddef.h>

void serial_init(void);
void serial_input_init(void); // what is typed on the serial line goes to the console, as the keyboard does (M51a)
void serial_write(const char *buf, size_t len);