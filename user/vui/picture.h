#pragma once
// An image file's pixels, for libvui and wm (M38a). A decoder is where a crafted picture would take over the program, so none
// of them has one: /bin/thumb decodes it in a sandbox and sends the pixels through a pipe.
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define PICTURE_MAX (64l << 20) // pixels: 256 MB of them; bigger pictures are refused

// file, at most size on a side (0: as it is): malloc'd 0xAARRGGBB rows, or NULL
static uint32_t *picture_read(const char *file, int size, int *w, int *h)
{
    int fds[2];
    if (size < 0 || size > 4096 || pipe2(fds, O_CLOEXEC) < 0)
        return NULL;
    pid_t pid = fork();
    if (pid == 0)
    {
        char text[16];
        snprintf(text, sizeof(text), "%d", size);
        dup2(fds[1], 1);
        execl("/bin/thumb", "thumb", file, text, "rgba", (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    // what comes back is not trusted either: a decoder gone wrong may send anything
    char head[32] = "";
    for (size_t at = 0; pid > 0 && at < sizeof(head) - 1 && read(fds[0], head + at, 1) == 1 && head[at] != '\n';)
        at++;
    uint32_t *px = NULL;
    size_t bytes = 0, len = 0;
    // not sscanf: its long doubles on the stack hit a bug of QEMU's (DEVELOPMENT.md, "Emulator bugs")
    char *end = head;
    *w = strncmp(head, "RGBA ", 5) == 0 ? (int)strtol(head + 5, &end, 10) : 0;
    *h = (int)strtol(end, NULL, 10);
    if (*w > 0 && *h > 0 && (long)*w * *h <= PICTURE_MAX && (size == 0 || (*w <= size && *h <= size)))
        px = malloc(bytes = (size_t)*w * *h * 4);
    for (ssize_t n; px && len < bytes && (n = read(fds[0], (char *)px + len, bytes - len)) > 0;)
        len += (size_t)n;
    close(fds[0]);
    int st = -1;
    bool ok = pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 && px && len == bytes;
    if (!ok)
    {
        free(px);
        return NULL;
    }
    for (size_t i = 0; i < bytes / 4; i++)
    {
        const unsigned char *p = (const unsigned char *)&px[i];
        px[i] = (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
    }
    return px;
}

// file scaled to cover sw x sh pixels, the middle kept: malloc'd 0x00RRGGBB rows, or NULL. shortcut: nearest neighbour
__attribute__((unused)) static uint32_t *picture_cover(const char *file, int sw, int sh) // thumb has no use for it
{
    int w, h;
    uint32_t *img = picture_read(file, 0, &w, &h), *out = img ? malloc((size_t)sw * sh * 4) : NULL;
    if (out)
    {
        long cw = (long)w * sh > (long)h * sw ? (long)h * sw / sh : w, ch = (long)w * sh > (long)h * sw ? h : (long)w * sh / sw; // the part used
        long ox = (w - cw) / 2, oy = (h - ch) / 2;
        for (long y = 0; y < sh; y++)
            for (long x = 0; x < sw; x++)
                out[y * sw + x] = img[(oy + y * ch / sh) * w + ox + x * cw / sw] & 0xFFFFFF;
    }
    free(img);
    return out;
}
