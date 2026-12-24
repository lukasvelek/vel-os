#pragma once
#include <stdint.h>

// /dev/gpu (M40a): the host's GPU through virtio-gpu's 3D, for Mesa's virgl driver. Each open is a context of its own with its own
// resources (textures and buffers), each backed by shared memory that the program maps: PUT and GET copy between that and the
// host's copy, SUBMIT runs a buffer of virgl commands. All of them return once the host is done with them. Opening it fails
// with ENODEV without such a device. The structs' numbers are gallium's and virglrenderer's.

struct gpu_caps { uint64_t caps; uint32_t size, got; };       // up to size bytes of virgl's capability set (version 2) at caps; got: its length
struct gpu_create {
    uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags;
    uint32_t size;                                            // of the shared memory, at most 64 MiB; 0: none (multisampled ones)
    uint32_t handle;                                          // out: its number, for the calls below and in virgl's commands
    int32_t fd;                                               // out: the shared memory, for mmap; -1 without one
};
struct gpu_transfer {
    uint32_t handle, level, stride, layer_stride;             // strides: of the shared memory, 0: tight
    uint32_t x, y, z, width, height, depth;
    uint64_t offset;                                          // of the first pixel in the shared memory
};
struct gpu_submit { uint64_t commands; uint32_t size, pad; }; // bytes, a multiple of 4, at most GPU_SUBMIT_MAX

#define GPU_SUBMIT_MAX (512u << 10)
#define GPU_CAPS   0x4701
#define GPU_CREATE 0x4702
#define GPU_FREE   0x4703 // the argument is the handle itself
#define GPU_PUT    0x4704
#define GPU_GET    0x4705
#define GPU_SUBMIT 0x4706
