/*
 * Copyright © 2014-2018 NVIDIA Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>

#include <sys/stat.h>

#include "drm-uapi/drm_fourcc.h"
#include "drm-uapi/tegra_drm.h"
#include <xf86drm.h>

#include "loader/loader.h"
#include "pipe/p_state.h"
#include "util/u_debug.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"

#include "frontend/drm_driver.h"

#include "nouveau/drm/nouveau_drm_public.h"

#include "tegra_context.h"
#include "tegra_resource.h"
#include "tegra_screen.h"

/* GEM PRIME imports deduplicate handles but do not reference-count them.
 * Track wrapper ownership under one lock, including the import itself, so
 * concurrent imports cannot race the final close of an existing handle.
 */
struct tegra_scanout_handle {
   uint32_t handle;
   unsigned references;
   struct tegra_scanout_handle *next;
};

static int
tegra_scanout_import_locked(struct tegra_screen *screen, int fd,
                            uint32_t *handle)
{
   struct tegra_scanout_handle *pending = calloc(1, sizeof(*pending));
   if (!pending)
      return -ENOMEM;

   int err = drmPrimeFDToHandle(screen->fd, fd, handle);
   if (err < 0) {
      err = -errno;
      free(pending);
      return err;
   }
   for (struct tegra_scanout_handle *entry = screen->scanout_handles;
        entry; entry = entry->next) {
      if (entry->handle == *handle) {
         entry->references++;
         free(pending);
         return 0;
      }
   }
   pending->handle = *handle;
   pending->references = 1;
   pending->next = screen->scanout_handles;
   screen->scanout_handles = pending;
   return 0;
}

static int
tegra_scanout_import(struct tegra_screen *screen, int fd, uint32_t *handle)
{
   simple_mtx_lock(&screen->scanout_lock);
   int err = tegra_scanout_import_locked(screen, fd, handle);
   simple_mtx_unlock(&screen->scanout_lock);
   return err;
}

static void
tegra_scanout_release(struct tegra_screen *screen, uint32_t handle)
{
   if (!handle)
      return;
   simple_mtx_lock(&screen->scanout_lock);
   struct tegra_scanout_handle **link = &screen->scanout_handles;
   while (*link) {
      struct tegra_scanout_handle *entry = *link;
      if (entry->handle == handle) {
         if (--entry->references == 0) {
            drmCloseBufferHandle(screen->fd, handle);
            *link = entry->next;
            free(entry);
         }
         break;
      }
      link = &entry->next;
   }
   simple_mtx_unlock(&screen->scanout_lock);
}

static void tegra_screen_destroy(struct pipe_screen *pscreen)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   assert(screen->scanout_handles == NULL);
   simple_mtx_destroy(&screen->scanout_lock);
   screen->gpu->destroy(screen->gpu);
   free(pscreen);
}

static const char *
tegra_screen_get_name(struct pipe_screen *pscreen)
{
   return "tegra";
}

static const char *
tegra_screen_get_vendor(struct pipe_screen *pscreen)
{
   return "NVIDIA";
}

static const char *
tegra_screen_get_device_vendor(struct pipe_screen *pscreen)
{
   return "NVIDIA";
}

static int
tegra_screen_get_video_param(struct pipe_screen *pscreen,
                             enum pipe_video_profile profile,
                             enum pipe_video_entrypoint entrypoint,
                             enum pipe_video_cap param)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->get_video_param(screen->gpu, profile, entrypoint,
                                       param);
}

static uint64_t
tegra_screen_get_timestamp(struct pipe_screen *pscreen)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->get_timestamp(screen->gpu);
}

static bool
tegra_screen_is_format_supported(struct pipe_screen *pscreen,
                                 enum pipe_format format,
                                 enum pipe_texture_target target,
                                 unsigned sample_count,
                                 unsigned storage_sample_count,
                                 unsigned usage)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->is_format_supported(screen->gpu, format, target,
                                           sample_count, storage_sample_count,
                                           usage);
}

static bool
tegra_screen_is_video_format_supported(struct pipe_screen *pscreen,
                                       enum pipe_format format,
                                       enum pipe_video_profile profile,
                                       enum pipe_video_entrypoint entrypoint)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->is_video_format_supported(screen->gpu, format, profile,
                                                 entrypoint);
}

