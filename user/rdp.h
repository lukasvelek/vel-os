#pragma once
// M55c: Remote Desktop's protocol (MS-RDPBCGR), the side that has the picture, for Windows' own client. It shares the
// picture, the tiles and the socket to wm with rfb.h, and the same confinement. TLS with our own certificate; the login
// screen asks for the password, so no NLA. Screen updates are bitmaps in the RDP 6 planar codec; the desktop takes the
// client window's size (MS-RDPEDISP); the clipboard is Unicode text (MS-RDPECLIP).
// shortcut: lossless bitmaps, no RemoteFX or H.264: fine on a local network, slow for moving pictures over a thin line;
// one monitor; 32-bit colour only
#include <time.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include "rfb.h"

#define RDP_USER 1100    // MCS channels: the user's own, the screen's, then the virtual ones from RDP_FIRST
#define RDP_IO 1003
#define RDP_FIRST 1004
#define RDP_SERVER 1002
#define RDP_SHARE 0x000103eau
#define RDP_CHANNELS 31
#define RDP_HEAD 32      // room before a body for its headers
#define RDP_VC_CHUNK 1600
#define RDP_TILE_H 32    // a raw tile then fits in one fast-path packet
#define RDP_PACKET 15000
#define RDP_CLIP_MAX (REMOTE_TEXT * 2 + 64)

struct vchannel { uint8_t *data; uint32_t have, want; }; // a message put together from its chunks

static struct {
    mbedtls_ssl_context ssl;
    uint8_t in[70000];
    size_t have;
    enum { P_X224, P_MCS, P_ATTACH, P_INFO, P_ON } phase;
    int want_w, want_h;
    int channels, clip, dyn, disp;  // how many; the MCS ids of cliprdr and drdynvc, 0: none; disp: it is open
    int snd;                        // and of rdpsnd
    bool hears;                     // the client plays our format
    uint8_t block, heard;           // the last piece of sound sent, and the last it said it had played
    struct vchannel vc[RDP_CHANNELS];
    bool clip_long, clip_ready;     // the client's format lists have long names
    char text[REMOTE_TEXT];         // the clipboard of the desktop
    size_t text_len;
    uint8_t *planes;
} d;

static int rdp_random(void *ctx, unsigned char *out, size_t n)
{
    (void)ctx;
    for (size_t at = 0; at < n; at += 256)
        if (getentropy(out + at, n - at < 256 ? n - at : 256) != 0)
            return -1;
    return 0;
}

static int rdp_bio_send(void *ctx, const unsigned char *p, size_t n)
{
    (void)ctx;
    ssize_t k = write(r.s, p, n);
    return k > 0 ? (int)k : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int rdp_bio_recv(void *ctx, unsigned char *p, size_t n)
{
    (void)ctx;
    ssize_t k = read(r.s, p, n);
    return k > 0 ? (int)k : MBEDTLS_ERR_SSL_CONN_EOF;
}

static void rdp_write(const uint8_t *p, size_t n)
{
    for (size_t at = 0; at < n;)
    {
        int k = mbedtls_ssl_write(&d.ssl, p + at, n - at);
        if (k <= 0)
            _exit(0);
        at += (size_t)k;
    }
}

// ---- numbers: little-endian, but for the outer layers ----

static void le16(unsigned v) { uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; put(b, 2); }
static void le32(uint32_t v) { le16(v & 0xffff), le16(v >> 16); }
static void zeros(size_t n) { rfb_need(n); memset(r.out + r.n, 0, n); r.n += n; }
static void le16_at(size_t at, unsigned v) { r.out[at] = (uint8_t)v, r.out[at + 1] = (uint8_t)(v >> 8); }
static unsigned g16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return g16(p) | (uint32_t)g16(p + 2) << 16; }

// a body is built in r.out after room for its headers, and sent with them
static void begin(void) { r.n = 0; zeros(RDP_HEAD); }

static void send_tpkt(uint8_t *at) // everything from at, which leaves 7 bytes before it
{
    size_t n = (size_t)(r.out + r.n - at) + 7;
    const uint8_t head[7] = { 3, 0, (uint8_t)(n >> 8), (uint8_t)n, 2, 0xf0, 0x80 };
    memcpy(at - 7, head, 7);
    rdp_write(at - 7, n);
    r.n = 0;
}

static void send_on(int channel)
{
    size_t n = r.n - RDP_HEAD;
    const uint8_t head[8] = { 0x68, (RDP_SERVER - 1001) >> 8, RDP_SERVER - 1001, (uint8_t)(channel >> 8), (uint8_t)channel, 0x70,
                              (uint8_t)(0x80 | n >> 8), (uint8_t)n };
    uint8_t *at = r.out + RDP_HEAD - sizeof(head);
    memcpy(at, head, sizeof(head));
    send_tpkt(at);
}

static void begin_data(int type) // a share data PDU
{
    begin();
    le16(0), le16(0x17), le16(RDP_SERVER), le32(RDP_SHARE);
    put8(0), put8(1), le16(0), put8((unsigned)type), put8(0), le16(0);
}

