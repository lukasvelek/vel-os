// PulseAudio for Linux programs (M50b): `linux` starts it next to its display server. It speaks version 12 of
// PulseAudio's native protocol (the last one without proplists; libpulse accepts any from 8 on) on
// $XDG_RUNTIME_DIR/pulse/native, and plays every stream through a connection of its own to soundd.
//
// A packet is a descriptor of five big-endian u32s { length, channel, offset high, offset low, flags } and its payload:
// samples for a stream, or on channel ~0 a command: tagged values, the first two its number and its tag.
//
// Pace: after each chunk of samples goes a SOUND_GET_MASTER, whose answer comes when soundd has read that far, and soundd
// stops reading at 16 KiB. So no more than that and one chunk are ever ahead of the card.
// shortcut: that is about 100 ms; games that want less need a smaller buffer in soundd, per client
// shortcut: GStreamer's pulsesink refuses servers before protocol 22 and plays through ALSA instead (gstreamer1.0-alsa, libasound2-plugins); speak 22 if more do
// shortcut: no recording (soundd has none for clients yet), no samples kept in the server, no notices of volume changes
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "sound.h"

#define CONNS 16
#define STREAMS 14          // soundd takes 16 clients
#define CHANNELS 8
#define PACKET_MAX 65536    // a command's length
#define BUFFER_MAX (1 << 20)
#define CHUNK 512           // frames sent to soundd at once
#define VOLUME_FULL 65536
#define NONE UINT32_MAX

enum { ERROR, TIMEOUT, REPLY, CREATE_PLAYBACK, DELETE_PLAYBACK, AUTH = 8, SET_NAME, LOOKUP_SINK, DRAIN = 12, STAT, LATENCY, SERVER_INFO = 20,
       SINK_INFO, SINK_LIST, SOURCE_LIST = 24, MODULE_LIST = 26, CLIENT_LIST = 28, INPUT_INFO, INPUT_LIST, OUTPUT_LIST = 32, SAMPLE_LIST = 34, SUBSCRIBE,
       SET_SINK_VOLUME, SET_INPUT_VOLUME, CORK = 41, FLUSH, TRIGGER, SET_STREAM_NAME = 46, PREBUF = 60, REQUEST, OVERFLOWED,
       UNDERFLOWED, SET_INPUT_MUTE = 69, SET_ATTR = 72, SET_RATE = 74 };
enum { E_COMMAND = 2, E_INVALID, E_NOENTITY = 5, E_PROTOCOL = 7, E_INTERNAL = 10, E_TOOLARGE = 18, E_NOTSUPPORTED };

struct conn {
    int fd; // -1: free
    bool authed;
    uint8_t head[20], *packet;
    uint32_t got, headn, left;  // of the packet, of the descriptor; payload bytes to come
    int stream;                 // the payload's, or -1: a command, or -2: nobody's
    char name[64];
};

struct stream {
    struct conn *owner; // NULL: free
    int fd;             // to soundd
    uint8_t format, channels, map[CHANNELS];
    uint32_t rate, frame; // bytes a frame
    float volume[CHANNELS], left[CHANNELS], right[CHANNELS]; // what each channel gives to each side
    bool corked, muted, filling, drain; // filling: waits for prebuf bytes, at the start and after running dry
    bool triggered; // the next samples play at once, however few
    uint32_t drain_tag;
    uint32_t max, target, prebuf, minreq; // buffer attributes
    int64_t asked;           // requested from the client and not here yet; below 0: it sent more, which it counts too
    uint8_t *buf;            // max bytes; byte i of the stream is at i % max
    uint64_t wr, rd;
    uint32_t unread;         // answers from soundd to come
    uint8_t out[8 + CHUNK * 4 + 12]; // a chunk for soundd, partly written
    uint32_t outn, outat;
    char name[64];
};

static struct conn conns[CONNS];
static struct stream streams[STREAMS];

// ---- tagged values ----

struct in { const uint8_t *p, *end; bool bad; };

