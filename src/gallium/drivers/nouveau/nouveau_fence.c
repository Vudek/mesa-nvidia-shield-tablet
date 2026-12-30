/*
 * Copyright 2010 Christoph Bumiller
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include "nouveau_screen.h"
#include "nouveau_context.h"
#include "nouveau_winsys.h"
#include "nouveau_fence.h"
#include "util/os_time.h"

#if DETECT_OS_POSIX
#include <sched.h>
#endif

static bool
_nouveau_fence_wait(struct nouveau_fence *fence, struct util_debug_callback *debug);

static bool
nouveau_fence_new_locked(struct nouveau_context *nv, struct nouveau_fence **fence)
{
   struct nouveau_fence_list *fence_list = &nv->screen->fence;
   struct nouveau_fence *new_fence;

   simple_mtx_assert_locked(&fence_list->lock);

   new_fence = CALLOC_STRUCT(nouveau_fence);
   if (!new_fence)
      return false;

   if (fence_list->bo_pool_count) {
      new_fence->bo = fence_list->bo_pool[--fence_list->bo_pool_count];
      fence_list->bo_pool[fence_list->bo_pool_count] = NULL;
   } else {
      int ret = nouveau_bo_new(nv->screen->device, NOUVEAU_BO_GART, 0x1000,
                               0x1000, NULL, &new_fence->bo);
      if (ret) {
         FREE(new_fence);
         return false;
      }
   }

   new_fence->screen = nv->screen;
   new_fence->context = nv;
   new_fence->ref = 1;
   list_inithead(&new_fence->work);

   *fence = new_fence;
   return true;
}

bool
nouveau_fence_new(struct nouveau_context *nv, struct nouveau_fence **fence)
{
   struct nouveau_fence_list *fence_list = &nv->screen->fence;
   bool ret;

   simple_mtx_lock(&fence_list->lock);
   ret = nouveau_fence_new_locked(nv, fence);
   simple_mtx_unlock(&fence_list->lock);
   return ret;
}

static void
nouveau_fence_bo_put_locked(struct nouveau_screen *screen,
                            struct nouveau_bo *bo)
{
   struct nouveau_fence_list *fence_list = &screen->fence;

   simple_mtx_assert_locked(&fence_list->lock);

   if (bo && fence_list->bo_pool_count < NOUVEAU_FENCE_BO_POOL_MAX) {
      fence_list->bo_pool[fence_list->bo_pool_count++] = bo;
      return;
   }
   nouveau_bo_ref(NULL, &bo);
}

void
nouveau_fence_list_drain(struct nouveau_screen *screen)
{
   struct nouveau_fence_list *fence_list = &screen->fence;
   struct nouveau_bo *bo[NOUVEAU_FENCE_BO_POOL_MAX];
   unsigned i, n;

   simple_mtx_lock(&fence_list->lock);
   n = fence_list->bo_pool_count;
   fence_list->bo_pool_count = 0;
   for (i = 0; i < n; ++i) {
      bo[i] = fence_list->bo_pool[i];
      fence_list->bo_pool[i] = NULL;
   }
   simple_mtx_unlock(&fence_list->lock);

   for (i = 0; i < n; ++i)
      nouveau_bo_ref(NULL, &bo[i]);
}

static void
nouveau_fence_trigger_work(struct nouveau_fence *fence)
{
   simple_mtx_assert_locked(&fence->screen->fence.lock);

   struct nouveau_fence_work *work, *tmp;

   LIST_FOR_EACH_ENTRY_SAFE(work, tmp, &fence->work, list) {
      work->func(work->data);
      list_del(&work->list);
      FREE(work);
   }
}

static void
_nouveau_fence_emit(struct nouveau_fence *fence)
{
   struct nouveau_screen *screen = fence->screen;
   struct nouveau_fence_list *fence_list = &screen->fence;

   simple_mtx_assert_locked(&fence_list->lock);

   assert(fence->state != NOUVEAU_FENCE_STATE_EMITTING);
   if (fence->state >= NOUVEAU_FENCE_STATE_EMITTED)
      return;

   /* set this now, so that if fence.emit triggers a flush we don't recurse */
   fence->state = NOUVEAU_FENCE_STATE_EMITTING;

   p_atomic_inc(&fence->ref);

   if (fence_list->tail)
      fence_list->tail->next = fence;
   else
      fence_list->head = fence;

   fence_list->tail = fence;

   fence_list->emit(&fence->context->pipe, &fence->sequence, fence->bo);

   assert(fence->state == NOUVEAU_FENCE_STATE_EMITTING);
   fence->state = NOUVEAU_FENCE_STATE_EMITTED;
}