static bool
tegra_screen_can_create_resource(struct pipe_screen *pscreen,
                                 const struct pipe_resource *template)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->can_create_resource(screen->gpu, template);
}

static int tegra_screen_import_resource(struct tegra_screen *screen,
                                        struct tegra_resource *resource)
{
   struct winsys_handle handle;
   bool status;
   int fd, err;

   memset(&handle, 0, sizeof(handle));
   handle.modifier = DRM_FORMAT_MOD_INVALID;
   handle.type = WINSYS_HANDLE_TYPE_FD;

   status = screen->gpu->resource_get_handle(screen->gpu, NULL, resource->gpu,
                                             &handle, 0);
   if (!status)
      return -EINVAL;

   assert(handle.modifier != DRM_FORMAT_MOD_INVALID);

   if (handle.modifier == DRM_FORMAT_MOD_INVALID) {
      close(handle.handle);
      return -EINVAL;
   }

   resource->modifier = handle.modifier;
   resource->stride = handle.stride;
   resource->offset = handle.offset;
   fd = handle.handle;

   err = tegra_scanout_import(screen, fd, &resource->handle);

   close(fd);

   return err;
}

static struct pipe_resource *
tegra_screen_resource_create(struct pipe_screen *pscreen,
                             const struct pipe_resource *template)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);
   struct tegra_resource *resource;
   int err;

   resource = calloc(1, sizeof(*resource));
   if (!resource)
      return NULL;

   /*
    * Applications that create scanout resources without modifiers are very
    * unlikely to support modifiers at all. In that case the resources need
    * to be created with a pitch-linear layout so that they can be properly
    * shared with scanout hardware.
    *
    * Technically it is possible for applications to create resources without
    * specifying a modifier but still query the modifier associated with the
    * resource (e.g. using gbm_bo_get_modifier()) before handing it to the
    * framebuffer creation API (such as the DRM_IOCTL_MODE_ADDFB2 IOCTL).
    *
    * The GPU can't use a depth buffer together with a linear color buffer, so
    * let it pick a block-linear layout if the importer can deal with that. It
    * has to be one with a modifier: the display can't read compressed images.
    */
   if (template->bind & PIPE_BIND_SCANOUT) {
      const uint64_t modifier = (template->bind & PIPE_BIND_IMPLICIT_LAYOUT) ?
                                DRM_FORMAT_MOD_INVALID : DRM_FORMAT_MOD_LINEAR;

      resource->gpu =
         screen->gpu->resource_create_with_modifiers(screen->gpu, template,
                                                     &modifier, 1);
   } else {
      /*
       * Don't pass DRM_FORMAT_MOD_INVALID as a modifier instead. The GPU
       * driver then picks one, but these can only describe uncompressed 2D
       * images without mipmaps.
       */
      resource->gpu = screen->gpu->resource_create(screen->gpu, template);
   }
   if (!resource->gpu)
      goto free;

   /* import scanout buffers for display */
   if (template->bind & PIPE_BIND_SCANOUT) {
      err = tegra_screen_import_resource(screen, resource);
      if (err < 0)
         goto destroy;
   }

   memcpy(&resource->base, resource->gpu, sizeof(*resource->gpu));
   pipe_reference_init(&resource->base.reference, 1);
   resource->base.screen = &screen->base;

   /* use private reference count for wrapped resources */
   resource->gpu->reference.count += 100000000;
   resource->refcount = 100000000;

   return &resource->base;

destroy:
   screen->gpu->resource_destroy(screen->gpu, resource->gpu);
free:
   free(resource);
   return NULL;
}

/* XXX */
static struct pipe_resource *
tegra_screen_resource_create_front(struct pipe_screen *pscreen,
                                   const struct pipe_resource *template,
                                   const void *map_front_private)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);
   struct pipe_resource *resource;

   resource = screen->gpu->resource_create_front(screen->gpu, template,
                                                 map_front_private);
   if (resource)
      resource->screen = pscreen;

   return resource;
}

