// The sound server (M32a): owns /dev/dsp and mixes the streams of its clients (user/sound.h). init
// starts it at boot as root. `soundd` runs the server; `soundd to FD` one for a session over the network, listening on
// $SOUND_SOCKET, whose sound goes to the socket FD (M55c); `soundd master N` sets the master volume (0-100).
//
// Each client has a buffer of 16 KiB; soundd stops reading a client whose buffer is full, so that
// client's write blocks, paced by the card like a write to /dev/dsp. Every round it takes up to 4 KiB
// from each client that has some, adds them with each client's volume, scales by the master volume,
// clips and writes the result to the card (a blocking write, which paces the whole loop). The card
// is opened for the first sound and closed after 200 ms without any, which plays out its last period.
// A client may say its rate (SOUND_RATE) and soundd converts it to the card's 48 kHz; the sample format is always
// 16-bit signed stereo (SDL converts that).
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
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
    uint32_t rate;               // the rate of its PCM (SOUND_RATE); 48000 is the card's and is copied as it is
    uint32_t pos, step;          // resampling: where the next output frame lies between prev and the next input frame (16.16)
    int16_t prev[2];
    bool have_prev;
    uint8_t part[4];             // the start of a frame the last read ended in the middle of
    int nparts;
    int16_t buf[BUF_SIZE / 2];
};

static struct client clients[MAX_CLIENTS];
static int master = 100, dsp = -1;
static int away = -1; // M55c: the sound goes to this socket instead of the card (a session over the network)

static int percent(uint32_t v)
{
    return v > 100 ? 100 : (int)v;
}

// the most frames one input frame can make at the card's rate (1 when it is the card's)
static int max_out(const struct client *c)
{
    return c->rate == 48000 ? 1 : (int)(48000 / c->rate) + 2;
}

// Linear interpolation from the client's rate to 48 kHz: reads what fits and appends the converted frames.
// shortcut: linear, not a filtered resampler (aliasing when going down is not removed); stereo only
static long resample(struct client *c)
{
    uint8_t in[1024];
    int room = (BUF_SIZE - c->len) / 4 / max_out(c) * 4; // input bytes whose output surely fits
    if (room > (int)sizeof(in) - 4)
        room = (int)sizeof(in) - 4;
    if (room < 4)
        return 0;
    memcpy(in, c->part, c->nparts);
    long n = read(c->fd, in + c->nparts, c->left < (uint32_t)room ? c->left : (uint32_t)room);
    if (n <= 0)
        return -1;
    c->left -= n;
    int total = c->nparts + (int)n, frames = total / 4;
    for (int f = 0; f < frames; f++)
    {
        const int16_t *cur = (const int16_t *)(in + f * 4);
        if (!c->have_prev)
        {
            c->prev[0] = cur[0], c->prev[1] = cur[1];
            c->have_prev = true;
            c->pos = 0;
        }
        for (; c->pos < 65536; c->pos += c->step)
        {
            c->buf[c->len / 2] = c->prev[0] + (int)(((int64_t)(cur[0] - c->prev[0]) * c->pos) >> 16);
            c->buf[c->len / 2 + 1] = c->prev[1] + (int)(((int64_t)(cur[1] - c->prev[1]) * c->pos) >> 16);
            c->len += 4;
        }
        c->pos -= 65536;
        c->prev[0] = cur[0], c->prev[1] = cur[1];
    }
    c->nparts = total - frames * 4;
    memcpy(c->part, in + frames * 4, c->nparts);
    return n;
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
            if (c->hdr[0] > SOUND_RATE || (c->hdr[0] != SOUND_PCM && c->left != 4))
                return -1;
        }
    }
    else if (c->hdr[0] == SOUND_PCM)
    {
        if (c->rate != 48000)
        {
            if (resample(c) < 0)
                return -1;
        }
        else
        {
            long room = BUF_SIZE - c->len;
            n = read(c->fd, (char *)c->buf + c->len, c->left < room ? c->left : room);
            if (n <= 0)
                return -1;
            c->len += n;
            c->left -= n;
        }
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
            else if (c->hdr[0] == SOUND_RATE)
            {
                if (c->value < 8000 || c->value > 192000)
                    return -1;
                c->rate = c->value;
                c->step = (uint32_t)((uint64_t)c->value * 65536 / 48000);
                c->have_prev = false;
                c->nparts = 0;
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

// at the card's pace, whoever listens: what the socket has no room for is lost
static void play_away(const int16_t *out, int bytes)
{
    static int64_t due; // when what was sent so far has been heard
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    int64_t now = t.tv_sec * 1000000ll + t.tv_nsec / 1000;
    if (due < now)
        due = now;
    send(away, out, (size_t)bytes, MSG_DONTWAIT | MSG_NOSIGNAL);
    due += bytes / 4 * 1000000ll / 48000;
    if (due - now > 60000) // 60 ms ahead, so a late round is not heard
        usleep((useconds_t)(due - now - 60000));
}

static void play(const int16_t *out, int bytes)
{
    if (away >= 0)
    {
        play_away(out, bytes);
        return;
    }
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
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", sound_path());
    unlink(a.sun_path);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0 || bind(srv, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(srv, 8) < 0)
    {
        dprintf(STDERR_FILENO, "soundd: cannot listen on %s: %s\n", a.sun_path, strerror(errno));
        return 1;
    }
    chmod(a.sun_path, away >= 0 ? 0600 : 0666);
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
            if (c->fd >= 0 && !c->eof && (c->hdrn < 8 || c->hdr[0] != SOUND_PCM || c->len + 4 * max_out(c) <= BUF_SIZE + 3))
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
                *c = (struct client){ .fd = fd, .volume = 100, .rate = 48000, .step = 65536 };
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
    if (argc == 3 && strcmp(argv[1], "to") == 0)
        away = atoi(argv[2]);
    if (argc == 1 || away >= 0)
        return serve();
    int fd = argc == 3 && strcmp(argv[1], "master") == 0 ? sound_connect() : -1;
    if (fd < 0 || sound_control(fd, SOUND_MASTER_VOLUME, atoi(argv[2])) < 0)
    {
        dprintf(STDERR_FILENO, "usage: soundd [master PERCENT] (needs a running soundd)\n");
        return 1;
    }
    return 0;
}