static void
nouveau_fence_del(struct nouveau_fence *fence)
{
   struct nouveau_fence *it;
   struct nouveau_fence_list *fence_list = &fence->screen->fence;

   simple_mtx_assert_locked(&fence_list->lock);

   if (fence->state == NOUVEAU_FENCE_STATE_EMITTED ||
       fence->state == NOUVEAU_FENCE_STATE_FLUSHED) {
      if (fence == fence_list->head) {
         fence_list->head = fence->next;
         if (!fence_list->head)
            fence_list->tail = NULL;
      } else {
         for (it = fence_list->head; it && it->next != fence; it = it->next);
         it->next = fence->next;
         if (fence_list->tail == fence)
            fence_list->tail = it;
      }
   }

   bool had_pending_work = !list_is_empty(&fence->work);
   if (had_pending_work) {
      debug_printf("WARNING: deleting fence with work still pending !\n");
      nouveau_fence_trigger_work(fence);
   }

   if (fence->bo) {
      if (fence->state == NOUVEAU_FENCE_STATE_SIGNALLED &&
          !had_pending_work && !fence->screen->disable_fences)
         nouveau_fence_bo_put_locked(fence->screen, fence->bo);
      else
         nouveau_bo_ref(NULL, &fence->bo);
      fence->bo = NULL;
   }
   FREE(fence);
}

void
nouveau_fence_cleanup(struct nouveau_context *nv)
{
   if (nv->fence) {
      struct nouveau_fence_list *fence_list = &nv->screen->fence;
      struct nouveau_fence *current = NULL;

      /* nouveau_fence_wait will create a new current fence, so wait on the
       * _current_ one, and remove both.
       */
      simple_mtx_lock(&fence_list->lock);
      _nouveau_fence_ref(nv->fence, &current);
      _nouveau_fence_wait(current, NULL);
      _nouveau_fence_ref(NULL, &current);
      _nouveau_fence_ref(NULL, &nv->fence);
      simple_mtx_unlock(&fence_list->lock);
   }
}

void
_nouveau_fence_update(struct nouveau_screen *screen,
                      struct nouveau_context *submitted)
{
   struct nouveau_fence *fence;
   struct nouveau_fence *next = NULL;
   struct nouveau_fence_list *fence_list = &screen->fence;
   u32 sequence = fence_list->update(&screen->base);

   simple_mtx_assert_locked(&fence_list->lock);

   /* Waiting for these fences doesn't have to submit anything anymore. */
   if (submitted) {
      for (fence = fence_list->head; fence; fence = fence->next)
         if (fence->context == submitted &&
             fence->state == NOUVEAU_FENCE_STATE_EMITTED)
            fence->state = NOUVEAU_FENCE_STATE_FLUSHED;
   }

   /* If running under drm-shim, let all fences be signalled so things run to
    * completion (avoids a hang at the end of shader-db).
    */
   if (unlikely(screen->disable_fences))
      sequence = screen->fence.sequence;

   if (fence_list->sequence_ack == sequence)
      return;
   fence_list->sequence_ack = sequence;

   for (fence = fence_list->head; fence; fence = next) {
      next = fence->next;
      sequence = fence->sequence;

      fence->state = NOUVEAU_FENCE_STATE_SIGNALLED;

      nouveau_fence_trigger_work(fence);
      _nouveau_fence_ref(NULL, &fence);

      if (sequence == fence_list->sequence_ack)
         break;
   }
   fence_list->head = next;
   if (!next)
      fence_list->tail = NULL;
}

#define NOUVEAU_FENCE_MAX_SPINS (1 << 31)

static bool
_nouveau_fence_signalled(struct nouveau_fence *fence)
{
   struct nouveau_screen *screen = fence->screen;

   simple_mtx_assert_locked(&screen->fence.lock);

   if (fence->state == NOUVEAU_FENCE_STATE_SIGNALLED)
      return true;

   if (fence->state >= NOUVEAU_FENCE_STATE_EMITTED)
      _nouveau_fence_update(screen, NULL);

   return fence->state == NOUVEAU_FENCE_STATE_SIGNALLED;
}