static void send_data(void)
{
    le16_at(RDP_HEAD, (unsigned)(r.n - RDP_HEAD));
    le16_at(RDP_HEAD + 12, (unsigned)(r.n - RDP_HEAD));
    send_on(RDP_IO);
}

// ---- virtual channels ----

static void send_vc(int channel, const uint8_t *p, size_t n)
{
    size_t at = 0;
    do
    {
        size_t k = n - at < RDP_VC_CHUNK ? n - at : RDP_VC_CHUNK;
        begin();
        le32((uint32_t)n), le32((at == 0 ? 1u : 0) | (at + k == n ? 2u : 0) | 0x10);
        put(p + at, k);
        send_on(channel);
        at += k;
    } while (at < n);
}

static void clip_head(uint8_t *p, unsigned type, unsigned flags, uint32_t len)
{
    const uint8_t h[8] = { (uint8_t)type, 0, (uint8_t)flags, 0, (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), 0 };
    memcpy(p, h, 8);
}

static void clip_offer(void) // "there is Unicode text here"
{
    uint8_t p[8 + 36] = { [8] = 13 };
    int n = d.clip_long ? 6 : 36;
    clip_head(p, 2, 0, (uint32_t)n);
    send_vc(d.clip, p, 8 + (size_t)n);
}

static void clip_send(void)
{
    uint8_t *p = malloc(8 + (d.text_len + 1) * 4);
    if (p == NULL)
        return;
    size_t n = 8;
    for (size_t i = 0; i < d.text_len;)
    {
        uint8_t c = (uint8_t)d.text[i++];
        uint32_t v = c < 0x80 ? c : c >= 0xf0 ? c & 7 : c >= 0xe0 ? c & 15 : c & 31;
        for (int more = c < 0xc0 ? 0 : c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3; more > 0 && i < d.text_len; more--)
            v = v << 6 | ((uint8_t)d.text[i++] & 63);
        uint16_t u[2] = { (uint16_t)v, 0 };
        int k = 1;
        if (v == '\n')
            u[0] = '\r', u[1] = '\n', k = 2;
        else if (v > 0xffff)
            u[0] = (uint16_t)(0xd800 | (v - 0x10000) >> 10), u[1] = (uint16_t)(0xdc00 | ((v - 0x10000) & 1023)), k = 2;
        memcpy(p + n, u, (size_t)k * 2);
        n += (size_t)k * 2;
    }
    p[n++] = 0, p[n++] = 0;
    clip_head(p, 5, 1, (uint32_t)n - 8);
    send_vc(d.clip, p, n);
    free(p);
}

static void clip_receive(const uint8_t *p, size_t n)
{
    static struct { struct remote_msg m; char text[REMOTE_TEXT]; } out;
    out.m = (struct remote_msg){ .type = REMOTE_CLIP };
    size_t k = 0;
    for (size_t i = 0; i + 1 < n && k + 4 <= sizeof(out.text); i += 2)
    {
        uint32_t v = g16(p + i);
        if (v == 0)
            break;
        if (v == '\r')
            continue;
        if (v >= 0xd800 && v < 0xdc00 && i + 3 < n)
            v = 0x10000 + ((v & 1023) << 10 | (g16(p + (i += 2)) & 1023));
        if (v < 0x80)
            out.text[k++] = (char)v;
        else if (v < 0x800)
            out.text[k++] = (char)(0xc0 | v >> 6), out.text[k++] = (char)(0x80 | (v & 63));
        else if (v < 0x10000)
            out.text[k++] = (char)(0xe0 | v >> 12), out.text[k++] = (char)(0x80 | (v >> 6 & 63)), out.text[k++] = (char)(0x80 | (v & 63));
        else
            out.text[k++] = (char)(0xf0 | v >> 18), out.text[k++] = (char)(0x80 | (v >> 12 & 63)),
            out.text[k++] = (char)(0x80 | (v >> 6 & 63)), out.text[k++] = (char)(0x80 | (v & 63));
    }
    write(r.ctl, &out, sizeof(out.m) + k);
}

static void on_clip(const uint8_t *p, size_t n)
{
    if (n < 8)
        return;
    unsigned type = g16(p), flags = g16(p + 2);
    uint32_t len = g32(p + 4);
    p += 8, n -= 8;
    if (len < n)
        n = len;
    uint8_t out[8 + 4];
    if (type == 7 && n >= 16) // the client's abilities
        d.clip_long = g32(p + 12) & 2;
    else if (type == 2) // it has something: take it if there is text
    {
        clip_head(out, 3, 1, 0);
        send_vc(d.clip, out, 8);
        bool text = false;
        for (size_t at = 0; at + 4 <= n && !text;)
        {
            text = g32(p + at) == 13;
            at += 4;
            if (!d.clip_long)
                at += 32;
            else
            {
                while (at + 1 < n && g16(p + at) != 0)
                    at += 2;
                at += 2;
            }
        }
        if (text)
        {
            clip_head(out, 4, 0, 4);
            memcpy(out + 8, (uint8_t[]){ 13, 0, 0, 0 }, 4);
            send_vc(d.clip, out, 12);
        }
        d.clip_ready = true;
    }
    else if (type == 4 && n >= 4)
    {
        if (g32(p) == 13)
            clip_send();
        else
            clip_head(out, 5, 2, 0), send_vc(d.clip, out, 8);
    }
    else if (type == 5 && (flags & 1))
        clip_receive(p, n);
}