static const uint8_t *take(struct in *in, char tag, uint32_t n)
{
    static const uint8_t none[256];
    if (in->bad || (size_t)(in->end - in->p) < (size_t)n + 1 || *in->p != tag)
    {
        in->bad = true;
        return none;
    }
    const uint8_t *v = in->p + 1;
    in->p += n + 1;
    return v;
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static uint32_t get_u32(struct in *in)
{
    return be32(take(in, 'L', 4));
}

static bool get_bool(struct in *in)
{
    if (!in->bad && in->p < in->end && *in->p == '0')
        return in->p++, false;
    take(in, '1', 0);
    return true;
}

static const char *get_string(struct in *in) // "" for none
{
    if (!in->bad && in->p < in->end && *in->p == 'N')
        return in->p++, "";
    const uint8_t *end = in->p < in->end ? memchr(in->p, 0, in->end - in->p) : NULL;
    if (end == NULL)
        in->bad = true;
    return (const char *)take(in, 't', in->bad ? 0 : (uint32_t)(end - in->p));
}

static uint8_t get_volume(struct in *in, float v[CHANNELS]) // how many channels
{
    uint8_t n = in->end - in->p >= 2 ? in->p[1] : 0;
    if (n < 1 || n > 32)
        in->bad = true;
    const uint8_t *p = take(in, 'v', in->bad ? 0 : 1 + 4 * n);
    for (int i = 0; i < CHANNELS && !in->bad; i++)
    {
        float x = (float)be32(p + 1 + 4 * (i < n ? i : 0)) / VOLUME_FULL; // PulseAudio's volumes are cubic
        v[i] = x > 4 ? 64 : x * x * x;
    }
    return n;
}

struct out { uint8_t buf[8192]; uint32_t n; }; // the longest answer, all streams, takes about 4 KiB

static void put(struct out *o, char tag, const void *data, uint32_t n)
{
    if (o->n + n + 1 > sizeof(o->buf))
        return;
    o->buf[o->n++] = (uint8_t)tag;
    memcpy(o->buf + o->n, data, n);
    o->n += n;
}

static void put_u32(struct out *o, uint32_t v)
{
    v = htobe32(v);
    put(o, 'L', &v, 4);
}

static void put_u64(struct out *o, char tag, uint64_t v)
{
    v = htobe64(v);
    put(o, tag, &v, 8);
}

static void put_string(struct out *o, const char *s)
{
    put(o, 't', s, (uint32_t)strlen(s) + 1);
}

static void put_bool(struct out *o, bool v)
{
    put(o, v ? '1' : '0', "", 0);
}

static void put_spec(struct out *o, uint8_t format, uint8_t channels, uint32_t rate)
{
    uint8_t v[6] = { format, channels, rate >> 24, rate >> 16, rate >> 8, rate };
    put(o, 'a', v, 6);
}

static void put_map(struct out *o, uint8_t n, const uint8_t *map)
{
    uint8_t v[1 + CHANNELS] = { n };
    memcpy(v + 1, map, n);
    put(o, 'm', v, 1 + n);
}

static void put_volume(struct out *o, uint8_t n, uint32_t volume)
{
    uint8_t v[1 + 4 * CHANNELS] = { n };
    for (int i = 0; i < n; i++)
        memcpy(v + 1 + 4 * i, &(uint32_t){ htobe32(volume) }, 4);
    put(o, 'v', v, 1 + 4 * n);
}

static struct out command(uint32_t what, uint32_t tag)
{
    struct out o = { .n = 20 };
    put_u32(&o, what);
    put_u32(&o, tag);
    return o;
}

static void drop_conn(struct conn *c);

static void send_out(struct conn *c, struct out *o)
{
    uint32_t head[5] = { htobe32(o->n - 20), NONE };
    memcpy(o->buf, head, 20);
    if (c->fd >= 0 && write(c->fd, o->buf, o->n) != (ssize_t)o->n) // it doesn't read what we say
        shutdown(c->fd, SHUT_RDWR); // seen by its next read
}

static void send_error(struct conn *c, uint32_t tag, uint32_t why)
{
    struct out o = command(ERROR, tag);
    put_u32(&o, why);
    send_out(c, &o);
}

static void send_event(struct stream *s, uint32_t what, uint32_t bytes)
{
    struct out o = command(what, NONE);
    put_u32(&o, (uint32_t)(s - streams));
    if (what == REQUEST)
        put_u32(&o, bytes);
    send_out(s->owner, &o);
}

// ---- streams ----

static uint32_t sample_size(uint8_t format) // 0: we don't play it
{
    switch (format)
    {
        case 0: return 1;                  // U8
        case 3: return 2;                  // S16LE
        case 5: case 7: case 11: return 4; // FLOAT32LE, S32LE, S24_32LE
        case 9: return 3;                  // S24LE
        default: return 0;
    }
}

static float sample(const struct stream *s, const uint8_t *p)
{
    int32_t i;
    float f;
    switch (s->format)
    {
        case 0: return ((float)*p - 128) / 128;
        case 3: return (float)(int16_t)(p[0] | p[1] << 8) / 32768;
        case 5: memcpy(&f, p, 4); return f >= -8 && f <= 8 ? f : 0; // and not NaN
        case 9: return (float)(int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) / 2147483648.0f;
        case 11: memcpy(&i, p, 4); return (float)(int32_t)((uint32_t)i << 8) / 2147483648.0f;
        default: memcpy(&i, p, 4); return (float)i / 2147483648.0f;
    }
}

// what each channel gives to left and right, by its position; loud mixes stay within full scale
static void set_sides(struct stream *s)
{
    float l = 0, r = 0;
    for (int i = 0; i < s->channels; i++)
    {
        uint8_t at = s->map[i];
        bool left = at == 1 || at == 5 || at == 8 || at == 10, right = at == 2 || at == 6 || at == 9 || at == 11;
        s->left[i] = left ? 1 : right || at == 7 ? 0 : at == 0 && s->channels == 1 ? 1 : 0.7f; // 7: the subwoofer's
        s->right[i] = right ? 1 : left || at == 7 ? 0 : at == 0 && s->channels == 1 ? 1 : 0.7f;
        l += s->left[i];
        r += s->right[i];
    }
    float most = l > r ? l : r;
    for (int i = 0; i < s->channels && most > 1; i++)
        s->left[i] /= most, s->right[i] /= most;
}

static void set_attr(struct stream *s, uint32_t max, uint32_t target, uint32_t prebuf, uint32_t minreq)
{
    uint32_t second = s->rate * s->frame, f = s->frame;
    s->max = (max > BUFFER_MAX ? BUFFER_MAX : max < 4 * f ? 4 * f : max) / f * f;
    s->target = target == NONE || target == 0 ? second / 2 : target;
    s->target = (s->target > s->max ? s->max : s->target < 2 * f ? 2 * f : s->target) / f * f;
    s->minreq = (minreq == NONE || minreq == 0 ? second / 50 : minreq) / f * f;
    if (s->minreq > s->target / 2)
        s->minreq = s->target / 2 / f * f;
    if (s->minreq < f)
        s->minreq = f;
    s->prebuf = (prebuf > s->target ? s->target : prebuf) / f * f; // NONE: all of it
}

static void put_attr(struct out *o, const struct stream *s)
{
    put_u32(o, s->max), put_u32(o, s->target), put_u32(o, s->prebuf), put_u32(o, s->minreq);
}

static void end_stream(struct stream *s)
{
    if (s->owner == NULL)
        return;
    close(s->fd); // soundd plays what it has
    free(s->buf);
    for (int i = 0; i < CONNS; i++)
        if (conns[i].stream == s - streams)
            conns[i].stream = -2;
    *s = (struct stream){ .fd = -1 };
}

static void ask(struct stream *s)
{
    int64_t want = s->target - (int64_t)(s->wr - s->rd) - s->asked;
    if (want >= s->minreq)
    {
        s->asked += want;
        send_event(s, REQUEST, (uint32_t)want);
    }
}

static void create(struct conn *c, uint32_t tag, struct in *in)
{
    const char *name = get_string(in);
    const uint8_t *spec = take(in, 'a', 6);
    uint8_t n = in->end - in->p >= 2 ? in->p[1] : 0;
    const uint8_t *map = take(in, 'm', n <= 32 ? 1 + n : 0);
    get_u32(in), get_string(in); // which sink: there is one
    uint32_t max = get_u32(in);
    bool corked = get_bool(in);
    uint32_t target = get_u32(in), prebuf = get_u32(in), minreq = get_u32(in);
    get_u32(in); // syncid
    float volume[CHANNELS];
    get_volume(in, volume);
    uint32_t rate = be32(spec + 2);
    if (in->bad || n != spec[1])
        return send_error(c, tag, E_PROTOCOL);
    if (sample_size(spec[0]) == 0 || n < 1 || n > CHANNELS || rate < 8000 || rate > 192000)
        return send_error(c, tag, E_NOTSUPPORTED);
    struct stream *s = streams;
    while (s < streams + STREAMS && s->owner != NULL)
        s++;
    int fd = s < streams + STREAMS ? sound_connect() : -1;
    if (fd < 0)
        return send_error(c, tag, s < streams + STREAMS ? E_INTERNAL : E_TOOLARGE);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    sound_control(fd, SOUND_RATE, rate);
    fcntl(fd, F_SETFL, O_NONBLOCK);

    *s = (struct stream){ .owner = c, .fd = fd, .format = spec[0], .channels = n, .rate = rate, .frame = n * sample_size(spec[0]),
                          .corked = corked, .filling = true };
    memcpy(s->map, map + 1, n);
    memcpy(s->volume, volume, sizeof(volume));
    snprintf(s->name, sizeof(s->name), "%s", name);
    set_sides(s);
    set_attr(s, max, target, prebuf, minreq);
    s->buf = calloc(1, s->max);
    if (s->buf == NULL)
    {
        end_stream(s);
        return send_error(c, tag, E_TOOLARGE);
    }
    s->asked = s->target;

    struct out o = command(REPLY, tag);
    put_u32(&o, (uint32_t)(s - streams)); // its channel in packets, and its index as a sink input
    put_u32(&o, (uint32_t)(s - streams));
    put_u32(&o, (uint32_t)s->asked);
    put_attr(&o, s);
    put_spec(&o, s->format, s->channels, s->rate);
    put_map(&o, s->channels, s->map);
    put_u32(&o, 0);
    put_string(&o, "velos");
    put_bool(&o, false);
    send_out(c, &o);
}

// the stream has played all it was given
static void ran_dry(struct stream *s)
{
    if (s->drain)
    {
        struct out o = command(REPLY, s->drain_tag);
        send_out(s->owner, &o);
        s->drain = false;
    }
    else if (!s->filling)
        send_event(s, UNDERFLOWED, 0);
    s->filling = true;
}

static bool wants_to_play(struct stream *s)
{
    if (s->owner == NULL || s->corked || s->outn > 0 || s->unread > 0)
        return false;
    uint64_t have = s->wr - s->rd;
    if (s->filling && (s->drain || ((have >= s->prebuf || s->triggered) && have >= s->frame)))
        s->filling = s->triggered = false;
    if (!s->filling && have < s->frame)
        ran_dry(s);
    return !s->filling;
}

static void play(struct stream *s)
{
    if (wants_to_play(s))
    {
        uint32_t frames = 0, size = s->frame / s->channels;
        int16_t *out = (int16_t *)(s->out + 8);
        for (; frames < CHUNK && s->wr - s->rd >= s->frame; frames++, s->rd += s->frame)
        {
            const uint8_t *p = s->buf + s->rd % s->max;
            float l = 0, r = 0;
            for (int i = 0; i < s->channels; i++)
            {
                float v = s->muted ? 0 : sample(s, p + i * size) * s->volume[i];
                l += v * s->left[i];
                r += v * s->right[i];
            }
            *out++ = (int16_t)(l >= 1 ? 32767 : l <= -1 ? -32768 : l * 32767);
            *out++ = (int16_t)(r >= 1 ? 32767 : r <= -1 ? -32768 : r * 32767);
        }
        uint32_t head[2] = { SOUND_PCM, frames * 4 }, mark[3] = { SOUND_GET_MASTER, 4, 0 };
        memcpy(s->out, head, 8);
        memcpy(s->out + 8 + frames * 4, mark, 12);
        s->outn = 8 + frames * 4 + 12;
        s->outat = 0;
        s->unread = 4;
        ask(s);
    }
    if (s->owner != NULL && s->outn > 0)
    {
        ssize_t n = write(s->fd, s->out + s->outat, s->outn - s->outat);
        if (n > 0 && (s->outat += (uint32_t)n) == s->outn)
            s->outn = 0;
    }
}

// samples from the client, as they come: n bytes for s
static bool feed(struct conn *c, struct stream *s, uint32_t n)
{
    uint8_t buf[16384];
    ssize_t got = read(c->fd, buf, n < sizeof(buf) ? n : sizeof(buf));
    if (got <= 0)
        return got < 0 && (errno == EAGAIN || errno == EINTR);
    c->left -= (uint32_t)got;
    if (s == NULL)
        return true;
    s->asked -= got;
    uint64_t room = s->max - (s->wr - s->rd);
    if ((uint64_t)got > room)
    {
        send_event(s, OVERFLOWED, 0);
        got = (ssize_t)room;
        s->asked -= c->left;
        c->stream = -2; // nor the rest of this packet: the next one starts with a whole frame again
    }
    for (ssize_t done = 0; done < got;)
    {
        uint64_t at = s->wr % s->max, k = s->max - at < (uint64_t)(got - done) ? s->max - at : (uint64_t)(got - done);
        memcpy(s->buf + at, buf + done, k);
        s->wr += k;
        done += (ssize_t)k;
    }
    return true;
}

// ---- commands ----

static const uint8_t stereo[2] = { 1, 2 };

static void put_sink(struct out *o)
{
    int master = sound_master();
    put_u32(o, 0);
    put_string(o, "velos");
    put_string(o, "VEL OS");
    put_spec(o, 3, 2, 48000);
    put_map(o, 2, stereo);
    put_u32(o, NONE);
    put_volume(o, 2, (uint32_t)(master < 0 ? 100 : master) * VOLUME_FULL / 100);
    put_bool(o, master == 0);
    put_u32(o, NONE);
    put(o, 'N', "", 0);
    put_u64(o, 'U', 100000);
    put_string(o, "soundd");
    put_u32(o, 0);
}

static void put_input(struct out *o, const struct stream *s)
{
    put_u32(o, (uint32_t)(s - streams));
    put_string(o, s->name);
    put_u32(o, NONE);
    put_u32(o, (uint32_t)(s->owner - conns));
    put_u32(o, 0);
    put_spec(o, s->format, s->channels, s->rate);
    put_map(o, s->channels, s->map);
    float v = s->volume[0], x = 1;
    for (int i = 0; i < 40 && v > 0; i++) // the cube root, by Newton
        x -= (x * x * x - v) / (3 * x * x);
    put_volume(o, s->channels, v > 0 ? (uint32_t)(x * VOLUME_FULL + 0.5f) : 0);
    put_u64(o, 'U', (s->wr - s->rd) / s->frame * 1000000 / s->rate);
    put_u64(o, 'U', 100000);
    put_string(o, "linear");
    put_string(o, "soundd");
    put_bool(o, s->muted);
}

static void put_latency(struct out *o, const struct stream *s, const uint8_t asked_at[8])
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint32_t tv[2] = { htobe32((uint32_t)now.tv_sec), htobe32((uint32_t)(now.tv_nsec / 1000)) };
    // soundd keeps its 16 KiB full while a stream plays, and one chunk more is on its way
    uint64_t sent = s->rd / s->frame, ahead = 16384 / 4 * (uint64_t)s->rate / 48000 + CHUNK;
    put_u64(o, 'U', (sent < ahead ? sent : ahead) * 1000000 / s->rate);
    put_u64(o, 'U', 0);
    put_bool(o, !s->corked && !s->filling);
    put(o, 'T', asked_at, 8);
    put(o, 'T', tv, 8);
    put_u64(o, 'r', s->wr);
    put_u64(o, 'r', s->rd);
}