static bool
nouveau_fence_kick(struct nouveau_fence *fence)
{
   struct nouveau_context *context = fence->context;
   struct nouveau_screen *screen = fence->screen;
   struct nouveau_fence_list *fence_list = &screen->fence;
   bool current = !fence->sequence;

   simple_mtx_assert_locked(&fence_list->lock);

   /* wtf, someone is waiting on a fence in flush_notify handler? */
   assert(fence->state != NOUVEAU_FENCE_STATE_EMITTING);

   if (fence->state < NOUVEAU_FENCE_STATE_EMITTED) {
      if (PUSH_AVAIL(context->pushbuf) < 16)
         nouveau_pushbuf_space(context->pushbuf, 16, 0, 0);
      _nouveau_fence_emit(fence);
   }

   if (fence->state < NOUVEAU_FENCE_STATE_FLUSHED) {
      if (nouveau_pushbuf_kick(context->pushbuf))
         return false;
   }

   if (current) {
      if (!_nouveau_fence_next(fence->context))
         return false;
   }

   _nouveau_fence_update(screen, NULL);

   return true;
}

static bool
_nouveau_fence_wait(struct nouveau_fence *fence, struct util_debug_callback *debug)
{
   struct nouveau_screen *screen = fence->screen;
   struct nouveau_fence_list *fence_list = &screen->fence;
   int64_t start = 0;

   simple_mtx_assert_locked(&fence_list->lock);

   if (debug && debug->debug_message)
      start = os_time_get_nano();

   if (!nouveau_fence_kick(fence))
      return false;

   if (fence->state < NOUVEAU_FENCE_STATE_SIGNALLED) {
      NOUVEAU_DRV_STAT(screen, any_non_kernel_fence_sync_count, 1);
      struct nouveau_fence *ref = NULL;
      uint32_t writes;
      int ret = 0;

      /* Don't block other threads while the GPU is busy. They could drop the
       * last reference to the fence.
       */
      _nouveau_fence_ref(fence, &ref);
      if (nouveau_bo_wait_begin(fence->bo, NOUVEAU_BO_RDWR, screen->client, &writes)) {
         simple_mtx_unlock(&fence_list->lock);
         ret = nouveau_bo_wait_idle(fence->bo, NOUVEAU_BO_RDWR);
         simple_mtx_lock(&fence_list->lock);
         if (ret == 0)
            nouveau_bo_wait_end(fence->bo, writes);
      }
      if (ret) {
         debug_printf("Wait on fence %u (ack = %u, next = %u) errored with %s !\n",
                      fence->sequence,
                      fence_list->sequence_ack, fence_list->sequence, strerror(ret));
         _nouveau_fence_ref(NULL, &ref);
         return false;
      }

      _nouveau_fence_update(screen, NULL);
      const bool signalled = fence->state == NOUVEAU_FENCE_STATE_SIGNALLED;
      _nouveau_fence_ref(NULL, &ref);
      if (!signalled)
         return false;

      if (debug && debug->debug_message)
         util_debug_message(debug, PERF_INFO,
                            "stalled %.3f ms waiting for fence",
                            (os_time_get_nano() - start) / 1000000.f);
   }

   return true;
}

bool
_nouveau_fence_next(struct nouveau_context *nv)
{
   struct nouveau_fence_list *fence_list = &nv->screen->fence;

   simple_mtx_assert_locked(&fence_list->lock);

   if (nv->fence->state < NOUVEAU_FENCE_STATE_EMITTING) {
      if (p_atomic_read(&nv->fence->ref) > 1 || nv->fence->work_count)
         _nouveau_fence_emit(nv->fence);
      else
         return true;
   }

   _nouveau_fence_ref(NULL, &nv->fence);

   return nouveau_fence_new_locked(nv, &nv->fence);
}

void
nouveau_fence_unref_bo(void *data)
{
   struct nouveau_bo *bo = data;

   nouveau_bo_ref(NULL, &bo);
}

bool
nouveau_fence_work(struct nouveau_fence *fence,
                   void (*func)(void *), void *data)
{
   struct nouveau_fence_work *work;
   struct nouveau_screen *screen;

   if (!fence || fence->state == NOUVEAU_FENCE_STATE_SIGNALLED) {
      func(data);
      return true;
   }

   work = CALLOC_STRUCT(nouveau_fence_work);
   if (!work)
      return false;
   work->func = func;
   work->data = data;

   /* the fence might get deleted by fence_kick */
   screen = fence->screen;

   simple_mtx_lock(&screen->fence.lock);
   list_add(&work->list, &fence->work);
   /* If the context has a batch, its pushbuf can only be submitted with
    * batch_lock. nvc0_batch_prepare() and nouveau_transfer_write() do this. */
   if (++fence->work_count > NOUVEAU_FENCE_WORK_MAX &&
       (fence->state >= NOUVEAU_FENCE_STATE_FLUSHED ||
        !fence->context->batch_lock))
      nouveau_fence_kick(fence);
   simple_mtx_unlock(&screen->fence.lock);
   return true;
}