static struct pipe_resource *
tegra_screen_resource_from_handle(struct pipe_screen *pscreen,
                                  const struct pipe_resource *template,
                                  struct winsys_handle *handle,
                                  unsigned usage)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);
   struct tegra_resource *resource;
   struct pipe_resource tmpl = *template;

   resource = calloc(1, sizeof(*resource));
   if (!resource)
      return NULL;

   /*
    * Multi-planar imports chain the planes through template->next, and the
    * new resource takes over the reference to the next plane. Keep that link
    * on the wrapper only: if the GPU resource had a copy of it as well, the
    * next plane would be released twice when the image is destroyed.
    */
   tmpl.next = NULL;

   resource->gpu = screen->gpu->resource_from_handle(screen->gpu, &tmpl,
                                                     handle, usage);
   if (!resource->gpu) {
      free(resource);
      return NULL;
   }

   /*
    * Scanout import wrappers need a handle in the Tegra DRM device, not only
    * in the Nouveau render node.  Import an FD-backed scanout buffer early so
    * resource_get_handle(WINSYS_HANDLE_TYPE_KMS) does not return a zero handle.
    */
   if ((template->bind & PIPE_BIND_SCANOUT) &&
       handle->type == WINSYS_HANDLE_TYPE_FD) {
      int err = tegra_scanout_import(screen, (int)handle->handle,
                                     &resource->handle);

      if (err < 0) {
         screen->gpu->resource_destroy(screen->gpu, resource->gpu);
         free(resource);
         return NULL;
      }
      resource->modifier = handle->modifier;
      resource->stride = handle->stride;
      resource->offset = handle->offset;
   }

   memcpy(&resource->base, resource->gpu, sizeof(*resource->gpu));
   pipe_reference_init(&resource->base.reference, 1);
   resource->base.screen = &screen->base;
   resource->base.next = template->next;

   return &resource->base;
}

/* XXX */
static struct pipe_resource *
tegra_screen_resource_from_user_memory(struct pipe_screen *pscreen,
                                       const struct pipe_resource *template,
                                       void *buffer)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);
   struct pipe_resource *resource;

   resource = screen->gpu->resource_from_user_memory(screen->gpu, template,
                                                     buffer);
   if (resource)
      resource->screen = pscreen;

   return resource;
}

static bool
tegra_resource_get_kms_handle(struct tegra_screen *screen,
                              struct tegra_context *context,
                              struct tegra_resource *resource,
                              struct winsys_handle *handle,
                              unsigned usage)
{
   if (!resource->handle) {
      struct winsys_handle fd_handle;

      memset(&fd_handle, 0, sizeof(fd_handle));
      fd_handle.type = WINSYS_HANDLE_TYPE_FD;
      if (!screen->gpu->resource_get_handle(screen->gpu,
                                            context ? context->gpu : NULL,
                                            resource->gpu, &fd_handle, usage))
         return false;

      simple_mtx_lock(&screen->scanout_lock);
      if (!resource->handle) {
         uint32_t new_handle = 0;
         int err = tegra_scanout_import_locked(screen, (int)fd_handle.handle,
                                               &new_handle);
         if (err < 0) {
            simple_mtx_unlock(&screen->scanout_lock);
            close(fd_handle.handle);
            return false;
         }
         resource->handle = new_handle;
         resource->modifier = fd_handle.modifier;
         resource->stride = fd_handle.stride;
         resource->offset = fd_handle.offset;
      }
      simple_mtx_unlock(&screen->scanout_lock);
      close(fd_handle.handle);
   }

   handle->modifier = resource->modifier;
   handle->handle = resource->handle;
   handle->stride = resource->stride;
   handle->offset = resource->offset;
   return true;
}

static bool
tegra_screen_resource_get_handle(struct pipe_screen *pscreen,
                                 struct pipe_context *pcontext,
                                 struct pipe_resource *presource,
                                 struct winsys_handle *handle,
                                 unsigned usage)
{
   struct tegra_resource *resource = to_tegra_resource(presource);
   struct tegra_context *context = to_tegra_context(pcontext);
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   /*
    * KMS handles must belong to the Tegra DRM device (screen->fd), including
    * imported dma-bufs and resources allocated without PIPE_BIND_SCANOUT.
    * Import lazily if the handle was not created together with the resource.
    */
   if (handle->type == WINSYS_HANDLE_TYPE_KMS &&
       presource->target != PIPE_BUFFER &&
       tegra_resource_get_kms_handle(screen, context, resource, handle, usage))
      return true;

   return screen->gpu->resource_get_handle(screen->gpu,
                                           context ? context->gpu : NULL,
                                           resource->gpu, handle, usage);
}

