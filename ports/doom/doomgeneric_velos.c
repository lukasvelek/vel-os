// doomgeneric's platform layer for VEL OS: draws on /dev/fb0, keys from /dev/kbd (scancode set 1)
#include "doomgeneric.h"
#include "doomkeys.h"
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static int fb = -1, kbd = -1;
static struct { uint32_t width, height, pitch, bpp; } info;
static uint32_t x0, y0; // the 640x400 picture, centred

void DG_Init(void)
{
    int fd = open("/dev/fbinfo", O_RDONLY);

    if (fd < 0 || read(fd, &info, sizeof(info)) != sizeof(info) || info.bpp != 32 || info.width < DOOMGENERIC_RESX || info.height < DOOMGENERIC_RESY)
    {
        fprintf(stderr, "doom: needs a 32-bit framebuffer of at least %dx%d\n", DOOMGENERIC_RESX, DOOMGENERIC_RESY);
        exit(1);
    }

    close(fd);

    x0 = (info.width - DOOMGENERIC_RESX) / 2;
    y0 = (info.height - DOOMGENERIC_RESY) / 2;
    
    fb = open("/dev/fb0", O_WRONLY);
    kbd = open("/dev/kbd", O_RDONLY);

    if (fb < 0 || kbd < 0)
    {
        fprintf(stderr, "doom: cannot open /dev/fb0 or /dev/kbd\n");
        exit(1);
    }
}

void DG_DrawFrame(void)
{
    for (uint32_t y = 0; y < DOOMGENERIC_RESY; y++)
    {
        lseek(fb, (off_t)(y0 + y) * info.pitch + x0 * 4, SEEK_SET);
        write(fb, DG_ScreenBuffer + y * DOOMGENERIC_RESX, DOOMGENERIC_RESX * 4);
    }
}

void DG_SleepMs(uint32_t ms) { usleep(ms * 1000); }

uint32_t DG_GetTicksMs(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void DG_SetWindowTitle(const char *title) { (void)title; }

// set 1 scancodes 0x00-0x35 without shift; 0 = handled in doom_key or unused
static const char chars[] = "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0" "asdfghjkl;'`" "\0\\" "zxcvbnm,./";

static unsigned char doom_key(uint8_t sc, int extended)
{
    if (extended)
        switch (sc)
        {
            case 0x48: return KEY_UPARROW;
            case 0x50: return KEY_DOWNARROW;
            case 0x4B: return KEY_LEFTARROW;
            case 0x4D: return KEY_RIGHTARROW;
            case 0x1D: return KEY_RCTRL;
            case 0x38: return KEY_RALT;
            default:   return 0;
        }
    switch (sc)
    {
        case 0x01: return KEY_ESCAPE;
        case 0x0E: return KEY_BACKSPACE;
        case 0x0F: return KEY_TAB;
        case 0x1C: return KEY_ENTER;
        case 0x1D: return KEY_RCTRL; // fire
        case 0x2A: case 0x36: return KEY_RSHIFT; // run
        case 0x38: return KEY_RALT; // strafe
        case 0x39: return ' '; // use
    }
    return sc < sizeof(chars) - 1 ? (unsigned char)chars[sc] : 0;
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    static int extended; // a 0xE0 can arrive without its key byte yet
    uint8_t b;
    while (read(kbd, &b, 1) == 1)
    {
        if (b == 0xE0)
        {
            extended = 1;
            continue;
        }
        unsigned char k = doom_key(b & 0x7F, extended);
        extended = 0;
        if (k != 0)
        {
            *pressed = !(b & 0x80);
            *key = k;
            return 1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    doomgeneric_Create(argc, argv);
    for (;;)
        doomgeneric_Tick();
}
