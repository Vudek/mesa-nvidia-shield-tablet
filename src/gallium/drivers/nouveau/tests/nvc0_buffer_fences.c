/*
 * SPDX-License-Identifier: MIT
 *
 * Checks that each buffer that a draw or dispatch uses gets the fence of its
 * submission. Otherwise the CPU doesn't wait for the GPU before it writes to the
 * buffer, or the memory is reused too early. Small buffers are the hard case,
 * because the kernel only knows the bo that they share.
 *
 * It runs with the simulated GPU of drm-shim, so it doesn't check what is drawn.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "compiler/nir/nir_builder.h"
#include "tgsi/tgsi_from_mesa.h"
#include "util/u_inlines.h"
#include "util/u_simple_shaders.h"

#include "nouveau_drm_public.h"
#include "nvc0/nvc0_context.h"

#define CHECK(x) do { \
   if (!(x)) { \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x); \
      exit(1); \
   } \
} while (0)

#define NUM_BUFFERS 3
#define BUFFER_SIZE 256

static struct pipe_context *ctx;
static struct nvc0_context *nvc0;

static struct pipe_resource *
create_buffer(unsigned bind)
{
   struct pipe_resource *res =
      pipe_buffer_create(ctx->screen, bind, PIPE_USAGE_DEFAULT, BUFFER_SIZE);
   CHECK(res);
   return res;
}

/* Whether the last draw or dispatch has left the right fence. That's either the
 * one of the next submission, or the last one that was submitted.
 */
static bool
fenced(struct pipe_resource *res)
{
   const struct nouveau_fence *fence = nv04_resource(res)->fence;

   return fence == nvc0->base.fence ||
          (!nvc0->draw_batch_active && fence &&
           fence->sequence == nvc0->screen->base.fence.sequence);
}

/* Leaves space for that many dwords. */
static void
fill_pushbuf(unsigned left)
{
   struct nouveau_pushbuf *push = nvc0->base.pushbuf;

   CHECK(PUSH_SPACE(push, 1024));
   while (PUSH_AVAIL(push) > left)
      *push->cur++ = NVC0_FIFO_PKHDR_IL(0, NV04_GRAPH_NOP, 0);
}

static void
draw(const struct pipe_draw_indirect_info *indirect)
{
   const struct pipe_draw_info info = {
      .mode = MESA_PRIM_TRIANGLES,
      .instance_count = 1,
      .max_index = 2,
      .index_bounds_valid = true,
   };
   const struct pipe_draw_start_count_bias draw = { .count = 3 };

   ctx->draw_vbo(ctx, &info, 0, indirect, &draw, 1);
}

static void
dispatch(void)
{
   const struct pipe_grid_info info = {
      .work_dim = 3,
      .block = { 1, 1, 1 },
      .grid = { 1, 1, 1 },
   };

   ctx->launch_grid(ctx, &info);
}

/* Several small buffers in one bo, and a submission between or during draws. */
static void
test_vertex_buffers(void)
{
   bool shared = false;

   for (unsigned left = 0; left < 400; left++) {
      struct pipe_vertex_buffer vb[NUM_BUFFERS] = {0};
      struct pipe_resource *res[NUM_BUFFERS] = {0};

      for (unsigned i = 0; i < NUM_BUFFERS; i++) {
         vb[i].buffer.resource = create_buffer(PIPE_BIND_VERTEX_BUFFER);
         pipe_resource_reference(&res[i], vb[i].buffer.resource);
      }
      shared |= nv04_resource(res[0])->bo == nv04_resource(res[1])->bo;

      /* This one is validated first, so there's more after it that can submit
       * the pushbuf.
       */
      const struct pipe_constant_buffer cb = {
         .buffer = create_buffer(PIPE_BIND_CONSTANT_BUFFER),
         .buffer_size = BUFFER_SIZE,
      };

      /* This opens a batch, with the buffers of the last iteration. */
      if (left)
         draw(NULL);

      /* The context takes over the references in vb. */
      ctx->set_vertex_buffers(ctx, NUM_BUFFERS, vb);
      ctx->set_constant_buffer(ctx, MESA_SHADER_VERTEX, 0, &cb);
      fill_pushbuf(left);
      draw(NULL);
      for (unsigned i = 0; i < NUM_BUFFERS; i++)
         CHECK(fenced(res[i]));
      CHECK(fenced(cb.buffer));

      /* The next one uses the same buffers, so it doesn't add them again. */
      fill_pushbuf(left);
      draw(NULL);
      for (unsigned i = 0; i < NUM_BUFFERS; i++)
         CHECK(fenced(res[i]));
      CHECK(fenced(cb.buffer));

      if (left & 1)
         ctx->flush(ctx, NULL, 0);
      for (unsigned i = 0; i < NUM_BUFFERS; i++)
         pipe_resource_reference(&res[i], NULL);
      struct pipe_resource *buffer = cb.buffer;
      pipe_resource_reference(&buffer, NULL);
   }
   ctx->set_constant_buffer(ctx, MESA_SHADER_VERTEX, 0, NULL);
   CHECK(shared);
}

