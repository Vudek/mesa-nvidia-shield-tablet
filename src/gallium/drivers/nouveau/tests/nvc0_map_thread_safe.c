/*
 * SPDX-License-Identifier: MIT
 *
 * Maps and unmaps buffers with PIPE_MAP_THREAD_SAFE while another thread draws
 * with them, as glthread does. Build it with -Db_sanitize=thread to find data
 * races, the simulated GPU of drm-shim doesn't show their effects.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "tgsi/tgsi_from_mesa.h"
#include "util/u_inlines.h"
#include "util/u_simple_shaders.h"
#include "util/u_thread.h"

#include "nouveau_drm_public.h"

#define CHECK(x) do { \
   if (!(x)) { \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x); \
      exit(1); \
   } \
} while (0)

#define NUM_BUFFERS 64
#define NUM_MAPS    64
#define BUFFER_SIZE 4096
#define VERTICES    3
#define STRIDE      16

static struct pipe_context *pipe_ctx;
static struct pipe_resource *buffers[NUM_BUFFERS];
static unsigned num_ready;
static mtx_t ready_mutex;
static cnd_t ready_cond;

static struct pipe_resource *
create_buffer(struct pipe_screen *screen, unsigned flags)
{
   const struct pipe_resource templ = {
      .target = PIPE_BUFFER,
      .format = PIPE_FORMAT_R8_UNORM,
      .bind = PIPE_BIND_VERTEX_BUFFER,
      .usage = PIPE_USAGE_STREAM,
      .flags = flags,
      .width0 = BUFFER_SIZE,
      .height0 = 1,
      .depth0 = 1,
      .array_size = 1,
   };
   return screen->resource_create(screen, &templ);
}

static void *
map_thread_safe(struct pipe_resource *buf, unsigned offset, unsigned size,
                struct pipe_transfer **transfer)
{
   return pipe_buffer_map_range(pipe_ctx, buf, offset, size,
                                PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED |
                                PIPE_MAP_PERSISTENT | PIPE_MAP_COHERENT |
                                PIPE_MAP_THREAD_SAFE, transfer);
}

/* Draws with each buffer as soon as it's ready. This owns the context. */
static int
draw_thread(void *data)
{
   struct pipe_context *pipe = pipe_ctx;
   const enum tgsi_semantic names[] = { TGSI_SEMANTIC_POSITION };
   const unsigned indices[] = { 0 };
   const struct pipe_rasterizer_state rast = { .rasterizer_discard = 1 };
   const struct pipe_depth_stencil_alpha_state dsa = {0};
   const struct pipe_blend_state blend = {0};
   const struct pipe_vertex_element ve = {
      .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
      .src_stride = STRIDE,
   };
   const struct pipe_draw_info info = {
      .mode = MESA_PRIM_TRIANGLES,
      .instance_count = 1,
   };

   void *vs = util_make_vertex_passthrough_shader(pipe, 1, names, indices, false);
   void *fs = util_make_empty_fragment_shader(pipe);
   void *rast_cso = pipe->create_rasterizer_state(pipe, &rast);
   void *dsa_cso = pipe->create_depth_stencil_alpha_state(pipe, &dsa);
   void *blend_cso = pipe->create_blend_state(pipe, &blend);
   void *ve_cso = pipe->create_vertex_elements_state(pipe, 1, &ve);
   struct pipe_resource *own = create_buffer(pipe->screen, 0);
   CHECK(vs && fs && rast_cso && dsa_cso && blend_cso && ve_cso && own);

   pipe->bind_vs_state(pipe, vs);
   pipe->bind_fs_state(pipe, fs);
   pipe->bind_rasterizer_state(pipe, rast_cso);
   pipe->bind_depth_stencil_alpha_state(pipe, dsa_cso);
   pipe->bind_blend_state(pipe, blend_cso);
   pipe->bind_vertex_elements_state(pipe, ve_cso);

   for (unsigned i = 0; i < NUM_BUFFERS; i++) {
      mtx_lock(&ready_mutex);
      while (num_ready <= i)
         cnd_wait(&ready_cond, &ready_mutex);
      mtx_unlock(&ready_mutex);

      struct pipe_vertex_buffer vb = {0};
      pipe_resource_reference(&vb.buffer.resource, buffers[i]);
      pipe->set_vertex_buffers(pipe, 1, &vb);

      for (unsigned j = 0; j < NUM_MAPS; j++) {
         const struct pipe_draw_start_count_bias draw = {
            .start = j % (BUFFER_SIZE / STRIDE / VERTICES) * VERTICES,
            .count = VERTICES,
         };
         pipe->draw_vbo(pipe, &info, 0, NULL, &draw, 1);

         /* Normal maps use the context as well. */
         struct pipe_transfer *transfer;
         void *map = pipe_buffer_map(pipe, own, PIPE_MAP_WRITE |
                                     PIPE_MAP_UNSYNCHRONIZED, &transfer);
         CHECK(map);
         pipe_buffer_unmap(pipe, transfer);
      }
      pipe->flush(pipe, NULL, 0);
   }

   pipe->set_vertex_buffers(pipe, 0, NULL);
   pipe->bind_vertex_elements_state(pipe, NULL);
   pipe->bind_vs_state(pipe, NULL);
   pipe->bind_fs_state(pipe, NULL);
   pipe->bind_rasterizer_state(pipe, NULL);
   pipe->bind_depth_stencil_alpha_state(pipe, NULL);
   pipe->bind_blend_state(pipe, NULL);
   pipe->delete_vertex_elements_state(pipe, ve_cso);
   pipe->delete_vs_state(pipe, vs);
   pipe->delete_fs_state(pipe, fs);
   pipe->delete_rasterizer_state(pipe, rast_cso);
   pipe->delete_depth_stencil_alpha_state(pipe, dsa_cso);
   pipe->delete_blend_state(pipe, blend_cso);
   pipe_resource_reference(&own, NULL);
   return 0;
}

