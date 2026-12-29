/*
 * SPDX-License-Identifier: MIT
 *
 * glUniformSubroutinesuiv() in a display list must only read as many indices as
 * the application passes. Here, the page after them can't be read.
 *
 * It runs with the simulated GPU of drm-shim.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "main/context.h"
#include "dispatch.h"
#include "state_tracker/st_context.h"

#include "nouveau_drm_public.h"

#define CHECK(x) do { \
   if (!(x)) { \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x); \
      exit(1); \
   } \
} while (0)

int
main(void)
{
   int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   CHECK(fd >= 0);
   struct pipe_screen *screen = nouveau_drm_screen_create(fd);
   CHECK(screen);
   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
   CHECK(pipe);

   _mesa_initialize(NULL);

   const struct st_config_options options = {0};
   struct st_context *st = st_create_context(API_OPENGL_COMPAT, pipe, NULL, NULL,
                                             &options, false, false);
   CHECK(st);
   struct gl_context *ctx = st->ctx;
   CHECK(_mesa_make_current(ctx, NULL, NULL));

   const size_t page = sysconf(_SC_PAGESIZE);
   char *map = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   CHECK(map != MAP_FAILED);
   CHECK(mprotect(map + page, page, PROT_NONE) == 0);

   for (int count = 1; count <= 16; count++) {
      GLuint *indices = (GLuint *)(map + page) - count;
      memset(indices, 0, count * sizeof(*indices));

      CALL_NewList(ctx->Dispatch.Current, (1, GL_COMPILE));
      CALL_UniformSubroutinesuiv(ctx->Dispatch.Current,
                                 (GL_FRAGMENT_SHADER, count, indices));
      CALL_EndList(ctx->Dispatch.Current, ());
      CHECK(CALL_GetError(ctx->Dispatch.Current, ()) == GL_NO_ERROR);
      CHECK(CALL_IsList(ctx->Dispatch.Current, (1)));
   }
   CALL_DeleteLists(ctx->Dispatch.Current, (1, 1));

   munmap(map, 2 * page);
   st_destroy_context(st);
   screen->destroy(screen);
   close(fd);
   return 0;
}