/*
 * Answer questions about the layout without importing the resource into the
 * Tegra DRM device like tegra_screen_resource_get_handle() does. That's slower,
 * and the kernel stops caching a buffer in the GPU's L2 when it's imported.
 */
static bool
tegra_screen_resource_get_param(struct pipe_screen *pscreen,
                                struct pipe_context *pcontext,
                                struct pipe_resource *presource,
                                unsigned plane,
                                unsigned layer,
                                unsigned level,
                                enum pipe_resource_param param,
                                unsigned handle_usage,
                                uint64_t *value)
{
   struct tegra_resource *resource = to_tegra_resource(presource);
   struct tegra_context *context = to_tegra_context(pcontext);
   struct tegra_screen *screen = to_tegra_screen(pscreen);
   struct winsys_handle handle;

   if (presource->target == PIPE_BUFFER || presource->next || plane || layer ||
       level)
      return false;

   if (param != PIPE_RESOURCE_PARAM_STRIDE &&
       param != PIPE_RESOURCE_PARAM_OFFSET &&
       param != PIPE_RESOURCE_PARAM_MODIFIER)
      return false;

   memset(&handle, 0, sizeof(handle));
   handle.type = WINSYS_HANDLE_TYPE_KMS;
   handle.modifier = DRM_FORMAT_MOD_INVALID;

   if (resource->handle) {
      handle.stride = resource->stride;
      handle.offset = resource->offset;
      handle.modifier = resource->modifier;
   } else if (!screen->gpu->resource_get_handle(screen->gpu,
                                                context ? context->gpu : NULL,
                                                resource->gpu, &handle,
                                                handle_usage)) {
      return false;
   }

   if (param == PIPE_RESOURCE_PARAM_STRIDE)
      *value = handle.stride;
   else if (param == PIPE_RESOURCE_PARAM_OFFSET)
      *value = handle.offset;
   else
      *value = handle.modifier;

   return true;
}

static void
tegra_screen_resource_destroy(struct pipe_screen *pscreen,
                              struct pipe_resource *presource)
{
   struct tegra_resource *resource = to_tegra_resource(presource);

   /* Release the Tegra import as well as the Nouveau resource. */
   tegra_scanout_release(to_tegra_screen(pscreen), resource->handle);

   /* adjust private reference count */
   p_atomic_add(&resource->gpu->reference.count, -resource->refcount);
   pipe_resource_reference(&resource->gpu, NULL);
   free(resource);
}

static void
tegra_screen_flush_frontbuffer(struct pipe_screen *pscreen,
                               struct pipe_context *pcontext,
                               struct pipe_resource *resource,
                               unsigned int level,
                               unsigned int layer,
                               void *winsys_drawable_handle,
                               unsigned nboxes,
                               struct pipe_box *box)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);
   struct tegra_context *context = to_tegra_context(pcontext);

   /* TODO: maybe rejigger for damage regions */
   screen->gpu->flush_frontbuffer(screen->gpu,
                                  context ? context->gpu : NULL,
                                  resource, level, layer,
                                  winsys_drawable_handle, nboxes, box);
}

static void
tegra_screen_fence_reference(struct pipe_screen *pscreen,
                             struct pipe_fence_handle **ptr,
                             struct pipe_fence_handle *fence)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   screen->gpu->fence_reference(screen->gpu, ptr, fence);
}

static bool
tegra_screen_fence_finish(struct pipe_screen *pscreen,
                          struct pipe_context *pcontext,
                          struct pipe_fence_handle *fence,
                          uint64_t timeout)
{
   struct tegra_context *context = to_tegra_context(pcontext);
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->fence_finish(screen->gpu,
                                    context ? context->gpu : NULL,
                                    fence, timeout);
}

static int
tegra_screen_fence_get_fd(struct pipe_screen *pscreen,
                          struct pipe_fence_handle *fence)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->fence_get_fd(screen->gpu, fence);
}