static void handle(struct conn *c)
{
    struct in in = { c->packet, c->packet + c->got, false };
    uint32_t what = get_u32(&in), tag = get_u32(&in);
    if (in.bad)
        return drop_conn(c);
    if (what == AUTH)
    {
        c->authed = get_u32(&in) >= 8; // the directory is the user's alone, so the cookie proves nothing more
        if (!c->authed || in.bad)
            return send_error(c, tag, E_PROTOCOL);
        struct out o = command(REPLY, tag);
        put_u32(&o, 12);
        return send_out(c, &o);
    }
    if (!c->authed)
        return drop_conn(c);
    if (what == CREATE_PLAYBACK)
        return create(c, tag, &in);

    struct out o = command(REPLY, tag);
    struct stream *s = NULL;
    switch (what) // those about a stream start with it: the caller's own by channel, anyone's by index
    {
        case DELETE_PLAYBACK: case DRAIN: case LATENCY: case INPUT_INFO: case SET_INPUT_VOLUME: case CORK: case FLUSH: case TRIGGER:
        case SET_STREAM_NAME: case PREBUF: case SET_INPUT_MUTE: case SET_ATTR: case SET_RATE:
        {
            uint32_t i = get_u32(&in);
            bool any = what == INPUT_INFO || what == SET_INPUT_VOLUME || what == SET_INPUT_MUTE;
            if (in.bad || i >= STREAMS || streams[i].owner == NULL || (!any && streams[i].owner != c))
                return send_error(c, tag, in.bad ? E_PROTOCOL : E_NOENTITY);
            s = &streams[i];
        }
    }
    float volume[CHANNELS];
    switch (what)
    {
        case SET_NAME:
            snprintf(c->name, sizeof(c->name), "%s", get_string(&in));
            break;
        case LOOKUP_SINK:
            put_u32(&o, 0);
            break;
        case STAT:
            for (int i = 0; i < 5; i++)
                put_u32(&o, 0);
            break;
        case SERVER_INFO:
            put_string(&o, "pulsed"), put_string(&o, "12.0"), put_string(&o, getenv("USER") ? getenv("USER") : "user"), put_string(&o, "velos");
            put_spec(&o, 3, 2, 48000);
            put_string(&o, "velos"), put_string(&o, "");
            put_u32(&o, 1);
            break;
        case SINK_INFO: case SINK_LIST:
            put_sink(&o);
            break;
        case SOURCE_LIST: case MODULE_LIST: case OUTPUT_LIST: case SAMPLE_LIST: case SUBSCRIBE: // none, and nothing to tell
            break;
        case CLIENT_LIST:
            for (int i = 0; i < CONNS; i++)
                if (conns[i].fd >= 0)
                    put_u32(&o, (uint32_t)i), put_string(&o, conns[i].name), put_u32(&o, NONE), put_string(&o, "pulsed");
            break;
        case INPUT_INFO:
            put_input(&o, s);
            break;
        case INPUT_LIST:
            for (int i = 0; i < STREAMS; i++)
                if (streams[i].owner != NULL)
                    put_input(&o, &streams[i]);
            break;
        case SET_SINK_VOLUME:
        {
            get_u32(&in), get_string(&in);
            const uint8_t *first = in.end - in.p >= 6 ? in.p + 2 : NULL; // VEL OS's master volume is a percentage
            get_volume(&in, volume);
            if (in.bad || first == NULL)
                return send_error(c, tag, E_PROTOCOL);
            uint64_t percent = (uint64_t)be32(first) * 100 / VOLUME_FULL;
            sound_set_master(percent > 100 ? 100 : (int)percent);
            break;
        }
        case DELETE_PLAYBACK:
            end_stream(s);
            break;
        case DRAIN:
            s->drain = true;
            s->drain_tag = tag;
            return;
        case LATENCY:
        {
            const uint8_t *at = take(&in, 'T', 8);
            put_latency(&o, s, at);
            break;
        }
        case SET_INPUT_VOLUME:
            get_volume(&in, volume);
            if (!in.bad)
                memcpy(s->volume, volume, sizeof(volume));
            break;
        case SET_INPUT_MUTE:
            s->muted = get_bool(&in);
            break;
        case CORK:
            s->corked = get_bool(&in);
            break;
        case FLUSH:
            s->rd = s->wr; // what was asked for still comes
            s->filling = true;
            ask(s);
            break;
        case TRIGGER:
            s->triggered = s->filling;
            break;
        case PREBUF:
            s->filling = true;
            break;
        case SET_STREAM_NAME:
            snprintf(s->name, sizeof(s->name), "%s", get_string(&in));
            break;
        case SET_ATTR:
        {
            uint32_t max = s->max, target, prebuf, minreq;
            get_u32(&in); // the buffer keeps its size
            target = get_u32(&in), prebuf = get_u32(&in), minreq = get_u32(&in);
            if (in.bad)
                break;
            set_attr(s, max, target, prebuf, minreq);
            put_attr(&o, s);
            ask(s);
            break;
        }
        case SET_RATE:
        {
            uint32_t rate = get_u32(&in);
            if (in.bad || rate < 8000 || rate > 192000)
                return send_error(c, tag, E_INVALID);
            // shortcut: a chunk half sent to soundd makes this fail; the program asks again or keeps the old rate
            if (s->outn > 0 || sound_control(s->fd, SOUND_RATE, rate) < 0)
                return send_error(c, tag, E_INTERNAL);
            s->rate = rate;
            break;
        }
        default:
            return send_error(c, tag, what < 106 ? E_NOTSUPPORTED : E_COMMAND);
    }
    if (in.bad)
        return send_error(c, tag, E_PROTOCOL);
    send_out(c, &o);
}

