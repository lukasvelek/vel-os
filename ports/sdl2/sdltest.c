// make test's check of the SDL port, run under wm: opens an 80x60 window, fills it through SDL's
// renderer and looks for exactly those pixels on the screen; then plays a second of sound through
// SDL's audio (22050 Hz mono, so SDL converts it for /dev/dsp) and checks the callback was asked
// for about that much, on SDL's audio thread (M26b). Prints "sdltest: ok" or what failed.
#include <SDL.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdbool.h>
#include <string.h>

#define W 80
#define H 60
#define COLOUR 0x654321
#define RATE 22050

static long frames; // the callback's, so far
static SDL_threadID callback_thread;

static void tone(void *udata, Uint8 *stream, int len)
{
    callback_thread = SDL_ThreadID();
    Sint16 *s = (Sint16 *)stream;
    for (int i = 0; i < len / 2; i++, frames++)
        s[i] = frames / 25 % 2 ? 5000 : -5000; // 441 Hz
}

// plays for a second without pumping events: 0 if the audio thread ran the callback at about the card's pace
static int play(void)
{
    SDL_AudioSpec want = { .freq = RATE, .format = AUDIO_S16SYS, .channels = 1, .samples = 512, .callback = tone }, got;
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &want, &got, 0);
    if (dev == 0) {
        printf("sdltest: SDL_OpenAudioDevice: %s\n", SDL_GetError());
        return 1;
    }
    SDL_PauseAudioDevice(dev, 0);
    SDL_Delay(1000);
    SDL_CloseAudioDevice(dev);
    if (callback_thread == 0 || callback_thread == SDL_ThreadID()) {
        printf("sdltest: the audio callback didn't run on a thread of its own\n");
        return 1;
    }
    // a second, plus up to the card's ring and SDL's buffers queued ahead
    if (frames < RATE * 6 / 10 || frames > RATE * 16 / 10) {
        printf("sdltest: the audio callback made %ld frames in a second, expected about %d\n", frames, RATE);
        return 1;
    }
    return 0;
}

/* sdltest --ime, run by wm with /bin/ime (M39b): Ctrl+Space, pinyin n i h a o and Space, written to /dev/input, reach
   this window as SDL_TEXTEDITING "nihao" and SDL_TEXTINPUT "\u4f60\u597d" */
static void ime_key(int fd, int code, int value)
{
    struct { uint64_t sec, usec; uint16_t type, code; int32_t value; } e[2] = { { 0, 0, 1, code, value }, { 0 } };
    write(fd, e, sizeof(e));
}

static int ime_test(void)
{
    SDL_Window *win = SDL_CreateWindow("sdltest-ime", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 64, 32, 0);
    SDL_Renderer *r = win ? SDL_CreateRenderer(win, -1, 0) : NULL;
    int input = open("/dev/input", O_WRONLY);
    if (r == NULL || input < 0)
        return printf("sdltest-ime: no window or input\n"), 1;
    SDL_RenderClear(r);
    SDL_RenderPresent(r);
    SDL_StartTextInput();
    SDL_Delay(1500); /* the input method starts */
    static const int keys[] = { 49, 23, 35, 30, 24, 57 }; /* n i h a o Space */
    ime_key(input, 29, 1), ime_key(input, 57, 1), ime_key(input, 57, 0), ime_key(input, 29, 0);
    for (int i = 0; i < 6; i++)
        ime_key(input, keys[i], 1), ime_key(input, keys[i], 0);
    char typed[64] = "", editing[32] = "";
    for (Uint32 end = SDL_GetTicks() + 3000; SDL_GetTicks() < end && strlen(typed) < 6;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_TEXTINPUT && strlen(typed) + strlen(e.text.text) < sizeof(typed))
                strcat(typed, e.text.text);
            if (e.type == SDL_TEXTEDITING && e.edit.text[0])
                snprintf(editing, sizeof(editing), "%s", e.edit.text);
        }
        SDL_Delay(20);
    }
    bool ok = strcmp(typed, "\u4f60\u597d") == 0 && strcmp(editing, "nihao") == 0;
    printf(ok ? "sdltest-ime: ok\n" : "sdltest-ime: typed '%s' editing '%s'\n", typed, editing);
    return !ok;
}

int main(int argc, char **argv)
{
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) < 0) {
        printf("sdltest: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    if (argc == 2 && strcmp(argv[1], "--ime") == 0)
        return ime_test();
    SDL_Window *win = SDL_CreateWindow("sdltest", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, W, H, 0);
    SDL_Renderer *r = win ? SDL_CreateRenderer(win, -1, 0) : NULL;
    if (r == NULL) {
        printf("sdltest: no window or renderer: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetRenderDrawColor(r, 0x65, 0x43, 0x21, 255);
    SDL_RenderClear(r);
    SDL_RenderPresent(r);
    SDL_Delay(500); // wm draws it

    struct { uint32_t width, height, pitch, bpp; } fb;
    int info = open("/dev/fbinfo", O_RDONLY), screen = open("/dev/fb0", O_RDONLY);
    uint32_t *row = malloc(16384);
    long found = 0;
    if (info < 0 || screen < 0 || read(info, &fb, sizeof(fb)) != sizeof(fb) || fb.width > 4096) {
        printf("sdltest: cannot read the screen\n");
        return 1;
    }
    for (uint32_t y = 0; y < fb.height; y++) {
        lseek(screen, (off_t)y * fb.pitch, SEEK_SET);
        if (read(screen, row, fb.width * 4) != (long)fb.width * 4)
            break;
        for (uint32_t x = 0; x < fb.width; x++)
            found += (row[x] & 0xFFFFFF) == COLOUR;
    }
    if (found < W * H - 40) { // wm rounds the window's lower corners
        printf("sdltest: %ld pixels of the window's colour on the screen, expected %d\n", found, W * H);
        return 1;
    }
    int failed = play();
    SDL_Quit();
    if (!failed)
        printf("sdltest: ok\n");
    return failed;
}
