// The sound server's protocol (M32a). soundd listens on SOUND_SOCKET (AF_UNIX, stream); a client sends
// frames, each an 8-byte header { type, length } (little-endian u32s) and the payload. The audio is
// the card's format: 48 kHz, 16-bit signed little-endian stereo (ports/sdl2/SDL_velosaudio.c repeats
// the header layout). A frame with an unknown type or a bad length ends the connection.
#pragma once
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOUND_SOCKET "/tmp/sound" // shortcut: in /tmp, there is no /run; anyone can race to bind it before soundd starts

enum {
    SOUND_PCM = 0,           // payload: samples; the client's stream, mixed with the others'
    SOUND_CLIENT_VOLUME = 1, // payload: u32 percent, 0-100: this client's volume (default 100)
    SOUND_MASTER_VOLUME = 2, // payload: u32 percent, 0-100: everyone's (default 100)
};

// a connection to soundd, or -1
static inline int sound_connect(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, SOUND_SOCKET);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0)
    {
        close(fd);
        fd = -1;
    }
    return fd;
}

// one control frame (a u32 payload); 0 or -1
static inline int sound_control(int fd, uint32_t type, uint32_t value)
{
    uint32_t frame[3] = { type, 4, value };
    return write(fd, frame, sizeof(frame)) == sizeof(frame) ? 0 : -1;
}