static void on_dyn(const uint8_t *p, size_t n)
{
    static const char name[] = "Microsoft::Windows::RDS::DisplayControl";
    if (n < 2)
        return;
    int cmd = p[0] >> 4, id = 1 << (p[0] & 3); // bytes of the channel's number
    id = id > 4 ? 4 : id;
    if (cmd == 5) // it can: open the one channel we have
    {
        uint8_t out[2 + sizeof(name)] = { 0x10, 1 };
        memcpy(out + 2, name, sizeof(name));
        send_vc(d.dyn, out, sizeof(out));
    }
    else if (cmd == 1 && n >= (size_t)id + 5 && p[1] == 1 && g32(p + 1 + id) == 0)
    {
        uint8_t out[2 + 20] = { 0x30, 1, 5, 0, 0, 0, 20, 0, 0, 0, 1, 0, 0, 0, REMOTE_MAX_W & 255, REMOTE_MAX_W >> 8, 0, 0, REMOTE_MAX_H & 255, REMOTE_MAX_H >> 8 };
        send_vc(d.dyn, out, sizeof(out));
        d.disp = 1;
    }
    else if (cmd == 3 && p[1] == 1 && n >= (size_t)id + 1 + 16 + 40) // a monitor layout: the first monitor's size
    {
        p += 1 + id;
        if (g32(p) == 2 && g32(p + 12) >= 1)
            to_wm(REMOTE_SIZE, (int)(g32(p + 16 + 12) & ~1u), (int)g32(p + 16 + 16));
    }
}

// ---- sound (MS-RDPEA): the one format soundd makes, 48 kHz 16-bit stereo ----

static void sound_start(void)
{
    static const uint8_t formats[4 + 20 + 18] = { 7, 0, 38, 0, [4 + 14] = 1, [4 + 17] = 6, /* version */
                                                  [24] = 1, 0, 2, 0, 0x80, 0xbb, 0, 0, 0, 0xee, 2, 0, 4, 0, 16, 0 };
    send_vc(d.snd, formats, sizeof(formats));
}

static void on_sound(const uint8_t *p, size_t n) // from the client
{
    if (n >= 4 + 20 && p[0] == 7)
        d.hears = g16(p + 4 + 14) >= 1;
    else if (n >= 7 && p[0] == 5)
        d.heard = p[6];
}

static void sound_out(void) // from the session's soundd, a piece of up to 4 KiB at a time
{
    uint8_t in[8192], head[16] = { 2 };
    ssize_t n = recv(r.sound, in + 4, sizeof(in) - 4, MSG_DONTWAIT);
    if (n <= 0)
    {
        if (n == 0)
            close(r.sound), r.sound = -1;
        return;
    }
    if (!d.hears || n < 8 || (uint8_t)(d.block - d.heard) > 24) // half a second behind: better a gap than an echo
        return;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    unsigned ms = (unsigned)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
    head[2] = (uint8_t)(n + 8), head[3] = (uint8_t)((n + 8) >> 8);
    head[4] = (uint8_t)ms, head[5] = (uint8_t)(ms >> 8);
    head[8] = ++d.block;
    memcpy(head + 12, in + 4, 4); // the first four bytes go with the header, and their place in the rest is empty
    send_vc(d.snd, head, sizeof(head));
    memset(in + 4, 0, 4);
    send_vc(d.snd, in + 4, (size_t)n);
}

static void on_vc(int channel, const uint8_t *p, size_t n)
{
    if (channel < RDP_FIRST || channel >= RDP_FIRST + d.channels || n < 8)
        return;
    struct vchannel *v = &d.vc[channel - RDP_FIRST];
    uint32_t total = g32(p), flags = g32(p + 4);
    p += 8, n -= 8;
    if (channel != d.clip && channel != d.dyn && channel != d.snd)
        return;
    if (flags & 1)
    {
        free(v->data);
        v->data = total <= RDP_CLIP_MAX ? malloc(total + 1) : NULL; // longer: not taken
        v->have = 0, v->want = total;
    }
    if (v->data == NULL || n > v->want - v->have)
        return;
    memcpy(v->data + v->have, p, n);
    v->have += (uint32_t)n;
    if (!(flags & 2))
        return;
    if (channel == d.clip)
        on_clip(v->data, v->have);
    else if (channel == d.snd)
        on_sound(v->data, v->have);
    else
        on_dyn(v->data, v->have);
    free(v->data);
    v->data = NULL;
}

// ---- the picture ----