static int
tegra_screen_get_driver_query_info(struct pipe_screen *pscreen,
                                   unsigned int index,
                                   struct pipe_driver_query_info *info)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->get_driver_query_info(screen->gpu, index, info);
}

static int
tegra_screen_get_driver_query_group_info(struct pipe_screen *pscreen,
                                         unsigned int index,
                                         struct pipe_driver_query_group_info *info)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->get_driver_query_group_info(screen->gpu, index, info);
}

static void
tegra_screen_query_memory_info(struct pipe_screen *pscreen,
                               struct pipe_memory_info *info)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   screen->gpu->query_memory_info(screen->gpu, info);
}

static struct disk_cache *
tegra_screen_get_disk_shader_cache(struct pipe_screen *pscreen)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->get_disk_shader_cache(screen->gpu);
}

static void
tegra_screen_set_max_shader_compiler_threads(struct pipe_screen *pscreen,
                                             unsigned max_threads)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   screen->gpu->set_max_shader_compiler_threads(screen->gpu, max_threads);
}

static bool
tegra_screen_is_parallel_shader_compilation_finished(struct pipe_screen *pscreen,
                                                     void *shader,
                                                     mesa_shader_stage stage)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->is_parallel_shader_compilation_finished(screen->gpu,
                                                               shader, stage);
}

static struct pipe_resource *
tegra_screen_resource_create_with_modifiers(struct pipe_screen *pscreen,
                                            const struct pipe_resource *template,
                                            const uint64_t *modifiers,
                                            int count)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);
   struct pipe_resource tmpl = *template;
   struct tegra_resource *resource;
   int err;

   resource = calloc(1, sizeof(*resource));
   if (!resource)
      return NULL;

   /*
    * Assume that resources created with modifiers will always be used for
    * scanout. This is necessary because some of the APIs that are used to
    * create resources with modifiers (e.g. gbm_bo_create_with_modifiers())
    * can't pass along usage information. Adding that capability might be
    * worth adding to remove this ambiguity. Not all future use-cases that
    * involve modifiers may always be targetting scanout hardware.
    */
   tmpl.bind |= PIPE_BIND_SCANOUT;

   resource->gpu = screen->gpu->resource_create_with_modifiers(screen->gpu,
                                                               &tmpl,
                                                               modifiers,
                                                               count);
   if (!resource->gpu)
      goto free;

   err = tegra_screen_import_resource(screen, resource);
   if (err < 0)
      goto destroy;

   memcpy(&resource->base, resource->gpu, sizeof(*resource->gpu));
   pipe_reference_init(&resource->base.reference, 1);
   resource->base.screen = &screen->base;

   return &resource->base;

destroy:
   screen->gpu->resource_destroy(screen->gpu, resource->gpu);
free:
   free(resource);
   return NULL;
}

static void tegra_screen_query_dmabuf_modifiers(struct pipe_screen *pscreen,
                                                enum pipe_format format,
                                                int max, uint64_t *modifiers,
                                                unsigned int *external_only,
                                                int *count)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   screen->gpu->query_dmabuf_modifiers(screen->gpu, format, max, modifiers,
                                       external_only, count);
}

static bool
tegra_screen_is_dmabuf_modifier_supported(struct pipe_screen *pscreen,
                                          uint64_t modifier,
                                          enum pipe_format format,
                                          bool *external_only)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->is_dmabuf_modifier_supported(screen->gpu, modifier,
                                                    format, external_only);
}

static unsigned int
tegra_screen_get_dmabuf_modifier_planes(struct pipe_screen *pscreen,
                                        uint64_t modifier,
                                        enum pipe_format format)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->gpu->get_dmabuf_modifier_planes ?
      screen->gpu->get_dmabuf_modifier_planes(screen->gpu, modifier, format) :
      util_format_get_num_planes(format);
}

static int
tegra_screen_get_fd(struct pipe_screen *pscreen)
{
   struct tegra_screen *screen = to_tegra_screen(pscreen);

   return screen->fd;
}

