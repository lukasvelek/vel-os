// SDL's video driver for VEL OS: one window per program, through the window server (<velos/wm.h>).
// The window surface is the window's shared buffer itself; SDL_UpdateWindowSurface presents it.
// It takes the place of SDL's dummy driver (SDL_VIDEO_DRIVER_DUMMY), whose files aren't built,
// so the bootstrap list in SDL_video.c finds it without changes to SDL.
#include "../../SDL_internal.h"
#include "SDL_hints.h"
#include "SDL_video.h"
#include "../SDL_sysvideo.h"
#include "../../events/SDL_events_c.h"
#include "../../events/scancodes_linux.h"
#include "../SDL_egl_c.h"
#include <velos/egl_window.h>
#include <velos/wm.h>

static uint32_t *buffer;    // the window's pixels, mapped once
static size_t buffer_size;
static SDL_Window *the_window;
static int pointer_buttons;

static int VELOS_VideoInit(_THIS)
{
    struct { uint32_t width, height, pitch, bpp; } fb = { 640, 480, 0, 32 };
    int fd = open("/dev/fbinfo", O_RDONLY);
    if (fd >= 0) {
        read(fd, &fb, sizeof(fb));
        close(fd);
    }
    buffer = wm_pixels(&buffer_size);
    if (!buffer) {
        return SDL_SetError("VEL OS: not started by the window server (wm)");
    }

    // the only renderer there is; by name, so programs that ask for SDL_RENDERER_ACCELERATED get it too
    SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "software", SDL_HINT_DEFAULT);

    SDL_DisplayMode mode;
    SDL_zero(mode);
    mode.format = SDL_PIXELFORMAT_RGB888;
    mode.w = fb.width;
    mode.h = fb.height;
    mode.refresh_rate = 60;
    if (SDL_AddBasicVideoDisplay(&mode) < 0) {
        return -1;
    }
    SDL_AddDisplayMode(&_this->displays[0], &mode);
    return 0;
}

static void VELOS_VideoQuit(_THIS)
{
}

static int VELOS_CreateWindowFramebuffer(_THIS, SDL_Window *window, Uint32 *format, void **pixels, int *pitch)
{
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (the_window && the_window != window) {
        return SDL_SetError("VEL OS: one window per program");
    }
    if ((size_t)w * h * 4 > buffer_size) {
        return SDL_SetError("VEL OS: a %dx%d window is bigger than the screen", w, h);
    }
    the_window = window;
    *format = SDL_PIXELFORMAT_RGB888; // 0x00RRGGBB, as wm wants
    *pixels = buffer;
    *pitch = w * 4;
    SDL_SetKeyboardFocus(window);
    SDL_SetMouseFocus(window);
    return 0;
}

static int VELOS_UpdateWindowFramebuffer(_THIS, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    return wm_present(w, h) < 0 ? SDL_SetError("VEL OS: the window server is gone") : 0;
}

static void VELOS_SetWindowTitle(_THIS, SDL_Window *window)
{
    wm_set_title(window->title ? window->title : "");
}

static void VELOS_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    if (window == the_window) {
        the_window = NULL;
    }
}

// OpenGL (M40a): SDL's own EGL code on the mesa port's libEGL, whose pictures come through native.swap
static struct velos_egl_window native;
static EGLSurface surface = EGL_NO_SURFACE;

static void VELOS_GL_Swap(struct velos_egl_window *n, const void *data, int stride, int x, int y, int w, int h)
{
    for (int row = 0; row < h; row++) {
        const uint32_t *from = (const uint32_t *)((const char *)data + (size_t)row * stride);
        uint32_t *to = buffer + (size_t)(y + row) * n->width + x;
        for (int i = 0; i < w; i++) {
            to[i] = from[i] & 0xFFFFFF;
        }
    }
    wm_present(n->width, n->height);
}

static int VELOS_GL_Size(SDL_Window *window)
{
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if ((size_t)w * h * 4 > buffer_size) {
        return SDL_SetError("VEL OS: a %dx%d window is bigger than the screen", w, h);
    }
    native.width = w;
    native.height = h;
    native.swap = VELOS_GL_Swap;
    return 0;
}

static int VELOS_GL_LoadLibrary(_THIS, const char *path)
{
    return SDL_EGL_LoadLibrary(_this, path, EGL_DEFAULT_DISPLAY, 0);
}

