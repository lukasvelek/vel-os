#pragma once
// M55b: the RFB protocol (RFC 6143), the side that has the picture. Raw, ZRLE and Tight's JPEG encodings, the client's
// window size (ExtendedDesktopSize), the clipboard. Runs as nobody with only the system calls listed in rfb_confine.
// The picture is cut into 64x64 tiles; a tile is sent when wm said it was drawn and it differs from what the client has.
// shortcut: the clipboard is Latin-1, RFB's own; other characters become '?' (the Extended Clipboard encoding has UTF-8)
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <zlib.h>
#include <jpeglib.h>
#include <setjmp.h>
#include "raw_syscall.h"
#include "remote.h"

#define TILE 64
#define TILES_X ((REMOTE_MAX_W + TILE - 1) / TILE)
#define TILES_Y ((REMOTE_MAX_H + TILE - 1) / TILE)
enum { ENC_RAW = 0, ENC_TIGHT = 7, ENC_ZRLE = 16, ENC_SIZE = -223, ENC_EXTSIZE = -308, ENC_QUALITY0 = -32, ENC_QUALITY9 = -23 };

struct rfb_format { uint8_t bpp, depth, big, truecolour; uint16_t rmax, gmax, bmax; uint8_t rshift, gshift, bshift; };

static struct {
    int s, chan, show, ctl, sound;
    int w, h;                       // the picture's size
    uint32_t *now, *sent;           // the picture as read, and as the client has it (rows of REMOTE_MAX_W)
    bool dirty[TILES_Y][TILES_X];
    bool known[TILES_Y][TILES_X];   // sent holds what the client has
    bool asked, ready;              // the client waits for an update; it has finished the handshake
    bool zrle, tight, can_size, ext_size, tell_size;
    int size_reason, quality;       // quality: JPEG's 0 to 9, -1: no JPEG
    uint8_t mask;                   // the pointer's buttons
    struct rfb_format f;
    int cpixel, cpixel_at;          // bytes of a ZRLE pixel, and where in the pixel's little-endian bytes they start
    uint8_t *out;
    size_t n, cap;
    z_stream z;
} r;

static void rfb_need(size_t more)
{
    if (r.n + more <= r.cap)
        return;
    r.cap = (r.n + more) * 2;
    if ((r.out = realloc(r.out, r.cap)) == NULL)
        _exit(1);
}

static void put(const void *p, size_t n)
{
    rfb_need(n);
    memcpy(r.out + r.n, p, n);
    r.n += n;
}
static void put8(unsigned v) { uint8_t b = (uint8_t)v; put(&b, 1); }
static void put16(unsigned v) { uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v }; put(b, 2); }
static void put32(uint32_t v) { put16(v >> 16), put16(v & 0xffff); }

static void flush(void)
{
    for (size_t at = 0; at < r.n;)
    {
        ssize_t k = write(r.s, r.out + at, r.n - at);
        if (k <= 0)
            _exit(0);
        at += (size_t)k;
    }
    r.n = 0;
}

static void get(void *p, size_t n)
{
    for (size_t at = 0; at < n;)
    {
        ssize_t k = read(r.s, (char *)p + at, n - at);
        if (k <= 0)
            _exit(0);
        at += (size_t)k;
    }
}
static unsigned be16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)be16(p) << 16 | be16(p + 2); }

static void to_wm(uint32_t type, int a, int b)
{
    struct remote_msg m = { type, a, b, 0, 0 };
    if (write(r.ctl, &m, sizeof(m)) < 0 && errno != EPIPE) // the greeter's wm ends just before the session's comes
        _exit(0);
}

// ---- pixels ----

static bool format_set(const uint8_t *p) // 16 bytes
{
    struct rfb_format f = { p[0], p[1], p[2], p[3], (uint16_t)be16(p + 4), (uint16_t)be16(p + 6), (uint16_t)be16(p + 8), p[10], p[11], p[12] };
    if ((f.bpp != 8 && f.bpp != 16 && f.bpp != 32) || !f.truecolour || f.rshift >= f.bpp || f.gshift >= f.bpp || f.bshift >= f.bpp)
        return false; // no colour maps
    r.f = f;
    uint32_t bits = (uint32_t)f.rmax << f.rshift | (uint32_t)f.gmax << f.gshift | (uint32_t)f.bmax << f.bshift;
    r.cpixel = f.bpp / 8;
    r.cpixel_at = 0;
    if (f.bpp == 32 && f.depth <= 24 && (bits & 0xff000000) == 0)
        r.cpixel = 3;
    else if (f.bpp == 32 && f.depth <= 24 && (bits & 0xff) == 0)
        r.cpixel = 3, r.cpixel_at = 1;
    return true;
}

