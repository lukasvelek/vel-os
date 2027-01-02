// A user's picture, in a circle (Settings, the login and the lock screen). `picture` in the user's settings is its path.
#pragma once
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <velos/settings.h>
#include <velos/vui.h>
#include "vui/picture.h"
#include "vui/round.h"

static int face_px(int size) { return size * vui_scale() / 100 & ~1; } // so many on the screen

// the middle of an image file, px x px (an even number, at most 256) of 0xAARRGGBB, for vui_blit_alpha; or NULL
static uint32_t *face_read(const char *file, int px)
{
    int w, h, r = px / 2;
    struct stat st;
    if (stat(file, &st) < 0 || !S_ISREG(st.st_mode)) // a pipe would keep us waiting
        return NULL;
    uint32_t *img = picture_read(file, 2 * px, &w, &h), *out = img ? picture_part(img, w, h, px, px, 0, 0, px, px) : NULL;
    const unsigned char *m = corner_mask(r);
    for (int y = 0; out && y < px; y++)
        for (int x = 0; x < px; x++)
            out[y * px + x] |= (uint32_t)m[(y < r ? y : px - 1 - y) * r + (x < r ? x : px - 1 - x)] << 24;
    free(img);
    return out;
}

// The picture user pw has chosen, for a program of root's. It is read as that user: else they could have a picture shown
// here that they may not look at.
__attribute__((unused)) static uint32_t *face_of(const struct passwd *pw, int px)
{
    int fds[2];
    size_t len = 0, bytes = (size_t)px * px * 4;
    if (pw == NULL || pw->pw_uid == 0 || pipe2(fds, O_CLOEXEC) < 0)
        return NULL;
    pid_t pid = fork();
    if (pid == 0)
    {
        char file[PATH_MAX];
        alarm(5); // whatever the file is on, the login goes on
        if (setgroups(0, NULL) < 0 || setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0 || setenv("HOME", pw->pw_dir, 1) < 0
            || !vel_setting("picture", file, sizeof(file), ""))
            _exit(1);
        uint32_t *out = face_read(file, px);
        while (out && len < bytes)
        {
            ssize_t n = write(fds[1], (char *)out + len, bytes - len);
            if (n <= 0)
                break;
            len += (size_t)n;
        }
        _exit(0);
    }
    close(fds[1]);
    uint32_t *face = pid > 0 ? malloc(bytes) : NULL;
    for (ssize_t n; face && len < bytes && (n = read(fds[0], (char *)face + len, bytes - len)) > 0;)
        len += (size_t)n;
    close(fds[0]);
    if (pid > 0)
        waitpid(pid, NULL, 0);
    if (len == bytes)
        return face;
    free(face);
    return NULL;
}
