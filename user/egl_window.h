#pragma once
// M40a: the native window that Mesa's eglCreateWindowSurface takes (ports/mesa), as <velos/egl_window.h>. The program sets it up,
// and changes width and height when its window does; eglSwapBuffers calls swap with the part of the picture that changed: data is
// the pixel at (x, y), 0xAARRGGBB, each row stride bytes after the last, the top one first.
struct velos_egl_window {
    int width, height;
    void (*swap)(struct velos_egl_window *window, const void *data, int stride, int x, int y, int w, int h);
    void *user;
};