// one colour plane: the first line as it is, the others as differences from the line below (the picture is upside
// down), in runs. Returns the end, or NULL when it would not be shorter than the plane
static uint8_t *plane_rle(uint8_t *at, const uint8_t *p, int w, int h)
{
    const uint8_t *end = at + w * h;
    uint8_t line[TILE];
    for (int y = 0; y < h; y++, p += w)
    {
        for (int x = 0; x < w; x++)
        {
            int8_t diff = (int8_t)(y > 0 ? p[x] - p[x - w] : 0);
            line[x] = y == 0 ? p[x] : (uint8_t)(diff >= 0 ? diff * 2 : -diff * 2 - 1);
        }
        uint8_t last = 0;
        for (int x = 0; x < w;)
        {
            int raw = 0, run = 0;
            while (raw < 15 && x + raw < w) // up to where a run of three or more starts
            {
                uint8_t before = raw > 0 ? line[x + raw - 1] : last;
                if (x + raw + 2 < w && line[x + raw] == before && line[x + raw + 1] == before && line[x + raw + 2] == before)
                    break;
                raw++;
            }
            if (raw > 0)
                last = line[x + raw - 1];
            while (x + raw + run < w && line[x + raw + run] == last && run < (raw ? 15 : 47))
                run++;
            if (run < 3)
                run = 0;
            if (at + raw + 1 > end)
                return NULL;
            *at++ = (uint8_t)(run >= 32 ? (run - 32) << 4 | 2 : run >= 16 ? (run - 16) << 4 | 1 : raw << 4 | run);
            memcpy(at, line + x, (size_t)raw);
            at += raw;
            x += raw + run;
        }
    }
    return at;
}

static void rdp_flush(int code) // the update from RDP_HEAD on, as a fast-path packet
{
    size_t n = r.n - RDP_HEAD, all = n + 6;
    if (n == 0)
        return;
    uint8_t *at = r.out + RDP_HEAD - 6;
    const uint8_t head[6] = { 0, (uint8_t)(0x80 | all >> 8), (uint8_t)all, (uint8_t)code, (uint8_t)n, (uint8_t)(n >> 8) };
    memcpy(at, head, 6);
    rdp_write(at, all);
    r.n = 0;
}

static void put_tile(int x, int y, int w, int h)
{
    int wide = (w + 3) & ~3; // a bitmap's width is a multiple of four; right says how much of it shows
    size_t size = (size_t)wide * h;
    uint8_t *plane = d.planes;
    for (int j = 0; j < h; j++)
    {
        const uint32_t *from = row_at(x, y + h - 1 - j);
        for (int i = 0; i < wide; i++)
        {
            uint32_t c = from[i < w ? i : w - 1];
            size_t at = (size_t)j * wide + i;
            plane[at] = (uint8_t)(c >> 16), plane[size + at] = (uint8_t)(c >> 8), plane[2 * size + at] = (uint8_t)c;
        }
    }
    if (r.n + 18 + 2 + 3 * size > RDP_HEAD + RDP_PACKET)
    {
        rdp_flush(1);
        r.n = 0;
    }
    if (r.n == 0)
        begin(), le16(1), le16(0);
    le16_at(RDP_HEAD + 2, g16(r.out + RDP_HEAD + 2) + 1);
    le16((unsigned)x), le16((unsigned)y), le16((unsigned)(x + w - 1)), le16((unsigned)(y + h - 1));
    le16((unsigned)wide), le16((unsigned)h), le16(32), le16(0x401), le16(0);
    rfb_need(2 + 3 * size);
    size_t start = r.n;
    uint8_t *at = r.out + start;
    *at++ = 0x30; // no alpha, runs
    for (int i = 0; i < 3 && at != NULL; i++)
        at = plane_rle(at, plane + (size_t)i * size, wide, h);
    if (at == NULL)
    {
        at = r.out + start;
        *at++ = 0x20;
        memcpy(at, plane, 3 * size);
        at += 3 * size;
        *at++ = 0;
    }
    r.n = (size_t)(at - r.out);
    le16_at(start - 2, (unsigned)(r.n - start));
}

static void rdp_update(void)
{
    if (!r.ready)
        return;
    r.n = 0;
    for (int ty = 0; ty * TILE < r.h; ty++)
    {
        int columns = (r.w + TILE - 1) / TILE;
        bool any = false;
        for (int tx = 0; tx < columns; tx++)
            any |= r.dirty[ty][tx];
        if (!any)
            continue;
        read_picture_row(ty);
        for (int tx = 0; tx < columns; tx++)
        {
            if (!r.dirty[ty][tx])
                continue;
            for (int y = ty * TILE; y < (ty + 1) * TILE && y < r.h; y += RDP_TILE_H)
            {
                int x = tx * TILE, w = x + TILE > r.w ? r.w - x : TILE, h = y + RDP_TILE_H > r.h ? r.h - y : RDP_TILE_H;
                bool send = !r.known[ty][tx];
                for (int j = 0; j < h; j++)
                {
                    size_t at = (size_t)(y + j) * REMOTE_MAX_W + x;
                    send |= memcmp(r.now + at, r.sent + at, (size_t)w * 4) != 0;
                    memcpy(r.sent + at, r.now + at, (size_t)w * 4);
                }
                if (send)
                    put_tile(x, y, w, h);
            }
            r.dirty[ty][tx] = false;
            r.known[ty][tx] = true;
        }
    }
    if (r.n > 0)
        rdp_flush(1);
}

