#pragma once
#include <stdint.h>

// The console's line discipline: echoes typed keys, handles backspace, and hands complete
// lines to readers. Ctrl-C sends SIGINT to the foreground process group; Ctrl-D on an empty
// line is end of file.

void tty_input(char c);                     // from the keyboard IRQ
int64_t tty_read(void *buf, uint64_t len);  // waits for a line; returns at most one line, -errno
void tty_set_foreground(int64_t pgid);      // which process group Ctrl-C goes to
int64_t tty_foreground(void);
int tty_echo(int on);                       // 1 or 0: echo typed keys or not (passwords); -1 only asks. Returns the old setting