void
_nouveau_fence_ref(struct nouveau_fence *fence, struct nouveau_fence **ref)
{
   if (*ref == fence)
      return;

   if (fence)
      p_atomic_inc(&fence->ref);

   if (*ref) {
      simple_mtx_assert_locked(&(*ref)->screen->fence.lock);
      if (p_atomic_dec_zero(&(*ref)->ref))
         nouveau_fence_del(*ref);
   }

   *ref = fence;
}

void
nouveau_fence_ref(struct nouveau_fence *fence, struct nouveau_fence **ref,
                  struct nouveau_screen *screen)
{
   if (*ref == fence)
      return;

   simple_mtx_lock(&screen->fence.lock);
   _nouveau_fence_ref(fence, ref);
   simple_mtx_unlock(&screen->fence.lock);
}

/* Another thread can submit the batch, which replaces the current fence. So
 * nv->fence can't be used without batch_lock while there is a batch.
 */
void
nouveau_fence_ref_current(struct nouveau_context *nv, struct nouveau_fence **ref)
{
   simple_mtx_lock(&nv->screen->fence.lock);
   _nouveau_fence_ref(nv->fence, ref);
   simple_mtx_unlock(&nv->screen->fence.lock);
}

/* Submits the batch that the fence belongs to, if there is one. Waiting for the
 * fence would do this as well, but without batch_lock. So call this before
 * waiting for a fence without that lock.
 */
void
nouveau_fence_submit(struct nouveau_fence *fence)
{
   struct nouveau_screen *screen = fence->screen;

   /* Don't use fence->context here. Another thread can submit the fence and
    * destroy its context at any time. submit_fence() checks this again. */
   if (screen->submit_fence &&
       p_atomic_read(&fence->state) < NOUVEAU_FENCE_STATE_FLUSHED)
      screen->submit_fence(fence);
}

bool
nouveau_fence_wait(struct nouveau_fence *fence, struct util_debug_callback *debug)
{
   struct nouveau_screen *screen = fence->screen;
   simple_mtx_lock(&screen->fence.lock);
   bool res = _nouveau_fence_wait(fence, debug);
   simple_mtx_unlock(&screen->fence.lock);
   return res;
}

bool
nouveau_fence_next_if_current(struct nouveau_context *nv, struct nouveau_fence *fence)
{
   bool result = true;
   struct nouveau_screen *screen = fence->screen;
   simple_mtx_lock(&screen->fence.lock);
   if (nv->fence == fence)
      result = _nouveau_fence_next(nv);
   simple_mtx_unlock(&screen->fence.lock);
   return result;
}

bool
nouveau_fence_signalled(struct nouveau_fence *fence)
{
   struct nouveau_screen *screen = fence->screen;
   simple_mtx_lock(&screen->fence.lock);
   bool ret = _nouveau_fence_signalled(fence);
   simple_mtx_unlock(&screen->fence.lock);
   return ret;
}

/* The functions below are for the fences of resources. If a resource is shared
 * between contexts, another thread can replace its fence and free the old one
 * at any time. So only look at the fence with the lock, or with a reference.
 */

/* Returns a new reference to the fence, or NULL if there is none. */
struct nouveau_fence *
nouveau_fence_get(struct nouveau_screen *screen, struct nouveau_fence **fence)
{
   struct nouveau_fence *ref = NULL;

   if (p_atomic_read(fence)) {
      simple_mtx_lock(&screen->fence.lock);
      _nouveau_fence_ref(*fence, &ref);
      simple_mtx_unlock(&screen->fence.lock);
   }
   return ref;
}

bool
nouveau_fence_busy(struct nouveau_screen *screen, struct nouveau_fence **fence)
{
   bool busy = false;

   if (p_atomic_read(fence)) {
      simple_mtx_lock(&screen->fence.lock);
      busy = *fence && !_nouveau_fence_signalled(*fence);
      simple_mtx_unlock(&screen->fence.lock);
   }
   return busy;
}

/* Doesn't check if the GPU has reached the fence in the meantime. */
void
nouveau_fence_drop_signalled(struct nouveau_screen *screen,
                             struct nouveau_fence **fence)
{
   if (p_atomic_read(fence)) {
      simple_mtx_lock(&screen->fence.lock);
      if (*fence && (*fence)->state == NOUVEAU_FENCE_STATE_SIGNALLED)
         _nouveau_fence_ref(NULL, fence);
      simple_mtx_unlock(&screen->fence.lock);
   }
}