// ---- getting to a desktop ----

static void capability(unsigned type, unsigned len) { le16(type), le16(len); }

static void demand_active(void)
{
    r.ready = false;
    begin();
    le16(0), le16(0x11), le16(RDP_SERVER), le32(RDP_SHARE), le16(4), le16(0), put("RDP", 4);
    size_t caps = r.n;
    le16(8), le16(0);
    capability(1, 24), le16(1), le16(3), le16(0x200), le16(0), le16(0), le16(0x405), le16(0), le16(0), le16(0), put8(1), put8(1); // general
    capability(2, 28), le16(32), le16(1), le16(1), le16(1), le16((unsigned)r.w), le16((unsigned)r.h), le16(0), le16(1), le16(1),
        put8(0), put8(8), le16(1), le16(0);                                                                                      // bitmaps
    capability(3, 88), zeros(20), le16(1), le16(20), le16(0), le16(1), le16(0), le16(0x22), zeros(32 + 2 + 2 + 4), le32(230400), zeros(8); // no orders
    capability(8, 10), le16(1), le16(20), le16(20);                                                                              // pointers
    capability(13, 88), le16(0x3d), zeros(82);                                                                                  // input: scancodes, fast path, Unicode
    capability(20, 12), le32(0), le32(RDP_VC_CHUNK);
    capability(9, 8), le16(RDP_SERVER), le16(0);
    capability(14, 8), le16(1), le16(0);
    le16_at(RDP_HEAD + 12, (unsigned)(r.n - caps));
    le32(0);
    le16_at(RDP_HEAD, (unsigned)(r.n - RDP_HEAD));
    send_on(RDP_IO);
}

static void deactivate(void)
{
    begin();
    le16(13), le16(0x16), le16(RDP_SERVER), le32(RDP_SHARE), le16(1), put8(0);
    send_on(RDP_IO);
}

static void on_data(int type, const uint8_t *p, size_t n)
{
    switch (type)
    {
    case 31: // synchronize
        begin_data(31), le16(1), le16(RDP_USER), send_data();
        break;
    case 20: // control: cooperate, or a request for it
        if (n < 8)
            break;
        if (g16(p) == 4)
            begin_data(20), le16(4), le16(0), le32(0), send_data();
        else if (g16(p) == 1)
            begin_data(20), le16(2), le16(RDP_USER), le32(RDP_SERVER), send_data();
        break;
    case 39: // the font list: the client is ready
        begin_data(40), le16(0), le16(0), le16(3), le16(4), send_data();
        begin(), rdp_flush(5);
        r.ready = true;
        mark(0, 0, r.w, r.h, true);
        break;
    case 33: // refresh
        mark(0, 0, r.w, r.h, true);
        break;
    case 36: // may it close the window? it asks and then does
        begin_data(37), send_data();
        break;
    }
}

static void clip_start(void)
{
    static const uint8_t caps[8 + 16] = { 7, 0, 0, 0, 16, 0, 0, 0, 1, 0, 0, 0, 1, 0, 12, 0, 2, 0, 0, 0, 2 }, ready[8] = { 1 };
    send_vc(d.clip, caps, sizeof(caps));
    send_vc(d.clip, ready, sizeof(ready));
}

static void on_info(void) // the client's settings came: a licence is not needed, and the desktop
{
    static const uint8_t licence[] = { 0x80, 0, 0, 0, 0xff, 3, 16, 0, 7, 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0 };
    begin(), put(licence, sizeof(licence)), send_on(RDP_IO);
    demand_active();
    if (d.clip)
        clip_start();
    if (d.snd)
        sound_start();
    if (d.dyn)
        send_vc(d.dyn, (const uint8_t[]){ 0x50, 0, 1, 0 }, 4);
    d.phase = P_ON;
}

// ---- input ----

static void rdp_events(const struct sys_input_event *e, int n)
{
    struct { struct remote_msg m; struct sys_input_event e[6]; } p = { .m = { .type = REMOTE_EVENTS } };
    memcpy(p.e, e, (size_t)n * sizeof(*e));
    p.e[n++] = (struct sys_input_event){ .type = SYS_EV_SYN };
    if (write(r.ctl, &p, sizeof(p.m) + (size_t)n * sizeof(p.e[0])) < 0 && errno != EPIPE)
        _exit(0);
}

