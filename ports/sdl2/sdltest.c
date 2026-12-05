// make test's check of the SDL port, run under wm: opens an 80x60 window, fills it through SDL's
// renderer and looks for exactly those pixels on the screen. Prints "sdltest: ok" or what failed.
#include <SDL.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define W 80
#define H 60
#define COLOUR 0x654321

int main(int argc, char **argv)
{
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        printf("sdltest: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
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
    SDL_Quit();
    if (found != W * H) {
        printf("sdltest: %ld pixels of the window's colour on the screen, expected %d\n", found, W * H);
        return 1;
    }
    printf("sdltest: ok\n");
    return 0;
}