int
main(void)
{
   /* Don't wait for the timeout of the test runner after a lockup. */
   alarm(60);

   int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   CHECK(fd >= 0);
   struct pipe_screen *screen = nouveau_drm_screen_create(fd);
   CHECK(screen);
   CHECK(screen->caps.map_unsynchronized_thread_safe);
   pipe_ctx = screen->context_create(screen, NULL, 0);
   CHECK(pipe_ctx);

   /* The vertex cache has to be flushed after a normal buffer is unmapped,
    * which another thread can't do. So these have to be refused, and not
    * changed.
    */
   struct pipe_transfer *transfer = NULL;
   struct pipe_resource *buf = create_buffer(screen, 0);
   CHECK(buf);
   CHECK(!map_thread_safe(buf, 0, BUFFER_SIZE, &transfer));
   CHECK(!buf->flags);
   pipe_resource_reference(&buf, NULL);

   thrd_t thread;
   mtx_init(&ready_mutex, mtx_plain);
   cnd_init(&ready_cond);
   CHECK(u_thread_create(&thread, draw_thread, NULL) == thrd_success);

   for (unsigned i = 0; i < NUM_BUFFERS; i++) {
      buf = create_buffer(screen, PIPE_RESOURCE_FLAG_MAP_PERSISTENT |
                                  PIPE_RESOURCE_FLAG_MAP_COHERENT);
      CHECK(buf);
      buffers[i] = buf;

      /* The first map is before the draws, the others are at the same time. */
      for (unsigned j = 0; j < NUM_MAPS; j++) {
         const unsigned size = VERTICES * STRIDE;
         const unsigned offset = j % (BUFFER_SIZE / size) * size;
         void *map = map_thread_safe(buf, offset, size, &transfer);
         CHECK(map);
         memset(map, 0, size);
         pipe_buffer_unmap(pipe_ctx, transfer);

         if (j == 0) {
            mtx_lock(&ready_mutex);
            num_ready++;
            cnd_signal(&ready_cond);
            mtx_unlock(&ready_mutex);
         }
      }
   }

   thrd_join(thread, NULL);
   cnd_destroy(&ready_cond);
   mtx_destroy(&ready_mutex);

   for (unsigned i = 0; i < NUM_BUFFERS; i++)
      pipe_resource_reference(&buffers[i], NULL);
   pipe_ctx->destroy(pipe_ctx);
   screen->destroy(screen);
   close(fd);
   return 0;
}