static void put_pixel(uint8_t **at, uint32_t c, bool compact)
{
    const struct rfb_format *f = &r.f;
    uint32_t v = ((c >> 16 & 255) * f->rmax / 255) << f->rshift | ((c >> 8 & 255) * f->gmax / 255) << f->gshift
               | ((c & 255) * f->bmax / 255) << f->bshift;
    int n = compact ? r.cpixel : f->bpp / 8, from = compact ? r.cpixel_at : 0;
    for (int i = 0; i < n; i++)
        *(*at)++ = (uint8_t)(v >> 8 * (from + (f->big ? n - 1 - i : i)));
}

static const uint32_t *row_at(int x, int y) { return r.now + (size_t)y * REMOTE_MAX_W + x; }

// ---- encodings ----

static void encode_raw(int x, int y, int w, int h)
{
    rfb_need((size_t)w * h * 4);
    uint8_t *at = r.out + r.n;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            put_pixel(&at, row_at(x, y + j)[i], false);
    r.n = (size_t)(at - r.out);
}

// one ZRLE tile into at: a single colour, a palette of up to 16, runs, or the pixels, whichever is smallest
static uint8_t *zrle_tile(uint8_t *at, int x, int y, int w, int h)
{
    uint32_t pal[16];
    int npal = 0, runs = 0, run_bytes = 0, len = 0;
    uint32_t last = 0;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
        {
            uint32_t c = row_at(x, y + j)[i];
            if (len > 0 && c == last)
            {
                len++;
                continue;
            }
            if (len > 0)
                run_bytes += (len - 1) / 255 + 1;
            last = c, len = 1, runs++;
            int k = 0;
            while (k < npal && pal[k] != c)
                k++;
            if (k == npal && npal <= 16)
            {
                if (npal < 16)
                    pal[npal] = c;
                npal++;
            }
        }
    run_bytes += (len - 1) / 255 + 1 + runs * r.cpixel;
    if (npal == 1)
    {
        *at++ = 1;
        put_pixel(&at, pal[0], true);
        return at;
    }
    int bits = npal == 2 ? 1 : npal <= 4 ? 2 : 4;
    int packed = npal <= 16 ? npal * r.cpixel + (w * bits + 7) / 8 * h : 1 << 30, raw = w * h * r.cpixel;
    if (packed <= run_bytes && packed <= raw)
    {
        *at++ = (uint8_t)npal;
        for (int k = 0; k < npal; k++)
            put_pixel(&at, pal[k], true);
        for (int j = 0; j < h; j++)
        {
            int have = 0, byte = 0;
            for (int i = 0; i < w; i++)
            {
                int k = 0;
                while (pal[k] != row_at(x, y + j)[i])
                    k++;
                byte = byte << bits | k;
                if ((have += bits) == 8)
                    *at++ = (uint8_t)byte, have = byte = 0;
            }
            if (have)
                *at++ = (uint8_t)(byte << (8 - have));
        }
    }
    else if (run_bytes < raw)
    {
        *at++ = 128;
        len = 0;
        for (int i = 0; i <= w * h; i++)
        {
            uint32_t c = i < w * h ? row_at(x, y + i / w)[i % w] : 0;
            if (len > 0 && i < w * h && c == last)
            {
                len++;
                continue;
            }
            if (len > 0)
            {
                put_pixel(&at, last, true);
                for (len--; len >= 255; len -= 255)
                    *at++ = 255;
                *at++ = (uint8_t)len;
            }
            last = c, len = 1;
        }
    }
    else
    {
        *at++ = 0;
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++)
                put_pixel(&at, row_at(x, y + j)[i], true);
    }
    return at;
}

static void encode_zrle(int x, int y, int w, int h)
{
    size_t length_at = r.n;
    put32(0);
    static uint8_t tile[1 + TILE * TILE * 5];
    for (int ty = 0; ty < h; ty += TILE)
        for (int tx = 0; tx < w; tx += TILE)
        {
            int tw = w - tx < TILE ? w - tx : TILE, th = h - ty < TILE ? h - ty : TILE;
            bool last = ty + TILE >= h && tx + TILE >= w;
            r.z.next_in = tile;
            r.z.avail_in = (unsigned)(zrle_tile(tile, x + tx, y + ty, tw, th) - tile);
            do
            {
                rfb_need(16384);
                r.z.next_out = r.out + r.n;
                r.z.avail_out = (unsigned)(r.cap - r.n);
                unsigned room = r.z.avail_out;
                deflate(&r.z, last ? Z_SYNC_FLUSH : Z_NO_FLUSH);
                r.n += room - r.z.avail_out;
            } while (r.z.avail_in > 0 || r.z.avail_out == 0);
        }
    uint32_t len = (uint32_t)(r.n - length_at - 4);
    for (int i = 0; i < 4; i++)
        r.out[length_at + i] = (uint8_t)(len >> (24 - 8 * i));
}

