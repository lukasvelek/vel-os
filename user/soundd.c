// The sound server (M32a): owns /dev/dsp and mixes the streams of its clients (user/sound.h). init
// starts it at boot as root. `soundd` runs the server; `soundd master N` sets the master volume (0-100).
//
// Each client has a buffer of 16 KiB; soundd stops reading a client whose buffer is full, so that
// client's write blocks, paced by the card like a write to /dev/dsp. Every round it takes up to 4 KiB
// from each client that has some, adds them with each client's volume, scales by the master volume,
// clips and writes the result to the card (a blocking write, which paces the whole loop). The card
// is opened for the first sound and closed after 200 ms without any, which plays out its last period.
// shortcut: every client must send the card's format (SDL converts); resampling here when a raw
// client wants another rate.
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include "sound.h"

#define MAX_CLIENTS 16
#define BUF_SIZE 16384
#define CHUNK 4096

struct client
{
    int fd; // -1: free
    uint32_t hdr[2], hdrn, left; // header bytes read; payload bytes still to come
    uint32_t value;              // a control frame's payload so far
    int volume, len;             // percent; bytes in buf
    int eof;                     // closed or broke the protocol: dropped once its audio has played
    int16_t buf[BUF_SIZE / 2];
};

static struct client clients[MAX_CLIENTS];
static int master = 100, dsp = -1;

static int percent(uint32_t v)
{
    return v > 100 ? 100 : (int)v;
}

// reads what its socket has: the header, then the payload; -1 when the client is to be dropped
static int feed(struct client *c)
{
    long n;
    if (c->hdrn < 8)
    {
        n = read(c->fd, (char *)c->hdr + c->hdrn, 8 - c->hdrn);
        if (n <= 0)
            return -1;
        c->hdrn += n;
        if (c->hdrn == 8)
        {
            c->left = c->hdr[1];
            c->value = 0;
            if (c->hdr[0] > SOUND_GET_MASTER || (c->hdr[0] != SOUND_PCM && c->left != 4))
                return -1;
        }
    }
    else if (c->hdr[0] == SOUND_PCM)
    {
        long room = BUF_SIZE - c->len;
        n = read(c->fd, (char *)c->buf + c->len, c->left < room ? c->left : room);
        if (n <= 0)
            return -1;
        c->len += n;
        c->left -= n;
    }
    else
    {
        n = read(c->fd, (char *)&c->value + 4 - c->left, c->left);
        if (n <= 0)
            return -1;
        c->left -= n;
        if (c->left == 0)
        {
            if (c->hdr[0] == SOUND_GET_MASTER)
            {
                uint32_t now = master;
                if (write(c->fd, &now, 4) != 4)
                    return -1;
            }
            else if (c->hdr[0] == SOUND_MASTER_VOLUME)
                master = percent(c->value);
            else
                c->volume = percent(c->value);
        }
    }
    if (c->hdrn == 8 && c->left == 0)
        c->hdrn = 0;
    return 0;
}

static void drop(struct client *c)
{
    close(c->fd);
    c->fd = -1;
}

static void play(const int16_t *out, int bytes)
{
    if (dsp < 0)
        dsp = open("/dev/dsp", O_WRONLY);
    for (int done = 0; dsp >= 0 && done < bytes;)
    {
        long n = write(dsp, (const char *)out + done, bytes - done);
        if (n > 0)
            done += n;
        else if (n < 0 && errno != EINTR)
        {
            close(dsp);
            dsp = -1; // reopened next round
        }
    }
    if (dsp < 0)
        usleep(bytes / 4 * 1000000L / 48000); // no card: the clients still run at the card's pace
}

// mixes and plays up to one chunk; 0 if no client has a whole frame
static int mix(void)
{
    static int32_t acc[CHUNK / 2];
    static int16_t out[CHUNK / 2];
    int bytes = 0;
    memset(acc, 0, sizeof(acc));
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        struct client *c = &clients[i];
        int n = c->fd < 0 ? 0 : (c->len < CHUNK ? c->len : CHUNK) & ~3; // whole frames only
        for (int j = 0; j < n / 2; j++)
            acc[j] += c->buf[j] * c->volume / 100;
        memmove(c->buf, (char *)c->buf + n, c->len - n);
        c->len -= n;
        bytes = n > bytes ? n : bytes;
        if (c->fd >= 0 && c->eof && c->len < 4)
            drop(c);
    }
    for (int j = 0; j < bytes / 2; j++)
    {
        int32_t v = acc[j] * master / 100;
        out[j] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
    }
    if (bytes)
        play(out, bytes);
    return bytes;
}

static int serve(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strcpy(a.sun_path, SOUND_SOCKET);
    unlink(SOUND_SOCKET);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0 || bind(srv, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(srv, 8) < 0)
    {
        dprintf(STDERR_FILENO, "soundd: cannot listen on %s: %s\n", SOUND_SOCKET, strerror(errno));
        return 1;
    }
    chmod(SOUND_SOCKET, 0666);
    for (int i = 0; i < MAX_CLIENTS; i++)
        clients[i].fd = -1;
    for (;;)
    {
        struct pollfd p[MAX_CLIENTS + 1] = { { .fd = srv, .events = POLLIN } };
        struct client *of[MAX_CLIENTS + 1];
        int n = 1, have = 0;
        for (int i = 0; i < MAX_CLIENTS; i++)
        {
            struct client *c = &clients[i];
            have |= c->len >= 4;
            if (c->fd >= 0 && !c->eof && (c->hdrn < 8 || c->hdr[0] != SOUND_PCM || c->len < BUF_SIZE))
            {
                p[n] = (struct pollfd){ .fd = c->fd, .events = POLLIN };
                of[n++] = c;
            }
        }
        int ready = poll(p, n, have ? 0 : dsp >= 0 ? 200 : -1);
        if (ready > 0 && (p[0].revents & POLLIN))
        {
            int fd = accept(srv, NULL, NULL);
            struct client *c = clients;
            while (fd >= 0 && c < clients + MAX_CLIENTS && c->fd >= 0)
                c++;
            if (fd >= 0 && c < clients + MAX_CLIENTS)
                *c = (struct client){ .fd = fd, .volume = 100 };
            else if (fd >= 0)
                close(fd);
        }
        for (int i = 1; i < n; i++)
            if (p[i].revents && feed(of[i]) < 0)
                of[i]->eof = 1;
        if (!mix() && ready == 0 && dsp >= 0)
        {
            close(dsp); // pads and plays the last period
            dsp = -1;
        }
    }
}

int main(int argc, char **argv)
{
    if (argc == 1)
        return serve();
    int fd = argc == 3 && strcmp(argv[1], "master") == 0 ? sound_connect() : -1;
    if (fd < 0 || sound_control(fd, SOUND_MASTER_VOLUME, atoi(argv[2])) < 0)
    {
        dprintf(STDERR_FILENO, "usage: soundd [master PERCENT] (needs a running soundd)\n");
        return 1;
    }
    return 0;
}
