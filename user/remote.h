#pragma once
// M55a: a desktop without a screen of its own. Whoever shows it (vncd) starts `wm` with $WM_HEADLESS =
// "FB,CTL,WIDTH,HEIGHT": FB is a file wm draws into (WIDTH * 4 bytes a row, 0x00RRGGBB; REMOTE_BYTES long), CTL an
// AF_UNIX SOCK_SEQPACKET socket that carries input one way and what changed the other. One packet is one message:
// a struct remote_msg, then its text or its events.
#include <stdint.h>

#define REMOTE_MAX_W 1920
#define REMOTE_MAX_H 1200
#define REMOTE_MIN_W 640
#define REMOTE_MIN_H 480
#define REMOTE_BYTES ((size_t)REMOTE_MAX_W * REMOTE_MAX_H * 4)
#define REMOTE_TEXT 60000 // the longest clipboard text

enum {
    // to wm
    REMOTE_EVENTS = 1, // struct sys_input_event follow, as /dev/input would give them
    REMOTE_KEYSYM,     // a: an X11 keysym, b: 1 pressed (again, while held), 0 released
    REMOTE_SIZE,       // a, b: the size the viewer wants
    REMOTE_ATTACH,     // a new viewer: no key or button is down, and all of the picture is news to it
    // from wm
    REMOTE_DAMAGE,     // a, b, c, d: x0, y0, x1, y1 were drawn again
    REMOTE_SIZED,      // a, b: the picture's size from now on
    // both ways
    REMOTE_CLIP,       // the clipboard's text (UTF-8, not terminated)
};

struct remote_msg { _Alignas(8) uint32_t type; int32_t a, b, c, d; }; // so events right after it are where a struct has them