static jmp_buf jpeg_failed;
static void on_jpeg_error(j_common_ptr c) { (void)c; longjmp(jpeg_failed, 1); }

// Tight's JPEG rectangle: 0x90, the length in 7-bit pieces, a JPEG file. false: nothing was put
static bool encode_jpeg(int x, int y, int w, int h)
{
    static const int qualities[] = { 15, 29, 41, 42, 62, 77, 79, 86, 92, 96 }; // as TigerVNC and TurboVNC map them
    static uint8_t line[REMOTE_MAX_W * 3];
    struct jpeg_compress_struct c;
    struct jpeg_error_mgr err;
    unsigned char *data = NULL;
    unsigned long len = 0;
    c.err = jpeg_std_error(&err);
    err.error_exit = on_jpeg_error;
    jpeg_create_compress(&c);
    if (setjmp(jpeg_failed))
    {
        jpeg_destroy_compress(&c);
        free(data);
        return false;
    }
    jpeg_mem_dest(&c, &data, &len);
    c.image_width = (unsigned)w, c.image_height = (unsigned)h, c.input_components = 3, c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, qualities[r.quality], TRUE);
    jpeg_start_compress(&c, TRUE);
    for (int j = 0; j < h; j++)
    {
        const uint32_t *from = row_at(x, y + j);
        for (int i = 0; i < w; i++)
            line[3 * i] = (uint8_t)(from[i] >> 16), line[3 * i + 1] = (uint8_t)(from[i] >> 8), line[3 * i + 2] = (uint8_t)from[i];
        JSAMPROW rows[1] = { line };
        jpeg_write_scanlines(&c, rows, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    put8(0x90);
    if (len < 128)
        put8((unsigned)len);
    else if (len < 16384)
        put8((unsigned)(len & 127) | 128), put8((unsigned)(len >> 7));
    else
        put8((unsigned)(len & 127) | 128), put8((unsigned)(len >> 7 & 127) | 128), put8((unsigned)(len >> 14));
    put(data, len);
    free(data);
    return true;
}

// many colours: a picture rather than drawn windows and text
static bool is_photo(int x, int y, int w, int h)
{
    uint8_t seen[512] = { 0 };
    int n = 0;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
        {
            uint32_t k = (row_at(x, y + j)[i] * 2654435761u) >> 20;
            n += !(seen[k / 8] >> (k % 8) & 1);
            seen[k / 8] |= (uint8_t)(1 << (k % 8));
        }
    return n > 400;
}

// ---- updates ----

static void mark(int x0, int y0, int x1, int y1, bool forget)
{
    x0 = x0 < 0 ? 0 : x0, y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > r.w ? r.w : x1, y1 = y1 > r.h ? r.h : y1;
    for (int ty = y0 / TILE; ty * TILE < y1; ty++)
        for (int tx = x0 / TILE; tx * TILE < x1; tx++)
        {
            r.dirty[ty][tx] = true;
            if (forget)
                r.known[ty][tx] = false;
        }
}

static void rect_head(int x, int y, int w, int h, int encoding)
{
    put16((unsigned)x), put16((unsigned)y), put16((unsigned)w), put16((unsigned)h), put32((uint32_t)encoding);
}

// tiles [tx0, tx1) of a row; at most 64 rows high and so never more than a JPEG or Tight rectangle may be
static int send_run(int ty, int tx0, int tx1, bool photo)
{
    int x = tx0 * TILE, y = ty * TILE, w = (tx1 * TILE > r.w ? r.w : tx1 * TILE) - x, h = (y + TILE > r.h ? r.h : y + TILE) - y;
    size_t start = r.n;
    if (photo)
    {
        rect_head(x, y, w, h, ENC_TIGHT);
        if (encode_jpeg(x, y, w, h))
            return 1;
        r.n = start;
    }
    rect_head(x, y, w, h, r.zrle ? ENC_ZRLE : ENC_RAW);
    if (r.zrle)
        encode_zrle(x, y, w, h);
    else
        encode_raw(x, y, w, h);
    return 1;
}

static void read_picture_row(int ty) // the rows of tiles ty, from wm's file
{
    int y0 = ty * TILE, y1 = y0 + TILE > r.h ? r.h : y0 + TILE;
    for (int y = y0; y < y1; y++)
    {
        lseek(r.show, (off_t)y * r.w * 4, SEEK_SET);
        read(r.show, r.now + (size_t)y * REMOTE_MAX_W, (size_t)r.w * 4);
    }
}

static void update(void)
{
    if (!r.asked || !r.ready)
        return;
    r.n = 0;
    put8(0), put8(0), put16(0);
    int rects = 0;
    if (r.tell_size)
    {
        if (r.ext_size)
        {
            rect_head(r.size_reason, 0, r.w, r.h, ENC_EXTSIZE);
            put8(1), put8(0), put16(0);                                                        // one screen
            put32(1), put16(0), put16(0), put16((unsigned)r.w), put16((unsigned)r.h), put32(0); // as big as the picture
        }
        else
            rect_head(0, 0, r.w, r.h, ENC_SIZE);
        rects++;
        r.tell_size = false;
        r.size_reason = 0;
    }
    for (int ty = 0; ty * TILE < r.h; ty++)
    {
        int columns = (r.w + TILE - 1) / TILE, from = -1;
        bool any = false, photo = false;
        for (int tx = 0; tx < columns; tx++)
            any |= r.dirty[ty][tx];
        if (!any)
            continue;
        read_picture_row(ty);
        for (int tx = 0; tx <= columns; tx++)
        {
            bool send = false, ph = false;
            if (tx < columns && r.dirty[ty][tx])
            {
                int x = tx * TILE, y = ty * TILE, w = x + TILE > r.w ? r.w - x : TILE, h = y + TILE > r.h ? r.h - y : TILE;
                for (int j = 0; j < h; j++)
                {
                    size_t at = (size_t)(y + j) * REMOTE_MAX_W + x;
                    if (!r.known[ty][tx] || memcmp(r.now + at, r.sent + at, (size_t)w * 4) != 0)
                    {
                        send = true;
                        memcpy(r.sent + at, r.now + at, (size_t)w * 4);
                    }
                }
                r.dirty[ty][tx] = false;
                r.known[ty][tx] = true;
                ph = send && r.tight && r.quality >= 0 && r.f.bpp >= 16 && is_photo(x, y, w, h);
            }
            if (from >= 0 && (!send || ph != photo))
            {
                rects += send_run(ty, from, tx, photo);
                from = -1;
            }
            if (send && from < 0)
                from = tx, photo = ph;
        }
    }
    if (rects == 0)
    {
        r.n = 0;
        return; // it goes on waiting
    }
    r.out[2] = (uint8_t)(rects >> 8), r.out[3] = (uint8_t)rects;
    r.asked = false;
    flush();
}

// ---- messages ----

static void on_pointer(uint8_t mask, int x, int y)
{
    struct { struct remote_msg m; struct sys_input_event e[8]; } p = { .m = { .type = REMOTE_EVENTS } };
    int n = 0;
    p.e[n++] = (struct sys_input_event){ .type = SYS_EV_ABS, .code = SYS_ABS_X, .value = x };
    p.e[n++] = (struct sys_input_event){ .type = SYS_EV_ABS, .code = SYS_ABS_Y, .value = y };
    static const uint16_t codes[] = { SYS_BTN_LEFT, SYS_BTN_LEFT + 2, SYS_BTN_LEFT + 1 }; // RFB: left, middle, right
    for (int i = 0; i < 3; i++)
        if ((mask ^ r.mask) >> i & 1)
            p.e[n++] = (struct sys_input_event){ .type = SYS_EV_KEY, .code = codes[i], .value = mask >> i & 1 };
    for (int i = 3; i < 5; i++) // the wheel: a press for each notch
        if (mask >> i & 1 && !(r.mask >> i & 1))
            p.e[n++] = (struct sys_input_event){ .type = SYS_EV_REL, .code = SYS_REL_WHEEL, .value = i == 3 ? 1 : -1 };
    p.e[n++] = (struct sys_input_event){ .type = SYS_EV_SYN };
    r.mask = mask;
    if (write(r.ctl, &p, sizeof(p.m) + n * sizeof(p.e[0])) < 0 && errno != EPIPE)
        _exit(0);
}

static void on_cut_text(uint32_t len)
{
    static struct { struct remote_msg m; char text[REMOTE_TEXT]; } p;
    if (len > 1 << 20)
        _exit(0);
    p.m = (struct remote_msg){ .type = REMOTE_CLIP };
    size_t n = 0;
    for (uint8_t b[512]; len > 0;)
    {
        size_t k = len < sizeof(b) ? len : sizeof(b);
        get(b, k);
        len -= (uint32_t)k;
        for (size_t i = 0; i < k && n + 2 <= sizeof(p.text); i++)
            if (b[i] < 0x80)
                p.text[n++] = (char)b[i];
            else
                p.text[n++] = (char)(0xc0 | b[i] >> 6), p.text[n++] = (char)(0x80 | (b[i] & 63));
    }
    write(r.ctl, &p, sizeof(p.m) + n);
}

static void clip_out(const uint8_t *s, size_t len)
{
    static uint8_t text[REMOTE_TEXT];
    size_t n = 0;
    for (size_t i = 0; i < len; n++)
        if (s[i] < 0x80)
            text[n] = s[i++];
        else
        {
            text[n] = (s[i] & 0xfc) == 0xc0 && i + 1 < len ? (uint8_t)(s[i] << 6 | (s[i + 1] & 63)) : '?';
            for (i++; i < len && (s[i] & 0xc0) == 0x80;)
                i++;
        }
    r.n = 0;
    put8(3), put8(0), put16(0), put32((uint32_t)n), put(text, n);
    flush();
}

static void on_client(void)
{
    uint8_t type, b[24];
    get(&type, 1);
    switch (type)
    {
    case 0: // SetPixelFormat
        get(b, 19);
        if (!format_set(b + 3))
            _exit(0);
        mark(0, 0, r.w, r.h, true);
        break;
    case 2: // SetEncodings
        get(b, 3);
        r.zrle = r.tight = r.ext_size = r.can_size = false;
        r.quality = -1;
        for (unsigned n = be16(b + 1); n > 0; n--)
        {
            uint8_t e[4];
            get(e, 4);
            int32_t v = (int32_t)be32(e);
            r.zrle |= v == ENC_ZRLE;
            r.tight |= v == ENC_TIGHT;
            r.ext_size |= v == ENC_EXTSIZE;
            r.can_size |= v == ENC_SIZE || v == ENC_EXTSIZE;
            if (v >= ENC_QUALITY0 && v <= ENC_QUALITY9)
                r.quality = v - ENC_QUALITY0;
        }
        r.tell_size = r.ext_size; // so it knows it may ask for another size
        break;
    case 3: // FramebufferUpdateRequest
        get(b, 9);
        if (!b[0])
            mark((int)be16(b + 1), (int)be16(b + 3), (int)(be16(b + 1) + be16(b + 5)), (int)(be16(b + 3) + be16(b + 7)), true);
        r.asked = true;
        break;
    case 4: // KeyEvent
        get(b, 7);
        to_wm(REMOTE_KEYSYM, (int)be32(b + 3), b[0] != 0);
        break;
    case 5: // PointerEvent
        get(b, 5);
        on_pointer(b[0], (int)be16(b + 1), (int)be16(b + 3));
        break;
    case 6: // ClientCutText
        get(b, 7);
        on_cut_text(be32(b + 3));
        break;
    case 251: // SetDesktopSize
    {
        get(b, 7);
        int w = (int)be16(b + 1), h = (int)be16(b + 3);
        for (int n = b[5]; n > 0; n--)
        {
            uint8_t screen[16];
            get(screen, 16);
        }
        r.size_reason = 1;
        to_wm(REMOTE_SIZE, w, h);
        break;
    }
    default:
        _exit(0); // unknown, so its length is too
    }
}

static void on_wm(void)
{
    static _Alignas(8) uint8_t packet[65536];
    ssize_t n = recv(r.ctl, packet, sizeof(packet), MSG_DONTWAIT);
    if (n <= 0)
    {
        if (n == 0 || errno != EAGAIN)
            close(r.ctl), r.ctl = -1; // its wm ended: the next picture comes over the channel, or vncd ends this process
        return;
    }
    struct remote_msg *m = (struct remote_msg *)packet;
    if (n < (ssize_t)sizeof(*m))
        return;
    if (m->type == REMOTE_DAMAGE)
        mark(m->a, m->b, m->c, m->d, false);
    else if (m->type == REMOTE_CLIP && r.ready)
        clip_out(packet + sizeof(*m), (size_t)n - sizeof(*m));
    else if (m->type == REMOTE_SIZED && m->a >= REMOTE_MIN_W && m->a <= REMOTE_MAX_W && m->b >= REMOTE_MIN_H && m->b <= REMOTE_MAX_H)
    {
        bool changed = m->a != r.w || m->b != r.h;
        r.w = m->a, r.h = m->b;
        if (changed && !r.can_size)
            _exit(0); // a client that cannot follow
        if (changed || r.size_reason)
            r.tell_size = true;
        if (changed)
            memset(r.known, 0, sizeof(r.known));
        mark(0, 0, r.w, r.h, false);
    }
}

// vncd sent another picture and its wm: the session's, after the login
static void on_chan(void)
{
    char byte;
    int fds[3];
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(fds))]; } u;
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
    if (recvmsg(r.chan, &m, 0) <= 0)
        _exit(0);
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    if (h == NULL || h->cmsg_type != SCM_RIGHTS || h->cmsg_len != CMSG_LEN(sizeof(fds)))
        _exit(0);
    memcpy(fds, CMSG_DATA(h), sizeof(fds));
    close(r.show);
    if (r.ctl >= 0)
        close(r.ctl);
    if (r.sound >= 0)
        close(r.sound);
    r.show = fds[0];
    r.ctl = fds[1];
    r.sound = fds[2]; // VNC has no sound: only rdp.h listens
    static char old[65536];
    while (recv(r.ctl, old, sizeof(old), MSG_DONTWAIT) > 0) // damage from while nobody looked
        ;
    to_wm(REMOTE_ATTACH, 0, 0);
    to_wm(REMOTE_SIZE, r.w, r.h); // the client's window stays as it is
}