struct pipe_screen *
tegra_screen_create(int fd)
{
   struct tegra_screen *screen;
   const char * const drivers[] = {"nouveau"};

   screen = calloc(1, sizeof(*screen));
   if (!screen)
      return NULL;

   screen->fd = fd;

   screen->gpu_fd =
      loader_open_render_node_platform_device(drivers, ARRAY_SIZE(drivers));
   if (screen->gpu_fd < 0) {
      if (errno != ENOENT)
         fprintf(stderr, "failed to open GPU device: %s\n", strerror(errno));

      free(screen);
      return NULL;
   }

   screen->gpu = nouveau_drm_screen_create(screen->gpu_fd);
   if (!screen->gpu) {
      fprintf(stderr, "failed to create GPU screen\n");
      close(screen->gpu_fd);
      free(screen);
      return NULL;
   }

   simple_mtx_init(&screen->scanout_lock, mtx_plain);

   screen->base.destroy = tegra_screen_destroy;
   screen->base.get_name = tegra_screen_get_name;
   screen->base.get_vendor = tegra_screen_get_vendor;
   screen->base.get_device_vendor = tegra_screen_get_device_vendor;
   screen->base.get_screen_fd = tegra_screen_get_fd;
   screen->base.get_video_param = tegra_screen_get_video_param;
   screen->base.get_timestamp = tegra_screen_get_timestamp;
   screen->base.context_create = tegra_screen_context_create;
   screen->base.is_format_supported = tegra_screen_is_format_supported;
   screen->base.is_video_format_supported = tegra_screen_is_video_format_supported;

   /* allow fallback implementation if GPU driver doesn't implement it */
   if (screen->gpu->can_create_resource)
      screen->base.can_create_resource = tegra_screen_can_create_resource;

   screen->base.resource_create = tegra_screen_resource_create;
   screen->base.resource_create_front = tegra_screen_resource_create_front;
   screen->base.resource_from_handle = tegra_screen_resource_from_handle;
   screen->base.resource_from_user_memory = tegra_screen_resource_from_user_memory;
   screen->base.resource_get_handle = tegra_screen_resource_get_handle;
   screen->base.resource_get_param = tegra_screen_resource_get_param;
   screen->base.resource_destroy = tegra_screen_resource_destroy;

   screen->base.flush_frontbuffer = tegra_screen_flush_frontbuffer;
   screen->base.fence_reference = tegra_screen_fence_reference;
   screen->base.fence_finish = tegra_screen_fence_finish;
   if (screen->gpu->fence_get_fd)
      screen->base.fence_get_fd = tegra_screen_fence_get_fd;

   screen->base.get_driver_query_info = tegra_screen_get_driver_query_info;
   screen->base.get_driver_query_group_info = tegra_screen_get_driver_query_group_info;
   screen->base.query_memory_info = tegra_screen_query_memory_info;

   screen->base.get_disk_shader_cache = tegra_screen_get_disk_shader_cache;
   if (screen->gpu->set_max_shader_compiler_threads)
      screen->base.set_max_shader_compiler_threads =
         tegra_screen_set_max_shader_compiler_threads;
   if (screen->gpu->is_parallel_shader_compilation_finished)
      screen->base.is_parallel_shader_compilation_finished =
         tegra_screen_is_parallel_shader_compilation_finished;

   screen->base.resource_create_with_modifiers = tegra_screen_resource_create_with_modifiers;
   screen->base.query_dmabuf_modifiers = tegra_screen_query_dmabuf_modifiers;
   screen->base.is_dmabuf_modifier_supported = tegra_screen_is_dmabuf_modifier_supported;
   screen->base.get_dmabuf_modifier_planes = tegra_screen_get_dmabuf_modifier_planes;

   memcpy((void *)&screen->base.caps, &screen->gpu->caps, sizeof(screen->base.caps));
   /* the resources that are created from these aren't wrapped */
   ((struct pipe_caps *)&screen->base.caps)->memobj = false;
   memcpy((void *)screen->base.shader_caps, screen->gpu->shader_caps, sizeof(screen->base.shader_caps));
   memcpy((void *)&screen->base.compute_caps, &screen->gpu->compute_caps, sizeof(screen->base.compute_caps));
   memcpy((void *)&screen->base.nir_options, &screen->gpu->nir_options, sizeof(screen->base.nir_options));

   return &screen->base;
}