// ---- connections ----

static void drop_conn(struct conn *c)
{
    for (int i = 0; i < STREAMS; i++)
        if (streams[i].owner == c)
            end_stream(&streams[i]);
    if (c->fd >= 0)
        close(c->fd);
    free(c->packet);
    *c = (struct conn){ .fd = -1, .stream = -2 };
}

static void receive(struct conn *c)
{
    if (c->headn < 20)
    {
        ssize_t n = read(c->fd, c->head + c->headn, 20 - c->headn);
        if (n <= 0)
        {
            if (n == 0 || (errno != EAGAIN && errno != EINTR))
                drop_conn(c);
            return;
        }
        if ((c->headn += (uint32_t)n) < 20)
            return;
        uint32_t len = be32(c->head), channel = be32(c->head + 4);
        c->left = len;
        c->got = 0;
        c->stream = channel == NONE ? -1 : channel < STREAMS && streams[channel].owner == c ? (int)channel : -2;
        if (channel == NONE && (len == 0 || len > PACKET_MAX || (c->packet = malloc(len)) == NULL))
            return drop_conn(c);
        if (channel != NONE && (be32(c->head + 16) & 0xFF000000)) // shared memory, which we said we don't have
            return drop_conn(c);
        int64_t offset = (int64_t)((uint64_t)be32(c->head + 8) << 32 | be32(c->head + 12));
        if (c->stream >= 0 && (offset != 0 || (c->head[19] != 0 && c->head[19] != 3)))
        {
            // a seek: 0 and 3 from the write position, 1 from the start, 2 from the read position; what is skipped is silent
            struct stream *s = &streams[c->stream];
            int64_t base = c->head[19] == 1 ? 0 : c->head[19] == 2 ? (int64_t)s->rd : (int64_t)s->wr;
            int64_t lo = (int64_t)s->rd, hi = lo + s->max;
            int64_t to = offset > hi - base ? hi : offset < lo - base ? lo : base + offset;
            to -= to % s->frame;
            for (; (int64_t)s->wr < to; s->wr++)
                s->buf[s->wr % s->max] = s->format == 0 ? 128 : 0;
            s->wr = (uint64_t)(to < lo ? lo : to);
        }
    }
    else if (c->stream != -1)
    {
        if (!feed(c, c->stream >= 0 ? &streams[c->stream] : NULL, c->left))
            return drop_conn(c);
    }
    else
    {
        ssize_t n = read(c->fd, c->packet + c->got, c->left);
        if (n <= 0)
        {
            if (n == 0 || (errno != EAGAIN && errno != EINTR))
                drop_conn(c);
            return;
        }
        c->got += (uint32_t)n;
        c->left -= (uint32_t)n;
        if (c->left > 0)
            return;
        c->headn = 0;
        handle(c);
        free(c->packet);
        c->packet = NULL;
    }
    if (c->left == 0)
        c->headn = 0;
}