static void rfb_confine(void)
{
    struct sys_filter f = { .action = SYS_FILTER_KILL };
    static const int calls[] = { SYS_READ, SYS_WRITE, SYS_SEEK, SYS_CLOSE, SYS_POLL, SYS_MMAP, SYS_MUNMAP, SYS_MPROTECT, SYS_BRK,
                                 SYS_SENDMSG, SYS_RECVMSG, SYS_SENDTO, SYS_RECVFROM, SYS_EXIT, SYS_FUTEX,
                                 SYS_GETRANDOM, SYS_CLOCK_GET }; // TLS (rdp.h)
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++)
        f.allow[calls[i] / 64] |= 1ull << (calls[i] % 64);
    if (RAW0(SYS_NO_NEW_PRIVS) < 0 || RAW1(SYS_FILTER, &f) < 0)
        _exit(1);
}

static void rfb_serve(int s, int chan, int show, int ctl, int w, int h)
{
    r.s = s, r.chan = chan, r.show = show, r.ctl = ctl, r.w = w, r.h = h, r.quality = r.sound = -1;
    r.now = malloc(REMOTE_BYTES);
    r.sent = malloc(REMOTE_BYTES);
    if (r.now == NULL || r.sent == NULL || deflateInit(&r.z, 6) != Z_OK)
        _exit(1);
    rfb_confine();

    char version[13] = "";
    put("RFB 003.008\n", 12), flush();
    get(version, 12);
    if (strncmp(version, "RFB 003.", 8) != 0)
        return;
    int minor = atoi(version + 8);
    if (minor >= 7)
    {
        put8(1), put8(1), flush(); // one security type: None; the login screen asks for the password
        uint8_t chosen;
        get(&chosen, 1);
        if (chosen != 1)
            return;
        if (minor >= 8)
            put32(0);
    }
    else
        put32(1);
    flush();
    uint8_t shared;
    get(&shared, 1);
    static const uint8_t format[16] = { 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0 };
    format_set(format);
    put16((unsigned)w), put16((unsigned)h), put(format, 16), put32(6), put("VEL OS", 6), flush();
    r.ready = true;
    mark(0, 0, w, h, true);

    for (;;)
    {
        struct pollfd p[3] = { { .fd = s, .events = POLLIN }, { .fd = chan, .events = POLLIN }, { .fd = r.ctl, .events = POLLIN } };
        if (poll(p, 3, -1) < 0 && errno != EINTR)
            return;
        if (p[1].revents)
            on_chan();
        else if (p[2].fd >= 0 && p[2].revents)
            on_wm();
        if (p[0].revents)
            on_client();
        struct pollfd more = { .fd = r.ctl, .events = POLLIN }; // a burst of damage goes out as one update
        if (poll(&more, 1, 0) == 0 || more.revents == 0 || r.ctl < 0)
            update();
    }
}