static SDL_GLContext VELOS_GL_CreateContext(_THIS, SDL_Window *window)
{
    if (the_window && the_window != window) {
        SDL_SetError("VEL OS: one window per program");
        return NULL;
    }
    if (surface == EGL_NO_SURFACE) {
        if (VELOS_GL_Size(window) < 0 ||
            (surface = SDL_EGL_CreateSurface(_this, (NativeWindowType)&native)) == EGL_NO_SURFACE) {
            return NULL;
        }
        the_window = window;
        SDL_SetKeyboardFocus(window);
        SDL_SetMouseFocus(window);
    }
    return SDL_EGL_CreateContext(_this, surface);
}

static int VELOS_GL_MakeCurrent(_THIS, SDL_Window *window, SDL_GLContext context)
{
    return SDL_EGL_MakeCurrent(_this, window && context ? surface : EGL_NO_SURFACE, context);
}

static int VELOS_GL_SwapWindow(_THIS, SDL_Window *window)
{
    return VELOS_GL_Size(window) < 0 ? -1 : SDL_EGL_SwapBuffers(_this, surface);
}

static void VELOS_DestroyWindow(_THIS, SDL_Window *window)
{
    if (window == the_window && surface != EGL_NO_SURFACE) {
        SDL_EGL_MakeCurrent(_this, EGL_NO_SURFACE, NULL);
        SDL_EGL_DestroySurface(_this, surface);
        surface = EGL_NO_SURFACE;
        the_window = NULL;
    }
}

static void VELOS_PumpEvents(_THIS)
{
    static const Uint8 sdl_buttons[] = { SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT, SDL_BUTTON_MIDDLE };
    struct wm_event e;
    while (wm_event(&e)) {
        switch (e.type) {
        case WM_KEY:
            if (e.a > 0 && e.a < (int)SDL_arraysize(linux_scancode_table)) {
                SDL_SendKeyboardKey(e.b ? SDL_PRESSED : SDL_RELEASED, linux_scancode_table[e.a]);
            }
            /* M39b: what the key types, or the input method commits (a = 0), is SDL_TEXTINPUT */
            if (e.b && e.c == 1 && (unsigned char)e.text[0] >= 0x20 && e.text[0] != 0x7f &&
                !(SDL_GetModState() & (KMOD_CTRL | KMOD_ALT)) && SDL_IsTextInputActive()) {
                SDL_SendKeyboardText(e.text);
            }
            break;
        case WM_PREEDIT: /* M39b: the input method's text being composed */
            if (SDL_IsTextInputActive()) {
                SDL_SendEditingText(e.text, (int)SDL_utf8strlen(e.text), 0);
            }
            break;
        case WM_POINTER:
            SDL_SendMouseMotion(the_window, 0, 0, e.a, e.b);
            for (int i = 0; i < 3; i++) {
                if ((e.c ^ pointer_buttons) & (1 << i)) {
                    SDL_SendMouseButton(the_window, 0, (e.c >> i) & 1 ? SDL_PRESSED : SDL_RELEASED, sdl_buttons[i]);
                }
            }
            pointer_buttons = e.c;
            break;
        case WM_CLOSE:
            if (the_window) {
                SDL_SendWindowEvent(the_window, SDL_WINDOWEVENT_CLOSE, 0, 0);
            }
            break;
        }
    }
}

static void VELOS_DeleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device);
}

static SDL_VideoDevice *VELOS_CreateDevice(void)
{
    SDL_VideoDevice *device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) {
        SDL_OutOfMemory();
        return NULL;
    }
    device->VideoInit = VELOS_VideoInit;
    device->VideoQuit = VELOS_VideoQuit;
    device->PumpEvents = VELOS_PumpEvents;
    device->CreateWindowFramebuffer = VELOS_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = VELOS_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = VELOS_DestroyWindowFramebuffer;
    device->SetWindowTitle = VELOS_SetWindowTitle;
    device->DestroyWindow = VELOS_DestroyWindow;
    device->GL_LoadLibrary = VELOS_GL_LoadLibrary;
    device->GL_GetProcAddress = SDL_EGL_GetProcAddress;
    device->GL_UnloadLibrary = SDL_EGL_UnloadLibrary;
    device->GL_CreateContext = VELOS_GL_CreateContext;
    device->GL_MakeCurrent = VELOS_GL_MakeCurrent;
    device->GL_SetSwapInterval = SDL_EGL_SetSwapInterval;
    device->GL_GetSwapInterval = SDL_EGL_GetSwapInterval;
    device->GL_SwapWindow = VELOS_GL_SwapWindow;
    device->GL_DeleteContext = SDL_EGL_DeleteContext;
    device->free = VELOS_DeleteDevice;
    return device;
}

VideoBootStrap DUMMY_bootstrap = { "velos", "VEL OS window server", VELOS_CreateDevice, NULL };