static void
test_indirect_draws(void)
{
   const struct pipe_draw_indirect_info indirect = {
      .buffer = create_buffer(PIPE_BIND_COMMAND_ARGS_BUFFER),
      .indirect_draw_count = create_buffer(PIPE_BIND_COMMAND_ARGS_BUFFER),
      .draw_count = 2,
      .stride = 16,
   };

   for (unsigned i = 0; i < 3; i++) {
      draw(NULL);
      draw(&indirect);
      CHECK(fenced(indirect.buffer));
      CHECK(fenced(indirect.indirect_draw_count));
   }

   struct pipe_resource *res = indirect.buffer;
   pipe_resource_reference(&res, NULL);
   res = indirect.indirect_draw_count;
   pipe_resource_reference(&res, NULL);
}

static void
set_image(mesa_shader_stage stage, unsigned slot, struct pipe_resource *res)
{
   const struct pipe_image_view view = {
      .resource = res,
      .format = PIPE_FORMAT_R32_UINT,
      .access = PIPE_IMAGE_ACCESS_READ_WRITE,
      .shader_access = PIPE_IMAGE_ACCESS_READ_WRITE,
      .u.buf.size = BUFFER_SIZE,
   };

   ctx->set_shader_images(ctx, stage, slot, res ? 1 : 0, res ? 0 : 1,
                           res ? &view : NULL);
}

/* Draws or dispatches, and checks the images that are bound. Returns whether
 * the address of new_res was sent to the GPU.
 */
static bool
use_images(mesa_shader_stage stage, struct pipe_resource **images,
           unsigned mask, struct pipe_resource *new_res)
{
   struct nouveau_pushbuf *push = nvc0->base.pushbuf;
   bool found = false;

   CHECK(PUSH_SPACE(push, 4096));
   const uint32_t *start = push->cur;
   if (stage == MESA_SHADER_COMPUTE)
      dispatch();
   else
      draw(NULL);
   CHECK(push->cur >= start);

   u_foreach_bit(i, mask) {
      CHECK(fenced(images[i]));
      CHECK(nv04_resource(images[i])->fence_wr ==
            nv04_resource(images[i])->fence);
   }
   for (const uint32_t *p = start; new_res && p < push->cur; p++)
      found |= *p == nv04_resource(new_res)->address >> 8;
   return found;
}

/* Unbinding or changing one image must not affect the others. */
static void
test_images(mesa_shader_stage stage)
{
   struct pipe_resource *images[NUM_BUFFERS];

   for (unsigned i = 0; i < NUM_BUFFERS; i++) {
      images[i] = create_buffer(PIPE_BIND_SHADER_IMAGE);
      set_image(stage, i, images[i]);
   }
   for (unsigned i = 0; i < NUM_BUFFERS; i++)
      CHECK(use_images(stage, images, 7, images[i]) == (i == 0));

   for (unsigned i = 0; i < NUM_BUFFERS; i++) {
      const unsigned others = 7 & ~(1 << i);

      for (unsigned flush = 0; flush < 2; flush++) {
         set_image(stage, i, NULL);
         use_images(stage, images, others, NULL);
         if (flush)
            ctx->flush(ctx, NULL, 0);
         use_images(stage, images, others, NULL);

         set_image(stage, i, images[i]);
         CHECK(use_images(stage, images, 7, images[i]));

         /* The GPU still uses the old storage. */
         const uint64_t address = nv04_resource(images[i])->address;
         ctx->invalidate_resource(ctx, images[i]);
         CHECK(nv04_resource(images[i])->address != address);
         CHECK(use_images(stage, images, 7, images[i]));

         if (flush)
            ctx->flush(ctx, NULL, 0);
         use_images(stage, images, 7, NULL);
      }
   }

   for (unsigned i = 0; i < NUM_BUFFERS; i++) {
      set_image(stage, i, NULL);
      pipe_resource_reference(&images[i], NULL);
   }
}