static void rdp_scancode(int code, bool extended, bool up)
{
    // as kernel/drivers/input.c: Linux's codes are the scancodes, but for the keys with 0xE0
    static const uint8_t other[128] = { [0x1c] = 96, [0x1d] = 97, [0x35] = 98, [0x38] = 100, [0x47] = 102, [0x48] = 103, [0x49] = 104,
                                        [0x4b] = 105, [0x4d] = 106, [0x4f] = 107, [0x50] = 108, [0x51] = 109, [0x52] = 110,
                                        [0x53] = 111, [0x5b] = 125, [0x5c] = 126 };
    code &= 127;
    if (extended)
        code = other[code];
    if (code != 0)
        rdp_events(&(struct sys_input_event){ .type = SYS_EV_KEY, .code = (uint16_t)code, .value = !up }, 1);
}

static void rdp_mouse(unsigned flags, unsigned x, unsigned y)
{
    struct sys_input_event e[4];
    int n = 0;
    if (flags & 0x200) // the wheel: a nine-bit number, 120 a notch
    {
        int turn = (int)(flags & 0x1ff) - (flags & 0x100 ? 512 : 0);
        turn = turn / 120 != 0 ? turn / 120 : turn > 0 ? 1 : -1;
        e[n++] = (struct sys_input_event){ .type = SYS_EV_REL, .code = SYS_REL_WHEEL, .value = turn };
        rdp_events(e, n);
        return;
    }
    e[n++] = (struct sys_input_event){ .type = SYS_EV_ABS, .code = SYS_ABS_X, .value = (int)x };
    e[n++] = (struct sys_input_event){ .type = SYS_EV_ABS, .code = SYS_ABS_Y, .value = (int)y };
    int button = flags & 0x1000 ? SYS_BTN_LEFT : flags & 0x2000 ? SYS_BTN_LEFT + 1 : flags & 0x4000 ? SYS_BTN_LEFT + 2 : 0;
    if (button)
        e[n++] = (struct sys_input_event){ .type = SYS_EV_KEY, .code = (uint16_t)button, .value = (flags & 0x8000) != 0 };
    rdp_events(e, n);
}

static void rdp_unicode(unsigned c, bool up) { to_wm(REMOTE_KEYSYM, (int)(c < 256 ? c : 0x01000000u + c), !up); }

static void on_fast_input(const uint8_t *p, size_t n)
{
    int count = p[0] >> 2 & 15;
    size_t at = p[1] & 0x80 ? 3 : 2;
    if (p[0] >> 6) // signed or encrypted: not under TLS
        _exit(0);
    if (count == 0 && at < n)
        count = p[at++];
    for (; count > 0 && at < n; count--)
    {
        int code = p[at] >> 5, flags = p[at] & 31;
        size_t size = code == 0 ? 2 : code == 1 || code == 2 ? 7 : code == 4 ? 3 : code == 6 ? 5 : code == 5 ? 7 : 1;
        if (at + size > n)
            return;
        const uint8_t *e = p + at + 1;
        if (code == 0)
            rdp_scancode(e[0], flags & 2, flags & 1);
        else if (code == 1)
            rdp_mouse(g16(e), g16(e + 2), g16(e + 4));
        else if (code == 4)
            rdp_unicode(g16(e), flags & 1);
        at += size;
    }
}

static void on_slow_input(const uint8_t *p, size_t n)
{
    if (n < 4)
        return;
    size_t at = 4;
    for (unsigned count = g16(p); count > 0 && at + 12 <= n; count--, at += 12)
    {
        const uint8_t *e = p + at + 6;
        unsigned type = g16(p + at + 4);
        if (type == 4)
            rdp_scancode((int)g16(e + 2), g16(e) & 0x100, g16(e) & 0x8000);
        else if (type == 5)
            rdp_unicode(g16(e + 2), g16(e) & 0x8000);
        else if (type == 0x8001)
            rdp_mouse(g16(e), g16(e + 2), g16(e + 4));
    }
}

// ---- packets ----

static bool find_client_data(const uint8_t *p, size_t n) // the blocks after "Duca" in the MCS connect
{
    size_t at = 0;
    while (at + 6 <= n && memcmp(p + at, "Duca", 4) != 0)
        at++;
    at += 4;
    if (at + 2 > n)
        return false;
    at += p[at] & 0x80 ? 2 : 1;
    bool core = false;
    while (at + 4 <= n)
    {
        unsigned type = g16(p + at), len = g16(p + at + 2);
        if (len < 4 || at + len > n)
            break;
        const uint8_t *b = p + at + 4;
        if (type == 0xc001 && len >= 12)
        {
            d.want_w = (int)g16(b + 4) & ~1, d.want_h = (int)g16(b + 6);
            core = true;
        }
        else if (type == 0xc003 && len >= 8)
        {
            uint32_t count = g32(b);
            if (count > RDP_CHANNELS || 8 + count * 12 > len)
                return false;
            d.channels = (int)count;
            for (int i = 0; i < d.channels; i++)
            {
                const char *name = (const char *)b + 4 + 12 * i;
                if (strncasecmp(name, "cliprdr", 8) == 0)
                    d.clip = RDP_FIRST + i;
                else if (strncasecmp(name, "drdynvc", 8) == 0)
                    d.dyn = RDP_FIRST + i;
                else if (strncasecmp(name, "rdpsnd", 8) == 0)
                    d.snd = RDP_FIRST + i;
            }
        }
        at += len;
    }
    return core;
}

