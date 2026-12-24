// make test-gpu's check of /dev/gpu itself (kernel/drivers/virtio_gpu3d.c): a texture goes to the host and comes back, and what a
// program may not do fails. Prints "gpu: ok".
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <velos/gpu.h>

static int bad;
static void check(int ok, const char *what)
{
    if (!ok) {
        printf("gpu: FAILED: %s (%s)\n", what, strerror(errno));
        bad = 1;
    }
}
static int fails(int fd, unsigned long request, void *arg, int error) { return ioctl(fd, request, arg) < 0 && errno == error; }

int main(void)
{
    int a = open("/dev/gpu", O_RDWR), b = open("/dev/gpu", O_RDWR);
    if (a < 0 || b < 0) {
        perror("/dev/gpu");
        return 1;
    }
    static char set[4096];
    struct gpu_caps caps = { (uintptr_t)set, sizeof(set), 0 };
    check(ioctl(a, GPU_CAPS, &caps) == 0 && caps.got > 300 && set[0] != 0, "the capabilities");

    enum { W = 64, H = 32, SIZE = W * H * 4 };
    struct gpu_create tex = { .target = 2 /* 2D */, .format = 1 /* B8G8R8A8 */, .bind = 8 /* sampler */, .width = W, .height = H, .depth = 1, .array_size = 1, .size = SIZE };
    check(ioctl(a, GPU_CREATE, &tex) == 0 && tex.handle != 0, "a texture");
    unsigned *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, tex.fd, 0);
    check(p != MAP_FAILED, "its memory");
    if (bad)
        return 1;
    close(tex.fd);
    for (int i = 0; i < W * H; i++)
        p[i] = i * 2654435761u;
    struct gpu_transfer all = { .handle = tex.handle, .stride = W * 4, .width = W, .height = H, .depth = 1 };
    check(ioctl(a, GPU_PUT, &all) == 0, "PUT");
    memset(p, 0, SIZE);
    check(ioctl(a, GPU_GET, &all) == 0, "GET");
    int same = 1;
    for (int i = 0; i < W * H; i++)
        same &= p[i] == i * 2654435761u;
    check(same, "the texture came back as it went");

    check(fails(b, GPU_GET, &all, ENOENT), "another program's texture is out of reach");
    check(fails(b, GPU_FREE, (void *)(uintptr_t)tex.handle, ENOENT), "and can't be freed");
    struct gpu_transfer wide = all;
    wide.offset = SIZE;
    ioctl(a, GPU_GET, &wide); // the host may refuse it or not; it must not write past the memory
    struct gpu_create big = tex;
    big.size = (64u << 20) + 1;
    check(fails(a, GPU_CREATE, &big, EINVAL), "too much memory");
    check(fails(a, GPU_CREATE, (void *)16, EFAULT), "a bad address");
    static unsigned commands[4];
    struct gpu_submit submit = { (uintptr_t)commands, 3, 0 };
    check(fails(a, GPU_SUBMIT, &submit, EINVAL), "half a command");
    submit = (struct gpu_submit){ (uintptr_t)commands, GPU_SUBMIT_MAX + 4, 0 };
    check(fails(a, GPU_SUBMIT, &submit, EINVAL), "too many commands");
    submit = (struct gpu_submit){ 16, 16, 0 };
    check(fails(a, GPU_SUBMIT, &submit, EFAULT), "commands at a bad address");
    check(fails(a, 0x4799, NULL, ENOTTY), "an unknown request");
    check(ioctl(a, GPU_FREE, (void *)(uintptr_t)tex.handle) == 0, "FREE");
    check(fails(a, GPU_FREE, (void *)(uintptr_t)tex.handle, ENOENT), "FREE again");

    for (int i = 0; i < 200 && !bad; i++) { // 200 times 4 MiB, left to close: they must not add up
        int fd = open("/dev/gpu", O_RDWR);
        struct gpu_create t = { .target = 2, .format = 1, .bind = 8, .width = 1024, .height = 1024, .depth = 1, .array_size = 1, .size = 4 << 20 };
        check(ioctl(fd, GPU_CREATE, &t) == 0, "a texture after many");
        close(t.fd);
        close(fd);
    }
    if (!bad)
        printf("gpu: ok\n");
    return bad;
}
