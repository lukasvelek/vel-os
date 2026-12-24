/* VEL OS: Mesa's vtest winsys on /dev/gpu (<velos/gpu.h>) instead of a socket to a rendering server. It keeps vtest's protocol 2:
 * resources lie in shared memory that the winsys maps, and the kernel's calls return when the host is done. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <velos/gpu.h>

#include "util/format/u_format.h"
#include "virgl_vtest_winsys.h"
#include "virgl_vtest_public.h"

static int call(struct virgl_vtest_winsys *vws, unsigned long request, void *arg)
{
   int r = ioctl(vws->sock_fd, request, arg);
   if (r < 0) {
      static bool told;
      if (!told)
         fprintf(stderr, "virgl: /dev/gpu: request %lx: %s\n", request, strerror(errno));
      told = true;
   }
   return r;
}

int virgl_vtest_connect(struct virgl_vtest_winsys *vws)
{
   vws->sock_fd = open("/dev/gpu", O_RDWR | O_CLOEXEC);
   vws->protocol_version = 2;
   return vws->sock_fd < 0 ? -1 : 0;
}

int virgl_vtest_send_get_caps(struct virgl_vtest_winsys *vws, struct virgl_drm_caps *caps)
{
   struct gpu_caps c = { .caps = (uintptr_t)&caps->caps, .size = sizeof(struct virgl_caps_v2) };
   int r = call(vws, GPU_CAPS, &c);
   caps->caps.v2.capability_bits &= ~VIRGL_CAP_ARB_BUFFER_STORAGE; /* needs memory shared with the host */
   return r;
}

uint32_t virgl_vtest_send_resource_create(struct virgl_vtest_winsys *vws, uint32_t handle, enum pipe_texture_target target,
                                          uint32_t format, uint32_t bind, uint32_t width, uint32_t height, uint32_t depth,
                                          uint32_t array_size, uint32_t last_level, uint32_t nr_samples, uint32_t size, int *out_fd)
{
   struct gpu_create c = { .target = target, .format = format, .bind = bind, .width = width, .height = height, .depth = depth,
                           .array_size = array_size, .last_level = last_level, .nr_samples = nr_samples, .size = size };
   if (call(vws, GPU_CREATE, &c) < 0)
      return 0;
   *out_fd = c.fd;
   return c.handle;
}

int virgl_vtest_submit_cmd(struct virgl_vtest_winsys *vws, uint32_t *buf, uint32_t buf_len)
{
   struct gpu_submit s = { .commands = (uintptr_t)buf, .size = buf_len * 4 };
   return call(vws, GPU_SUBMIT, &s);
}

int virgl_vtest_send_resource_unref(struct virgl_vtest_winsys *vws, uint32_t handle)
{
   return call(vws, GPU_FREE, (void *)(uintptr_t)handle);
}

static int transfer(struct virgl_vtest_winsys *vws, unsigned long request, uint32_t handle, uint32_t level, uint32_t stride,
                    uint32_t layer_stride, const struct pipe_box *box, uint32_t offset)
{
   struct gpu_transfer t = { .handle = handle, .level = level, .stride = stride, .layer_stride = layer_stride, .x = box->x, .y = box->y,
                             .z = box->z, .width = box->width, .height = box->height, .depth = box->depth, .offset = offset };
   return call(vws, request, &t);
}

int virgl_vtest_send_transfer_get(struct virgl_vtest_winsys *vws, uint32_t handle, uint32_t level, uint32_t stride,
                                  uint32_t layer_stride, const struct pipe_box *box, uint32_t data_size, uint32_t offset)
{
   return transfer(vws, GPU_GET, handle, level, stride, layer_stride, box, offset);
}

int virgl_vtest_send_transfer_put(struct virgl_vtest_winsys *vws, uint32_t handle, uint32_t level, uint32_t stride,
                                  uint32_t layer_stride, const struct pipe_box *box, uint32_t data_size, uint32_t offset)
{
   return transfer(vws, GPU_PUT, handle, level, stride, layer_stride, box, offset);
}

/* protocol 0's, never called */
int virgl_vtest_send_transfer_put_data(struct virgl_vtest_winsys *vws, void *data, uint32_t data_size) { return -1; }
int virgl_vtest_recv_transfer_get_data(struct virgl_vtest_winsys *vws, void *data, uint32_t data_size, uint32_t stride,
                                       const struct pipe_box *box, uint32_t format) { return -1; }

int virgl_vtest_busy_wait(struct virgl_vtest_winsys *vws, int handle, int flags) { return 0; } /* the calls waited already */

uint32_t virgl_vtest_send_create_blob(struct virgl_vtest_winsys *vws, uint32_t size, uint32_t blob_id, int *out_fd) { return 0; }