static void mcs_connect(const uint8_t *p, size_t n)
{
    if (n < 2 || p[0] != 0x7f || p[1] != 0x65 || !find_client_data(p, n))
        _exit(0);
    // the desktop in the client's size before it hears of one: the greeter's wm answers when it runs
    to_wm(REMOTE_SIZE, d.want_w, d.want_h);
    for (bool sized = false; !sized;)
    {
        struct pollfd q = { .fd = r.ctl, .events = POLLIN };
        static _Alignas(8) uint8_t packet[65536];
        if (poll(&q, 1, 20000) <= 0)
            break;
        ssize_t k = recv(r.ctl, packet, sizeof(packet), MSG_DONTWAIT);
        struct remote_msg *m = (struct remote_msg *)packet;
        if (k < (ssize_t)sizeof(*m))
            _exit(0);
        if (m->type == REMOTE_SIZED && m->a >= REMOTE_MIN_W && m->a <= REMOTE_MAX_W && m->b >= REMOTE_MIN_H && m->b <= REMOTE_MAX_H)
            r.w = m->a, r.h = m->b, sized = true;
    }
    int pad = d.channels & 1 ? 2 : 0, net = 8 + 2 * d.channels + pad;
    int data = 12 + net + 12, gcc = 13 + 2 + data, user = 7 + 2 + gcc;
    begin();
    static const uint8_t domain[] = { 0x0a, 1, 0, 2, 1, 0, 0x30, 0x1a, 2, 1, 34, 2, 1, 3, 2, 1, 0, 2, 1, 1, 2, 1, 0, 2, 1, 1, 2, 3, 0, 0xff, 0xf8, 2, 1, 2 };
    put8(0x7f), put8(0x66), put8(0x82), put16((unsigned)(sizeof(domain) + 4 + user));
    put(domain, sizeof(domain));
    put8(4), put8(0x82), put16((unsigned)user);
    put("\x00\x05\x00\x14\x7c\x00\x01", 7), put16(0x8000u | (unsigned)gcc);
    put("\x14\x76\x0a\x01\x01\x00\x01\xc0\x00McDn", 13), put16(0x8000u | (unsigned)data);
    le16(0x0c01), le16(12), le32(0x00080004), le32(1);
    le16(0x0c03), le16((unsigned)net), le16(RDP_IO), le16((unsigned)d.channels);
    for (int i = 0; i < d.channels; i++)
        le16((unsigned)(RDP_FIRST + i));
    zeros((size_t)pad);
    le16(0x0c02), le16(12), le32(0), le32(0);
    send_tpkt(r.out + RDP_HEAD);
    d.phase = P_ATTACH;
}

static void on_share(const uint8_t *p, size_t n) // what came on the screen's channel
{
    if (n < 6)
        return;
    int type = g16(p + 2) & 15;
    if (type == 7 && n >= 18)
    {
        int what = p[14];
        if (what == 28)
            on_slow_input(p + 18, n - 18);
        else
            on_data(what, p + 18, n - 18);
    }
}

static void on_mcs(const uint8_t *p, size_t n)
{
    switch (p[0] >> 2)
    {
    case 1: // erect domain
        break;
    case 8: // disconnect
        _exit(0);
    case 10: // attach user
        begin(), put8(0x2e), put8(0), put16(RDP_USER - 1001), send_tpkt(r.out + RDP_HEAD);
        break;
    case 14: // join a channel
        if (n < 5)
            _exit(0);
        begin(), put8(0x3e), put8(0), put16(be16(p + 1)), put16(be16(p + 3)), put16(be16(p + 3)), send_tpkt(r.out + RDP_HEAD);
        break;
    case 25: // data
    {
        if (n < 8)
            _exit(0);
        int channel = (int)be16(p + 3);
        size_t at = p[6] & 0x80 ? 8 : 7;
        if (at > n)
            _exit(0);
        if (d.phase == P_ATTACH && channel == RDP_IO && n >= at + 4 && (g16(p + at) & 0x40))
            on_info();
        else if (d.phase == P_ON && channel == RDP_IO)
            on_share(p + at, n - at);
        else if (d.phase == P_ON)
            on_vc(channel, p + at, n - at);
        break;
    }
    default:
        _exit(0);
    }
}

static void on_packets(void) // whole ones in d.in
{
    size_t at = 0;
    while (d.have - at >= 4)
    {
        const uint8_t *p = d.in + at;
        size_t n = p[0] == 3 ? be16(p + 2) : p[1] & 0x80 ? (size_t)(p[1] & 127) << 8 | p[2] : p[1];
        if (n < (p[0] == 3 ? 8 : 3))
            _exit(0);
        if (d.have - at < n)
            break;
        if (p[0] != 3)
        {
            if (d.phase != P_ON || (p[0] & 3) != 0)
                _exit(0);
            on_fast_input(p, n);
        }
        else if (p[5] != 0xf0)
            _exit(0);
        else if (d.phase == P_MCS)
            mcs_connect(p + 7, n - 7);
        else
            on_mcs(p + 7, n - 7);
        at += n;
    }
    memmove(d.in, d.in + at, d.have - at);
    d.have -= at;
}

