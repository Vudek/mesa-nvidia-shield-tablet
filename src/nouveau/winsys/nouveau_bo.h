#ifndef NOUVEAU_BO
#define NOUVEAU_BO 1

#include "nouveau_private.h"

#include "nouveau_device.h"

#include <sys/mman.h>

/* Local experimental UAPI mirrors the SHIELD Tablet range/pin kernel patch.
 * Keep this in the winsys header until the pinned libdrm gains the ioctls.
 */
#ifndef DRM_NOUVEAU_GEM_CPU_PREP_RANGE
struct drm_nouveau_gem_cpu_prep_range {
   uint32_t handle;
   uint32_t flags;
   uint64_t offset;
   uint64_t size;
   uint32_t direction;
   uint32_t pad;
};

struct drm_nouveau_gem_cpu_fini_range {
   uint32_t handle;
   uint32_t flags;
   uint64_t offset;
   uint64_t size;
   uint32_t direction;
   uint32_t pad;
};

struct drm_nouveau_gem_pin {
   uint32_t handle;
   uint32_t flags;
   uint64_t atom_size;
   uint64_t budget;
};

#define DMA_TO_DEVICE_RANGE                  0
#define DMA_FROM_DEVICE_RANGE                1
#define DMA_BIDIRECTIONAL_RANGE              2
#define NOUVEAU_GEM_CPU_PREP_RANGE_SYNC      (1ULL << 8)
#define NOUVEAU_GEM_CPU_FINI_RANGE_SYNC      (1ULL << 9)
#define NOUVEAU_GEM_PIN_BUDGET               (64ULL * 1024 * 1024)
#define DRM_NOUVEAU_GEM_CPU_PREP_RANGE       0x46
#define DRM_NOUVEAU_GEM_CPU_FINI_RANGE       0x47
#define DRM_NOUVEAU_GEM_PIN                  0x48
#define DRM_IOCTL_NOUVEAU_GEM_CPU_PREP_RANGE \
   DRM_IOW(DRM_COMMAND_BASE + DRM_NOUVEAU_GEM_CPU_PREP_RANGE, \
           struct drm_nouveau_gem_cpu_prep_range)
#define DRM_IOCTL_NOUVEAU_GEM_CPU_FINI_RANGE \
   DRM_IOW(DRM_COMMAND_BASE + DRM_NOUVEAU_GEM_CPU_FINI_RANGE, \
           struct drm_nouveau_gem_cpu_fini_range)
#define DRM_IOCTL_NOUVEAU_GEM_PIN \
   DRM_IOWR(DRM_COMMAND_BASE + DRM_NOUVEAU_GEM_PIN, struct drm_nouveau_gem_pin)
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum nouveau_ws_bo_flags {
   /* vram or gart depending on GPU */
   NOUVEAU_WS_BO_VRAM  = 1 << 0,
   NOUVEAU_WS_BO_GART  = 1 << 1,
   NOUVEAU_WS_BO_MAP   = 1 << 2,
   NOUVEAU_WS_BO_NO_SHARE = 1 << 3,
   NOUVEAU_WS_BO_COHERENT = 1 << 4,
};

enum nouveau_ws_bo_map_flags {
   NOUVEAU_WS_BO_RD   = 1 << 0,
   NOUVEAU_WS_BO_WR   = 1 << 1,
   NOUVEAU_WS_BO_RDWR = NOUVEAU_WS_BO_RD | NOUVEAU_WS_BO_WR,
};

struct nouveau_ws_bo {
   struct nouveau_ws_device *dev;
   uint64_t size;
   uint64_t map_handle;
   uint32_t handle;
   enum nouveau_ws_bo_flags flags;
   uint32_t refcnt;
   uint8_t pte_kind;
   bool user_pinned;
   uint32_t pin_atom_size_B;
};

void nouveau_ws_bo_bind_vma(struct nouveau_ws_device *dev,
                            struct nouveau_ws_bo *bo,
                            uint64_t addr,
                            uint64_t range,
                            uint64_t bo_offset,
                            uint32_t pte_kind);
void nouveau_ws_bo_unbind_vma(struct nouveau_ws_device *dev,
                              uint64_t offset, uint64_t range);

struct nouveau_ws_bo *nouveau_ws_bo_new(struct nouveau_ws_device *,
                                        uint64_t size, uint64_t align,
                                        enum nouveau_ws_bo_flags);
struct nouveau_ws_bo *nouveau_ws_bo_new_mapped(struct nouveau_ws_device *,
                                               uint64_t size, uint64_t align,
                                               enum nouveau_ws_bo_flags,
                                               enum nouveau_ws_bo_map_flags map_flags,
                                               void **map_out);
struct nouveau_ws_bo *nouveau_ws_bo_new_tiled(struct nouveau_ws_device *,
                                              uint64_t size, uint64_t align,
                                              uint8_t pte_kind,
                                              uint16_t tile_mode,
                                              enum nouveau_ws_bo_flags);
struct nouveau_ws_bo *nouveau_ws_bo_from_dma_buf(struct nouveau_ws_device *,
                                                 int fd);
void nouveau_ws_bo_destroy(struct nouveau_ws_bo *);
void *nouveau_ws_bo_map(struct nouveau_ws_bo *,
                        enum nouveau_ws_bo_map_flags);
void nouveau_ws_bo_unmap(struct nouveau_ws_bo *bo, void *ptr);
bool nouveau_ws_bo_wait(struct nouveau_ws_bo *, enum nouveau_ws_bo_map_flags flags);
int nouveau_ws_bo_dma_buf(struct nouveau_ws_bo *, int *fd);
int nouveau_ws_bo_pin(struct nouveau_ws_bo *bo);
int nouveau_ws_bo_sync_range(struct nouveau_ws_bo *bo, uint64_t offset,
                             uint64_t size, bool to_gpu);

static inline void
nouveau_ws_bo_ref(struct nouveau_ws_bo *bo)
{
   bo->refcnt++;
}

#ifdef __cplusplus
}
#endif

#endif
