/*
 * SPDX-License-Identifier: MIT
 *
 * Dispatches with a pushbuf that is almost full. The driver has to submit it
 * before the buffers of the dispatch get their fence, and not while it records
 * the dispatch. Otherwise the fence signals before the GPU is done with them.
 *
 * It runs with the simulated GPU of drm-shim, which doesn't run the shader.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "compiler/nir/nir_builder.h"
#include "util/u_inlines.h"

#include "nouveau_drm_public.h"
#include "nvc0/nvc0_context.h"

#define CHECK(x) do { \
   if (!(x)) { \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x); \
      exit(1); \
   } \
} while (0)

#define BUFFER_SIZE 256
#define MAX_PUSH    512 /* NOUVEAU_GEM_MAX_PUSH */

static void *
create_shader(struct pipe_context *pipe)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE, pipe->screen->nir_options[MESA_SHADER_COMPUTE],
      "store");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 1;
   nir_store_ssbo(&b, nir_imm_int(&b, 1), nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                  .align_mul = 4);

   const struct pipe_compute_state cs = {
      .ir_type = PIPE_SHADER_IR_NIR,
      .prog = b.shader,
   };
   return pipe->create_compute_state(pipe, &cs);
}

/* Leaves space for that many dwords. */
static void
fill_pushbuf(struct nouveau_pushbuf *push, unsigned left)
{
   CHECK(PUSH_SPACE(push, 1024));
   while (PUSH_AVAIL(push) > left)
      *push->cur++ = NVC0_FIFO_PKHDR_IL(0, NV04_GRAPH_NOP, 0);
}

/* Leaves space for that many entries in the list of commands. */
static void
fill_pushes(struct nouveau_pushbuf *push, struct nv04_resource *res, unsigned left)
{
   PUSH_KICK(push);
   CHECK(PUSH_SPACE_EX(push, 1024, 0, MAX_PUSH - 2));
   CHECK(PUSH_REF1(push, res->bo, res->domain | NOUVEAU_BO_RD) == 0);
   for (unsigned i = left; i < MAX_PUSH; i++)
      nouveau_pushbuf_data(push, res->bo, 0, 4 | NVC0_IB_ENTRY_1_NO_PREFETCH);
}

static void
test(struct pipe_context *pipe, struct pipe_resource *ssbo,
     struct pipe_resource *params, bool indirect, bool batch_before)
{
   struct nvc0_context *nvc0 = nvc0_context(pipe);
   struct nouveau_pushbuf *push = nvc0->base.pushbuf;
   struct nouveau_fence_list *fences = &nvc0->screen->base.fence;
   struct nv04_resource *written = nv04_resource(ssbo);
   struct nv04_resource *read = nv04_resource(params);
   const struct pipe_grid_info direct = {
      .work_dim = 3,
      .block = { 1, 1, 1 },
      .grid = { 1, 1, 1 },
   };
   struct pipe_grid_info info = direct;
   if (indirect)
      info.indirect = params;

   for (unsigned i = 0; i < 600; i++) {
      /* First fill the pushbuf, then the list of commands. */
      if (i < 400)
         fill_pushbuf(push, i);
      else
         fill_pushes(push, read, i - 398);

      if (batch_before)
         pipe->launch_grid(pipe, &direct);

      const uint32_t *start = push->cur;
      struct nouveau_fence *old = NULL;
      nouveau_fence_ref(nvc0->base.fence, &old, &nvc0->screen->base);

      pipe->launch_grid(pipe, &info);

      /* If there wasn't enough space, there was a submission before the last
       * command, and the buffer needs a later fence than the one before. An
       * assertion of the driver checks this for a full list of commands.
       */
      if ((push->cur < start || push->cur > start + 1024) &&
          written->fence == old) {
         fprintf(stderr, "submitted too early: indirect %u, step %u\n",
                 indirect, i);
         exit(1);
      }
      nouveau_fence_ref(NULL, &old, &nvc0->screen->base);

      /* A batch can still be open, or this was the last submission. */
      const struct nouveau_fence *fence = nvc0->base.fence;
      bool ok = nvc0->draw_batch_active ?
         written->fence == fence && written->fence_wr == fence :
         written->fence && written->fence->sequence == fences->sequence &&
         written->fence_wr == written->fence;
      if (!ok) {
         fprintf(stderr, "wrong fence: indirect %u, step %u\n", indirect, i);
         exit(1);
      }
      if (indirect && read->fence != written->fence) {
         fprintf(stderr, "no fence for the parameters: step %u\n", i);
         exit(1);
      }
   }
   pipe->flush(pipe, NULL, 0);
}

int
main(void)
{
   int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   CHECK(fd >= 0);
   struct pipe_screen *screen = nouveau_drm_screen_create(fd);
   CHECK(screen);
   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
   CHECK(pipe);

   const uint32_t grid[4] = { 1, 1, 1 };
   struct pipe_resource *params =
      pipe_buffer_create_with_data(pipe, PIPE_BIND_COMMAND_ARGS_BUFFER,
                                   PIPE_USAGE_DEFAULT, sizeof(grid), grid);
   struct pipe_resource *ssbo =
      pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT,
                         BUFFER_SIZE);
   CHECK(params && ssbo);
   void *cs = create_shader(pipe);
   CHECK(cs);

   const struct pipe_shader_buffer sb = {
      .buffer = ssbo,
      .buffer_size = BUFFER_SIZE,
   };
   pipe->bind_compute_state(pipe, cs);
   pipe->set_shader_buffers(pipe, MESA_SHADER_COMPUTE, 0, 1, &sb, 1);

   test(pipe, ssbo, params, false, false);
   test(pipe, ssbo, params, true, false);
   test(pipe, ssbo, params, true, true);

   pipe->set_shader_buffers(pipe, MESA_SHADER_COMPUTE, 0, 1, NULL, 0);
   pipe->bind_compute_state(pipe, NULL);
   pipe->delete_compute_state(pipe, cs);
   pipe_resource_reference(&params, NULL);
   pipe_resource_reference(&ssbo, NULL);
   pipe->destroy(pipe);
   screen->destroy(screen);
   close(fd);
   return 0;
}