int
main(void)
{
   int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   CHECK(fd >= 0);
   struct pipe_screen *screen = nouveau_drm_screen_create(fd);
   CHECK(screen);
   ctx = screen->context_create(screen, NULL, 0);
   CHECK(ctx);
   nvc0 = nvc0_context(ctx);

   const enum tgsi_semantic names[] = { TGSI_SEMANTIC_POSITION };
   const unsigned indices[] = { 0 };
   const struct pipe_rasterizer_state rast = { .rasterizer_discard = 1 };
   const struct pipe_depth_stencil_alpha_state dsa = {0};
   const struct pipe_blend_state blend = {0};
   struct pipe_vertex_element ve[NUM_BUFFERS];
   for (unsigned i = 0; i < NUM_BUFFERS; i++) {
      ve[i] = (struct pipe_vertex_element) {
         .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
         .src_stride = 16,
         .vertex_buffer_index = i,
      };
   }

   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE, screen->nir_options[MESA_SHADER_COMPUTE], "empty");
   for (unsigned i = 0; i < 3; i++)
      b.shader->info.workgroup_size[i] = 1;
   const struct pipe_compute_state compute = {
      .ir_type = PIPE_SHADER_IR_NIR,
      .prog = b.shader,
   };

   void *vs = util_make_vertex_passthrough_shader(ctx, 1, names, indices, false);
   void *fs = util_make_empty_fragment_shader(ctx);
   void *cs = ctx->create_compute_state(ctx, &compute);
   void *rast_cso = ctx->create_rasterizer_state(ctx, &rast);
   void *dsa_cso = ctx->create_depth_stencil_alpha_state(ctx, &dsa);
   void *blend_cso = ctx->create_blend_state(ctx, &blend);
   void *ve_cso = ctx->create_vertex_elements_state(ctx, NUM_BUFFERS, ve);
   CHECK(vs && fs && cs && rast_cso && dsa_cso && blend_cso && ve_cso);

   ctx->bind_vs_state(ctx, vs);
   ctx->bind_fs_state(ctx, fs);
   ctx->bind_compute_state(ctx, cs);
   ctx->bind_rasterizer_state(ctx, rast_cso);
   ctx->bind_depth_stencil_alpha_state(ctx, dsa_cso);
   ctx->bind_blend_state(ctx, blend_cso);
   ctx->bind_vertex_elements_state(ctx, ve_cso);

   test_vertex_buffers();
   test_indirect_draws();
   test_images(MESA_SHADER_FRAGMENT);
   test_images(MESA_SHADER_COMPUTE);

   ctx->flush(ctx, NULL, 0);
   ctx->set_vertex_buffers(ctx, 0, NULL);
   ctx->bind_vertex_elements_state(ctx, NULL);
   ctx->bind_vs_state(ctx, NULL);
   ctx->bind_fs_state(ctx, NULL);
   ctx->bind_compute_state(ctx, NULL);
   ctx->bind_rasterizer_state(ctx, NULL);
   ctx->bind_depth_stencil_alpha_state(ctx, NULL);
   ctx->bind_blend_state(ctx, NULL);
   ctx->delete_vertex_elements_state(ctx, ve_cso);
   ctx->delete_vs_state(ctx, vs);
   ctx->delete_fs_state(ctx, fs);
   ctx->delete_compute_state(ctx, cs);
   ctx->delete_rasterizer_state(ctx, rast_cso);
   ctx->delete_depth_stencil_alpha_state(ctx, dsa_cso);
   ctx->delete_blend_state(ctx, blend_cso);
   ctx->destroy(ctx);
   screen->destroy(screen);
   close(fd);
   return 0;
}