int main(void)
{
    const char *run = getenv("XDG_RUNTIME_DIR");
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    if (run == NULL || snprintf(a.sun_path, sizeof(a.sun_path), "%s/pulse", run) >= (int)sizeof(a.sun_path) - 8)
        return 1;
    mkdir(a.sun_path, 0700);
    strcat(a.sun_path, "/native");
    unlink(a.sun_path);
    signal(SIGPIPE, SIG_IGN);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0 || bind(srv, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(srv, 8) < 0)
    {
        perror("pulsed: listen");
        return 1;
    }
    for (int i = 0; i < CONNS; i++)
        conns[i] = (struct conn){ .fd = -1, .stream = -2 };
    pid_t starter = getppid();
    while (getppid() == starter) // until the display server is gone
    {
        struct pollfd p[1 + CONNS + STREAMS] = { { .fd = srv, .events = POLLIN } };
        for (int i = 0; i < CONNS; i++)
            p[1 + i] = (struct pollfd){ .fd = conns[i].fd, .events = POLLIN };
        for (int i = 0; i < STREAMS; i++)
        {
            struct stream *s = &streams[i];
            play(s);
            p[1 + CONNS + i] = (struct pollfd){ .fd = s->owner != NULL ? s->fd : -1, .events = POLLIN | (s->outn > 0 ? POLLOUT : 0) };
        }
        if (poll(p, 1 + CONNS + STREAMS, 1000) <= 0)
            continue;
        for (int i = 0; i < STREAMS; i++)
        {
            struct stream *s = &streams[i];
            uint8_t answer[4];
            if (s->owner == NULL || !(p[1 + CONNS + i].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            ssize_t n = read(s->fd, answer, s->unread > 0 ? s->unread : 1);
            if (n > 0)
                s->unread -= s->unread < n ? s->unread : (uint32_t)n;
            else if (n == 0 || (errno != EAGAIN && errno != EINTR))
                drop_conn(s->owner); // soundd is gone: the program connects again, or goes on without sound
        }
        for (int i = 0; i < CONNS; i++)
            if (conns[i].fd >= 0 && p[1 + i].fd == conns[i].fd && p[1 + i].revents)
                receive(&conns[i]);
        if (p[0].revents & POLLIN)
        {
            int fd = accept(srv, NULL, NULL);
            struct conn *c = conns;
            while (c < conns + CONNS && c->fd >= 0)
                c++;
            if (fd >= 0 && c == conns + CONNS)
                close(fd);
            else if (fd >= 0)
            {
                fcntl(fd, F_SETFL, O_NONBLOCK);
                fcntl(fd, F_SETFD, FD_CLOEXEC);
                *c = (struct conn){ .fd = fd, .stream = -2 };
            }
        }
    }
    return 0;
}
