/*
 * SPDX-License-Identifier: MIT
 *
 * Compiles integer multiplications with all kinds of constants. The compiler
 * replaces many of them with shifts and additions, and must not use the
 * multiplication after that. Deleted instructions stay in the memory pool of
 * the compiler, so only the vptr check of UBSan can see it: use
 * -Db_sanitize=undefined, and with Clang also -Dcpp_args=-fsanitize=vptr, as
 * -fsanitize=undefined doesn't include it since Clang 21.
 *
 * It runs with the simulated GPU of drm-shim, which doesn't run the shader.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "compiler/nir/nir_builder.h"

#include "nouveau_drm_public.h"
#include "nvc0/nvc0_context.h"

#define CHECK(x) do { \
   if (!(x)) { \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x); \
      exit(1); \
   } \
} while (0)

static void
compile(struct pipe_context *pipe, int factor, bool add)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE, pipe->screen->nir_options[MESA_SHADER_COMPUTE],
      "multiply");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 1;

   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *in = nir_load_ssbo(&b, 2, 32, zero, zero, .align_mul = 8);
   nir_def *res = nir_imul(&b, nir_channel(&b, in, 0), nir_imm_int(&b, factor));
   if (add)
      res = nir_iadd(&b, res, nir_channel(&b, in, 1));
   nir_store_ssbo(&b, res, zero, zero, .align_mul = 8);

   const struct pipe_compute_state cs = {
      .ir_type = PIPE_SHADER_IR_NIR,
      .prog = b.shader,
   };
   void *state = pipe->create_compute_state(pipe, &cs);
   CHECK(state);
   struct nvc0_program *prog = state;
   nvc0_program_wait(prog);
   CHECK(prog->translated);
   CHECK(prog->code_size);
   pipe->delete_compute_state(pipe, state);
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

   for (int add = 0; add <= 1; add++) {
      for (unsigned shift = 1; shift < 31; shift++) {
         for (int d = -1; d <= 1; d++)
            compile(pipe, (1 << shift) + d, add);
      }
      compile(pipe, -5, add);
      compile(pipe, 1234567, add);
   }

   pipe->destroy(pipe);
   screen->destroy(screen);
   close(fd);
   return 0;
}
