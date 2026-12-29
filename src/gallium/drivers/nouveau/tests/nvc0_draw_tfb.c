/*
 * SPDX-License-Identifier: MIT
 *
 * Draws the result of transform feedback with a vertex format that the driver
 * has to convert. For this, it needs the number of vertices while it's already
 * recording the draw. Nothing submits the end of the transform feedback before
 * that, so the fence is still new. This has locked up before.
 *
 * It runs with the simulated GPU of drm-shim, so it doesn't check what is drawn.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "tgsi/tgsi_from_mesa.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/u_simple_shaders.h"
#include "util/u_upload_mgr.h"

#include "nouveau_drm_public.h"

#define CHECK(x) do { \
   if (!(x)) { \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x); \
      exit(1); \
   } \
} while (0)

#define SO_SIZE 4096

static void
draw_tfb(struct pipe_context *pipe, enum pipe_format format, bool flush)
{
   const enum tgsi_semantic names[] = { TGSI_SEMANTIC_POSITION };
   const unsigned indices[] = { 0 };
   const unsigned offsets[] = { 0 };
   const struct pipe_stream_output_info so = {
      .num_outputs = 1,
      .stride = { 4 },
      .output = { { .num_components = 4 } },
   };
   const struct pipe_rasterizer_state rast = { .rasterizer_discard = 1 };
   const struct pipe_depth_stencil_alpha_state dsa = {0};
   const struct pipe_blend_state blend = {0};
   const struct pipe_vertex_element ve = {
      .src_format = format,
      .src_stride = 16,
   };
   const int vertices[6][4] = {0};

   void *vs = util_make_vertex_passthrough_shader_with_so(pipe, 1, names, indices,
                                                          false, false, &so);
   void *fs = util_make_empty_fragment_shader(pipe);
   void *rast_cso = pipe->create_rasterizer_state(pipe, &rast);
   void *dsa_cso = pipe->create_depth_stencil_alpha_state(pipe, &dsa);
   void *blend_cso = pipe->create_blend_state(pipe, &blend);
   void *ve_cso = pipe->create_vertex_elements_state(pipe, 1, &ve);
   struct pipe_vertex_buffer vb = {
      .buffer.resource = pipe_buffer_create_with_data(pipe, PIPE_BIND_VERTEX_BUFFER,
                                                      PIPE_USAGE_DEFAULT,
                                                      sizeof(vertices), vertices),
   };
   struct pipe_resource *so_buf = pipe_buffer_create(pipe->screen,
                                                     PIPE_BIND_STREAM_OUTPUT,
                                                     PIPE_USAGE_DEFAULT, SO_SIZE);
   CHECK(vs && fs && rast_cso && dsa_cso && blend_cso && ve_cso);
   CHECK(vb.buffer.resource && so_buf);

   struct pipe_stream_output_target *target =
      pipe->create_stream_output_target(pipe, so_buf, 0, SO_SIZE);
   CHECK(target);

   pipe->bind_vs_state(pipe, vs);
   pipe->bind_fs_state(pipe, fs);
   pipe->bind_rasterizer_state(pipe, rast_cso);
   pipe->bind_depth_stencil_alpha_state(pipe, dsa_cso);
   pipe->bind_blend_state(pipe, blend_cso);
   pipe->bind_vertex_elements_state(pipe, ve_cso);
   pipe->set_vertex_buffers(pipe, 1, &vb);

   struct pipe_draw_info info = {
      .mode = MESA_PRIM_TRIANGLES,
      .instance_count = 1,
      .max_index = 5,
      .index_bounds_valid = true,
   };
   struct pipe_draw_start_count_bias draw = { .count = 6 };

   for (unsigned i = 0; i < 3; i++) {
      pipe->set_stream_output_targets(pipe, 1, &target, offsets,
                                      MESA_PRIM_TRIANGLES);
      pipe->draw_vbo(pipe, &info, 0, NULL, &draw, 1);
      pipe->set_stream_output_targets(pipe, 0, NULL, NULL, MESA_PRIM_UNKNOWN);

      if (flush)
         pipe->flush(pipe, NULL, 0);

      const struct pipe_draw_indirect_info indirect = {
         .count_from_stream_output = target,
      };
      pipe->draw_vbo(pipe, &info, 0, &indirect, &draw, 1);
   }
   pipe->flush(pipe, NULL, 0);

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
   pipe_so_target_reference(&target, NULL);
   pipe_resource_reference(&so_buf, NULL);
}

int
main(void)
{
   /* Don't wait for the timeout of the test runner after a lockup. */
   alarm(20);

   int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   CHECK(fd >= 0);
   struct pipe_screen *screen = nouveau_drm_screen_create(fd);
   CHECK(screen);
   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
   CHECK(pipe);

   /* The first format is supported by the GPU, the second one is converted. */
   draw_tfb(pipe, PIPE_FORMAT_R32G32B32A32_FLOAT, false);
   draw_tfb(pipe, PIPE_FORMAT_R32G32B32A32_FIXED, true);
   draw_tfb(pipe, PIPE_FORMAT_R32G32B32A32_FIXED, false);

   pipe->destroy(pipe);
   screen->destroy(screen);
   close(fd);
   return 0;
}