static void rdp_on_wm(void)
{
    static _Alignas(8) uint8_t packet[65536];
    ssize_t n = recv(r.ctl, packet, sizeof(packet), MSG_DONTWAIT);
    if (n <= 0)
    {
        if (n == 0 || errno != EAGAIN)
            close(r.ctl), r.ctl = -1; // as in rfb.h
        return;
    }
    struct remote_msg *m = (struct remote_msg *)packet;
    if (n < (ssize_t)sizeof(*m))
        return;
    if (m->type == REMOTE_DAMAGE)
        mark(m->a, m->b, m->c, m->d, false);
    else if (m->type == REMOTE_CLIP)
    {
        d.text_len = (size_t)n - sizeof(*m) < sizeof(d.text) ? (size_t)n - sizeof(*m) : sizeof(d.text);
        memcpy(d.text, m + 1, d.text_len);
        if (d.clip && d.clip_ready)
            clip_offer();
    }
    else if (m->type == REMOTE_SIZED && m->a >= REMOTE_MIN_W && m->a <= REMOTE_MAX_W && m->b >= REMOTE_MIN_H && m->b <= REMOTE_MAX_H
             && (m->a != r.w || m->b != r.h))
    {
        r.w = m->a, r.h = m->b;
        memset(r.known, 0, sizeof(r.known));
        if (d.phase == P_ON)
            deactivate(), demand_active();
    }
}

static void rdp_serve(int s, int chan, int show, int ctl, int w, int h, mbedtls_x509_crt *crt, mbedtls_pk_context *key)
{
    static mbedtls_ssl_config conf;
    r.s = s, r.chan = chan, r.show = show, r.ctl = ctl, r.w = w, r.h = h, r.sound = -1;
    r.now = malloc(REMOTE_BYTES);
    r.sent = malloc(REMOTE_BYTES);
    d.planes = malloc(TILE * RDP_TILE_H * 3);
    if (r.now == NULL || r.sent == NULL || d.planes == NULL)
        _exit(1);
    mbedtls_ssl_init(&d.ssl);
    mbedtls_ssl_config_init(&conf);
    if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0
        || mbedtls_ssl_conf_own_cert(&conf, crt, key) != 0)
        _exit(1);
    mbedtls_ssl_conf_rng(&conf, rdp_random, NULL);
    mbedtls_ssl_conf_max_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2); // Windows' client has no use for 1.3 here
    if (mbedtls_ssl_setup(&d.ssl, &conf) != 0)
        _exit(1);
    mbedtls_ssl_set_bio(&d.ssl, NULL, rdp_bio_send, rdp_bio_recv, NULL);
    rfb_confine();

    // the X.224 request, in the clear: it has to offer TLS
    uint8_t q[512];
    get(q, 4);
    size_t n = be16(q + 2);
    if (q[0] != 3 || n < 11 || n > sizeof(q))
        return;
    get(q + 4, n - 4);
    bool tls = n >= 19 && q[n - 8] == 1 && g16(q + n - 6) == 8 && (q[n - 4] & 1);
    const uint8_t yes[19] = { 3, 0, 0, 19, 14, 0xd0, 0, 0, 0x12, 0x34, 0, 2, 1, 8, 0, 1 }, no[19] = { 3, 0, 0, 19, 14, 0xd0, 0, 0, 0x12, 0x34, 0, 3, 0, 8, 0, 1 };
    r.n = 0, put(tls ? yes : no, 19), flush(); // no: "SSL is required"
    if (!tls || mbedtls_ssl_handshake(&d.ssl) != 0)
        return;
    d.phase = P_MCS;
    for (;;)
    {
        struct pollfd p[4] = { { .fd = s, .events = POLLIN }, { .fd = chan, .events = POLLIN }, { .fd = r.ctl, .events = POLLIN },
                               { .fd = r.sound, .events = POLLIN } };
        bool kept = mbedtls_ssl_check_pending(&d.ssl);
        if (poll(p, 4, kept ? 0 : -1) < 0 && errno != EINTR)
            return;
        if (p[3].fd >= 0 && p[3].revents)
            sound_out();
        if (p[1].revents)
            on_chan();
        else if (p[2].fd >= 0 && p[2].revents)
            rdp_on_wm();
        if (p[0].revents || kept)
        {
            int k = mbedtls_ssl_read(&d.ssl, d.in + d.have, sizeof(d.in) - d.have);
            if (k <= 0)
                return;
            d.have += (size_t)k;
            on_packets();
        }
        struct pollfd more = { .fd = r.ctl, .events = POLLIN }; // a burst of damage goes out as one
        if (r.ctl < 0 || poll(&more, 1, 0) <= 0)
            rdp_update();
    }
}
