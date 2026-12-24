#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "fs/file.h"

// virtio-gpu's control queue, for virtio_gpu.c (the screen) and virtio_gpu3d.c (/dev/gpu)

#define GPU_CMD_RESOURCE_UNREF          0x0102
#define GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define GPU_CMD_GET_CAPSET_INFO         0x0108
#define GPU_CMD_GET_CAPSET              0x0109
#define GPU_CMD_CTX_CREATE              0x0200
#define GPU_CMD_CTX_DESTROY             0x0201
#define GPU_CMD_CTX_ATTACH_RESOURCE     0x0202
#define GPU_CMD_RESOURCE_CREATE_3D      0x0204
#define GPU_CMD_TRANSFER_TO_HOST_3D     0x0205
#define GPU_CMD_TRANSFER_FROM_HOST_3D   0x0206
#define GPU_CMD_SUBMIT_3D               0x0207
#define GPU_OK_NODATA      0x1100
#define GPU_OK_CAPSET_INFO 0x1102
#define GPU_OK_CAPSET      0x1103
#define GPU_RESP_MAX       2048

struct gpu_hdr { uint32_t type, flags; uint64_t fence; uint32_t ctx; uint8_t ring, pad[3]; };

// Sends a command (at most 1024 bytes), then data_len more bytes at data_phys, and waits for the answer: its type, and its
// first resp_len bytes in resp (0 and NULL: only the type). Sleeps.
uint32_t gpu_command(const void *cmd, uint32_t len, uint64_t data_phys, uint32_t data_len, void *resp, uint32_t resp_len);

void gpu3d_init(uint32_t capsets);    // the device has 3D, and that many capability sets
struct file *gpu_open(int64_t *err);  // /dev/gpu; -ENODEV without 3D
