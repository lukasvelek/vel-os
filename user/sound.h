// The sound server's protocol (M32a). soundd listens on SOUND_SOCKET (AF_UNIX, stream); a client sends
// frames, each an 8-byte header { type, length } (little-endian u32s) and the payload. The audio is
// the card's format: 48 kHz, 16-bit signed little-endian stereo (ports/sdl2/SDL_velosaudio.c repeats
// the header layout). A frame with an unknown type or a bad length ends the connection.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOUND_SOCKET "/tmp/sound" // shortcut: in /tmp, there is no /run; anyone can race to bind it before soundd starts

enum {
    SOUND_PCM = 0,           // payload: samples; the client's stream, mixed with the others'
    SOUND_CLIENT_VOLUME = 1, // payload: u32 percent, 0-100: this client's volume (default 100)
    SOUND_MASTER_VOLUME = 2, // payload: u32 percent, 0-100: everyone's (default 100)
    SOUND_GET_MASTER = 3,    // payload: u32, ignored: soundd answers with the master volume as a u32 (no frame)
    SOUND_RATE = 4,          // payload: u32 Hz, 8000-192000: the rate of this client's PCM from now on (default 48000); soundd resamples it
};

static inline const char *sound_path(void) // a session over the network has a server of its own (M55c)
{
    const char *p = getenv("SOUND_SOCKET");
    return p != NULL && strlen(p) < sizeof(((struct sockaddr_un *)0)->sun_path) ? p : SOUND_SOCKET;
}

// a connection to soundd, or -1
static inline int sound_connect(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, sound_path());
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

// the master volume in percent, or -1 if soundd isn't running
static inline int sound_master(void)
{
    int fd = sound_connect(), volume = -1;
    uint32_t value;
    if (fd >= 0 && sound_control(fd, SOUND_GET_MASTER, 0) == 0 && read(fd, &value, 4) == 4)
        volume = (int)value;
    if (fd >= 0)
        close(fd);
    return volume;
}

// sets the master volume and returns what soundd then says it is (the two frames go on one connection, so they are
// handled in order; another connection's frames may be handled before or after), or -1 if soundd isn't running
static inline int sound_set_master(int percent)
{
    int fd = sound_connect(), volume = -1;
    uint32_t value;
    if (fd >= 0 && sound_control(fd, SOUND_MASTER_VOLUME, percent) == 0 && sound_control(fd, SOUND_GET_MASTER, 0) == 0
        && read(fd, &value, 4) == 4)
        volume = (int)value;
    if (fd >= 0)
        close(fd);
    return volume;
}
