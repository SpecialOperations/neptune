/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "npt_context.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/mman.h>
#endif

#include "npt_com.h"
#include "npt_d3dmetal_quirks.h"
#include "npt_dispatch.h"
#include "npt_event.h"
#include "npt_feedback.h"
#include "npt_heap12.h"
#include "npt_overrides.h"
#include "npt_profile.h"
#include "npt_resource.h"
#include "npt_queue.h"
#include "npt_ring.h"
#include "npt_shared.h"
#include "neptune-protocol/npt_protocol_host_dispatch.h"
#include "util/anon_file.h"
#include "util/os_file.h"
#define XXH_INLINE_ALL
#include "util/xxhash.h"

static uint32_t
hash_uint32(const void *key)
{
   return *(const uint32_t *)key;
}

static bool
equal_uint32(const void *a, const void *b)
{
   return *(const uint32_t *)a == *(const uint32_t *)b;
}

/* Pointer-based IDs share low zero-bits on aligned objects; XXH32
 * spreads them uniformly. */
static uint32_t
hash_uint64(const void *key)
{
   return XXH32(key, sizeof(uint64_t), 0);
}

static bool
equal_uint64(const void *a, const void *b)
{
   return *(const uint64_t *)a == *(const uint64_t *)b;
}

static void
npt_context_ring_monitor_fini(struct npt_context *ctx);

static void
npt_resource_release_backing(struct npt_resource *res)
{
   switch (res->fd_type) {
   case VIRGL_RESOURCE_FD_SHM:
      if (res->u.data && !res->iov_owned)
         munmap(res->u.data, res->size);
      if (res->u.fd >= 0)
         close(res->u.fd);
      break;
   case VIRGL_RESOURCE_FD_DMABUF:
   case VIRGL_RESOURCE_FD_OPAQUE:
      if (res->u.fd >= 0)
         close(res->u.fd);
      break;
   default:
      break;
   }

   res->u.data = NULL;
   res->u.fd = -1;
   res->size = 0;
   res->fd_type = 0;
   res->iov_owned = false;
}

static struct npt_resource *
npt_resource_alloc_locked(struct npt_context *ctx, uint32_t *out_gen)
{
   if (!ctx->res_freelist) {
      struct npt_resource_slab *slab = calloc(1, sizeof(*slab));
      if (!slab)
         return NULL;
      slab->next = ctx->res_slabs;
      ctx->res_slabs = slab;
      for (uint32_t i = NPT_RES_SLAB_SIZE; i > 1u; i--) {
         struct npt_resource *item = &slab->items[i - 1u];
         item->u.fd = -1;
         item->next_free = ctx->res_freelist;
         ctx->res_freelist = item;
      }
      struct npt_resource *first = &slab->items[0];
      uint32_t gen = ++ctx->res_next_gen;
      if (unlikely(gen == 0u))
         gen = ++ctx->res_next_gen;
      first->u.fd = -1;
      *out_gen = gen;
      return first;
   }

   struct npt_resource *res = ctx->res_freelist;
   ctx->res_freelist = res->next_free;
   res->next_free = NULL;
   res->res_id = 0;
   res->fd_type = 0;
   res->iov_owned = false;
   res->u.fd = -1;
   res->u.data = NULL;
   res->size = 0;
   uint32_t gen = ++ctx->res_next_gen;
   if (unlikely(gen == 0u))
      gen = ++ctx->res_next_gen;
   *out_gen = gen;
   return res;
}

static inline void
npt_fast_res_write_slot(struct npt_fast_res_slot *slot,
                        struct npt_resource *res,
                        uint32_t res_gen)
{
   uint32_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
   atomic_store_explicit(&slot->seq, seq + 1u, memory_order_relaxed);
   atomic_thread_fence(memory_order_release);
   atomic_store_explicit(&slot->res, res, memory_order_relaxed);
   atomic_store_explicit(&slot->res_gen, res_gen, memory_order_relaxed);
   atomic_store_explicit(&slot->seq, seq + 2u, memory_order_release);
}

static inline int
npt_fast_res_lookup_raw(struct npt_context *ctx,
                        uint32_t res_id,
                        struct npt_resource **out_res,
                        uint32_t *out_gen)
{
   if (!res_id || (uint64_t)(res_id - 1u) >= NPT_FAST_RES_MAX_ID)
      return -1;
   const uint32_t idx = res_id - 1u;
   const uint32_t c = idx >> NPT_FAST_RES_CHUNK_SHIFT;
   const uint32_t s = idx & (NPT_FAST_RES_CHUNK_SIZE - 1u);
   struct npt_fast_res_slot *chunk =
      atomic_load_explicit(&ctx->fast_res_chunks[c], memory_order_acquire);
   if (!chunk)
      return ctx->fast_res_has_overflow ? -1 : 0;

   struct npt_fast_res_slot *slot = &chunk[s];
   for (unsigned attempt = 0; attempt < 2u; attempt++) {
      const uint32_t s0 = atomic_load_explicit(&slot->seq, memory_order_acquire);
      if (unlikely(s0 & 1u))
         continue;
      struct npt_resource *res =
         atomic_load_explicit(&slot->res, memory_order_relaxed);
      const uint32_t gen =
         atomic_load_explicit(&slot->res_gen, memory_order_relaxed);
      atomic_thread_fence(memory_order_acquire);
      if (likely(atomic_load_explicit(&slot->seq, memory_order_relaxed) == s0)) {
         if (!res)
            return ctx->fast_res_has_overflow ? -1 : 0;
         *out_res = res;
         *out_gen = gen;
         return 1;
      }
   }
   return -1;
}

static struct npt_resource *
npt_context_get_resource_locked(struct npt_context *ctx, uint32_t res_id)
{
   if (res_id && (uint64_t)(res_id - 1u) < NPT_FAST_RES_MAX_ID) {
      const uint32_t idx = res_id - 1u;
      struct npt_fast_res_slot *chunk =
         atomic_load_explicit(&ctx->fast_res_chunks[idx >> NPT_FAST_RES_CHUNK_SHIFT],
                              memory_order_relaxed);
      if (chunk) {
         struct npt_resource *res = atomic_load_explicit(
            &chunk[idx & (NPT_FAST_RES_CHUNK_SIZE - 1u)].res,
            memory_order_relaxed);
         if (res)
            return res;
      }
   }
   if (!ctx->fast_res_has_overflow)
      return NULL;
   const struct hash_entry *entry =
      _mesa_hash_table_search(ctx->resource_table, &res_id);
   return entry ? entry->data : NULL;
}

struct npt_resource *
npt_context_get_resource(struct npt_context *ctx, uint32_t res_id)
{
   struct npt_resource *res = NULL;
   uint32_t gen = 0;
   const int rc = npt_fast_res_lookup_raw(ctx, res_id, &res, &gen);
   if (likely(rc >= 0))
      return rc ? res : NULL;

   mtx_lock(&ctx->resource_mutex);
   res = npt_context_get_resource_locked(ctx, res_id);
   mtx_unlock(&ctx->resource_mutex);
   return res;
}

struct npt_resource *
npt_context_pin_shm_resource(struct npt_context *ctx, uint32_t res_id)
{
   struct npt_resource *res = NULL;
   uint32_t gen = 0;
   const int rc = npt_fast_res_lookup_raw(ctx, res_id, &res, &gen);
   if (likely(rc == 1)) {
      uint64_t st = atomic_load_explicit(&res->ref_state, memory_order_acquire);
      while ((uint32_t)(st >> 32) == gen && (uint32_t)st > 0u) {
         if (atomic_compare_exchange_weak_explicit(
                &res->ref_state, &st, st + 1ull,
                memory_order_acq_rel, memory_order_acquire)) {
            if (res->fd_type == VIRGL_RESOURCE_FD_SHM && res->u.data)
               return res;
            npt_context_unpin_resource(ctx, res);
            return NULL;
         }
      }
      return NULL;
   }
   if (likely(rc == 0))
      return NULL;

   mtx_lock(&ctx->resource_mutex);
   res = npt_context_get_resource_locked(ctx, res_id);
   if (res && res->fd_type == VIRGL_RESOURCE_FD_SHM && res->u.data) {
      atomic_fetch_add_explicit(&res->ref_state, 1ull, memory_order_acq_rel);
   } else {
      res = NULL;
   }
   mtx_unlock(&ctx->resource_mutex);
   return res;
}

void
npt_context_unpin_resource(struct npt_context *ctx, struct npt_resource *res)
{
   const uint64_t prev = atomic_fetch_sub_explicit(&res->ref_state, 1ull,
                                                   memory_order_acq_rel);
   const uint32_t old_refs = (uint32_t)prev;
   assert(old_refs > 0u);
   if (likely(old_refs > 1u))
      return;

   npt_log("last pin on zombie res %u dropped; "
           "completing deferred munmap", res->res_id);
   npt_resource_release_backing(res);

   mtx_lock(&ctx->resource_mutex);
   res->next_free = ctx->res_freelist;
   ctx->res_freelist = res;
   mtx_unlock(&ctx->resource_mutex);
}

/* Overrides are set only where the default dispatcher cannot cope:
 * top-level functions (no _self for dlsym to bind against),
 * shared-HANDLE rejection, and feedback lifecycle hooks.  All other
 * dispatch slots stay NULL and fall through. */
static void
npt_context_init_dispatch(struct npt_context *ctx)
{
   struct npt_dispatch_context *d = &ctx->dispatch;
   memset(d, 0, sizeof(*d));

   d->data = ctx;

   d->decoder = &ctx->decoder;
   d->encoder = &ctx->encoder;

   d->toplevel_dispatch_overrides = &npt_toplevel_overrides;
   d->idxgiresource_dispatch_overrides = &npt_idxgiresource_overrides;
   d->idxgiresource1_dispatch_overrides = &npt_idxgiresource1_overrides;
   d->idxgikeyedmutex_dispatch_overrides = &npt_idxgikeyedmutex_overrides;
   d->id3d11device_dispatch_overrides = &npt_id3d11device_overrides;
   d->id3d11device1_dispatch_overrides = &npt_id3d11device1_overrides;
   d->id3d11device3_dispatch_overrides = &npt_id3d11device3_overrides;
   d->id3d11device5_dispatch_overrides = &npt_id3d11device5_overrides;
   d->id3d11fence_dispatch_overrides = &npt_id3d11fence_overrides;
   d->id3d12device_dispatch_overrides = &npt_id3d12device_overrides;
   d->id3d11devicecontext_dispatch_overrides = &npt_query_dc_overrides;
   d->id3d11devicecontext4_dispatch_overrides = &npt_fence_dc4_overrides;
   d->id3d12commandqueue_dispatch_overrides =
      &npt_id3d12commandqueue_overrides;
   d->id3d12fence_dispatch_overrides = &npt_id3d12fence_overrides;
}

/* `id` is the guest-allocated handle; `host_ptr` is the host-library
 * pointer.  One host pointer can appear under multiple ids (each
 * QueryInterface mints a new id), and each id's COM_RELEASE drops
 * exactly one host-library ref. */
struct npt_object {
   uint64_t id;
   npt_object_type type;
   void *host_ptr;
};

/* Bounded by NPT_OBJECT_TYPE_COUNT so a malformed parent table can't
 * loop. */
static bool
npt_object_type_has_ancestor(npt_object_type t, npt_object_type target)
{
   for (uint32_t i = 0; i < (uint32_t)NPT_OBJECT_TYPE_COUNT; i++) {
      if (t == target)
         return true;
      if (t == 0 || t >= NPT_OBJECT_TYPE_COUNT)
         return false;
      t = npt_object_type_parent[t];
   }
   return false;
}

static inline uint32_t
npt_lookup_cache_slot(uint64_t id)
{
   /* Guest IDs are dense sequential integers (1, 2, 3...) or aligned
    * pointers; keep the low bits so consecutive IDs spread across slots. */
   return (uint32_t)(id ^ (id >> 11) ^ (id >> 22)) &
          (NPT_CS_LOOKUP_CACHE_SIZE - 1u);
}

static inline void
npt_fast_obj_write_slot(struct npt_fast_obj_slot *slot,
                        void *host_ptr,
                        npt_object_type type)
{
   uint32_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
   atomic_store_explicit(&slot->seq, seq + 1u, memory_order_relaxed);
   atomic_thread_fence(memory_order_release);
   atomic_store_explicit(&slot->host_ptr, host_ptr, memory_order_relaxed);
   atomic_store_explicit(&slot->type, (uint32_t)type, memory_order_relaxed);
   atomic_store_explicit(&slot->seq, seq + 2u, memory_order_release);
}

static inline void
npt_object_bump_gen_locked(struct npt_context *ctx, uint64_t id)
{
   /* Record evicted slot in ring before bumping object_gen so decoders
    * <= 8 invalidations behind can clear only changed slots. */
   uint64_t g = atomic_load_explicit(&ctx->object_gen, memory_order_relaxed);
   atomic_store_explicit(
      &ctx->unregister_slots[g & (NPT_UNREGISTER_RING_SIZE - 1u)],
      npt_lookup_cache_slot(id), memory_order_release);
   atomic_store_explicit(&ctx->object_gen, g + 1u, memory_order_release);
}

static inline int
npt_fast_obj_lookup_raw(struct npt_context *ctx,
                        uint64_t id,
                        void **out_ptr,
                        npt_object_type *out_type)
{
   if (!id || (id - 1u) >= NPT_FAST_OBJ_MAX_ID)
      return -1;
   const uint32_t idx = (uint32_t)(id - 1u);
   const uint32_t c = idx >> NPT_FAST_OBJ_CHUNK_SHIFT;
   const uint32_t s = idx & (NPT_FAST_OBJ_CHUNK_SIZE - 1u);
   struct npt_fast_obj_slot *chunk =
      atomic_load_explicit(&ctx->fast_obj_chunks[c], memory_order_acquire);
   if (!chunk)
      return ctx->fast_obj_has_overflow ? -1 : 0;

   struct npt_fast_obj_slot *slot = &chunk[s];
   for (unsigned attempt = 0; attempt < 2u; attempt++) {
      const uint32_t s0 = atomic_load_explicit(&slot->seq, memory_order_acquire);
      if (unlikely(s0 & 1u))
         continue;
      void *ptr = atomic_load_explicit(&slot->host_ptr, memory_order_relaxed);
      const uint32_t ty = atomic_load_explicit(&slot->type, memory_order_relaxed);
      atomic_thread_fence(memory_order_acquire);
      if (likely(atomic_load_explicit(&slot->seq, memory_order_relaxed) == s0)) {
         if (!ptr)
            return ctx->fast_obj_has_overflow ? -1 : 0;
         *out_ptr = ptr;
         *out_type = (npt_object_type)ty;
         return 1;
      }
   }
   return -1;
}

void
npt_context_register_object(struct npt_context *ctx,
                            uint64_t id,
                            void *obj,
                            npt_object_type type)
{
   if (!id || !obj || !type || !ctx || !ctx->object_table)
      return;

   mtx_lock(&ctx->object_mutex);

   if ((id - 1u) < NPT_FAST_OBJ_MAX_ID) {
      const uint32_t idx = (uint32_t)(id - 1u);
      const uint32_t c = idx >> NPT_FAST_OBJ_CHUNK_SHIFT;
      const uint32_t s = idx & (NPT_FAST_OBJ_CHUNK_SIZE - 1u);
      struct npt_fast_obj_slot *chunk =
         atomic_load_explicit(&ctx->fast_obj_chunks[c], memory_order_relaxed);
      if (!chunk) {
         chunk = calloc(NPT_FAST_OBJ_CHUNK_SIZE, sizeof(*chunk));
         if (chunk)
            atomic_store_explicit(&ctx->fast_obj_chunks[c], chunk,
                                  memory_order_release);
      }
      if (chunk) {
         struct npt_fast_obj_slot *slot = &chunk[s];
         void *cur_ptr =
            atomic_load_explicit(&slot->host_ptr, memory_order_relaxed);
         const npt_object_type cur_type =
            (npt_object_type)atomic_load_explicit(&slot->type,
                                                  memory_order_relaxed);
         if (cur_ptr) {
            if (cur_type != type) {
               if (cur_type == NPT_OBJECT_TYPE_IUNKNOWN ||
                   npt_object_type_has_ancestor(type, cur_type)) {
                  npt_fast_obj_write_slot(slot, cur_ptr, type);
                  npt_object_bump_gen_locked(ctx, id);
               } else if (type != NPT_OBJECT_TYPE_IUNKNOWN &&
                          !npt_object_type_has_ancestor(cur_type, type)) {
                  npt_log("object table: id 0x%016" PRIx64
                          " re-registered with unrelated type %u (was %u)",
                          id, (unsigned)type, (unsigned)cur_type);
               }
            }
            mtx_unlock(&ctx->object_mutex);
            return;
         }

         if (!ctx->fast_obj_has_overflow ||
             !_mesa_hash_table_search(ctx->object_table, &id)) {
            npt_fast_obj_write_slot(slot, obj, type);
            mtx_unlock(&ctx->object_mutex);
            npt_d3dmetal_on_register_object(obj, type);
            return;
         }
      } else {
         ctx->fast_obj_has_overflow = true;
      }
   } else {
      ctx->fast_obj_has_overflow = true;
   }

   struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
   if (entry) {
      struct npt_object *existing = entry->data;
      if (existing->type != type) {
         if (existing->type == NPT_OBJECT_TYPE_IUNKNOWN ||
             npt_object_type_has_ancestor(type, existing->type)) {
            existing->type = type;
            npt_object_bump_gen_locked(ctx, id);
         } else if (type != NPT_OBJECT_TYPE_IUNKNOWN &&
                    !npt_object_type_has_ancestor(existing->type, type)) {
            npt_log("object table: id 0x%016" PRIx64
                    " re-registered with unrelated type %u (was %u)",
                    id, (unsigned)type, (unsigned)existing->type);
         }
      }
      mtx_unlock(&ctx->object_mutex);
      return;
   }

   struct npt_object *e = calloc(1, sizeof(*e));
   if (!e) {
      mtx_unlock(&ctx->object_mutex);
      return;
   }
   e->id = id;
   e->type = type;
   e->host_ptr = obj;

   /* Key points into e->id so the hash key stays valid for e's lifetime. */
   _mesa_hash_table_insert(ctx->object_table, &e->id, e);
   mtx_unlock(&ctx->object_mutex);
   npt_d3dmetal_on_register_object(obj, type);
}

void
npt_context_unregister_object(struct npt_context *ctx, uint64_t id)
{
   if (!id || !ctx || !ctx->object_table)
      return;

   mtx_lock(&ctx->object_mutex);
   if ((id - 1u) < NPT_FAST_OBJ_MAX_ID) {
      const uint32_t idx = (uint32_t)(id - 1u);
      struct npt_fast_obj_slot *chunk =
         atomic_load_explicit(&ctx->fast_obj_chunks[idx >> NPT_FAST_OBJ_CHUNK_SHIFT],
                              memory_order_relaxed);
      if (chunk) {
         struct npt_fast_obj_slot *slot =
            &chunk[idx & (NPT_FAST_OBJ_CHUNK_SIZE - 1u)];
         if (atomic_load_explicit(&slot->host_ptr, memory_order_relaxed)) {
            npt_fast_obj_write_slot(slot, NULL, 0);
            npt_object_bump_gen_locked(ctx, id);
            mtx_unlock(&ctx->object_mutex);
            return;
         }
      }
   }
   if (ctx->fast_obj_has_overflow) {
      struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
      if (entry) {
         free(entry->data);
         _mesa_hash_table_remove(ctx->object_table, entry);
         npt_object_bump_gen_locked(ctx, id);
      }
   }
   mtx_unlock(&ctx->object_mutex);
}

/* Accept on exact match, downcast (registered is a descendant of
 * expected), upcast (expected is a descendant of registered), or
 * IUnknown either way.  Upcast is defensive: Create paths can return
 * a base-interface pointer whose host implementation is most-derived
 * in the chain.  D3D/DXGI single-inheritance ABI places the derived
 * vtable at the same physical pointer as the base, so dispatch is
 * still well defined; unrelated chains still fail. */
static bool
npt_object_type_is_compatible(npt_object_type actual,
                              npt_object_type expected)
{
   if (actual == expected)
      return true;
   if (expected == NPT_OBJECT_TYPE_IUNKNOWN ||
       actual == NPT_OBJECT_TYPE_IUNKNOWN)
      return true;
   return npt_object_type_has_ancestor(actual, expected) ||
          npt_object_type_has_ancestor(expected, actual);
}

bool
npt_context_type_is(npt_object_type actual, npt_object_type want)
{
   return actual != 0 && npt_object_type_is_compatible(actual, want);
}

static void
npt_context_lookup_slow_locked(struct npt_context *ctx,
                               uint64_t id,
                               void **out_ptr,
                               npt_object_type *out_type)
{
   if ((id - 1u) < NPT_FAST_OBJ_MAX_ID) {
      const uint32_t idx = (uint32_t)(id - 1u);
      struct npt_fast_obj_slot *chunk =
         atomic_load_explicit(&ctx->fast_obj_chunks[idx >> NPT_FAST_OBJ_CHUNK_SHIFT],
                              memory_order_relaxed);
      if (chunk) {
         struct npt_fast_obj_slot *slot =
            &chunk[idx & (NPT_FAST_OBJ_CHUNK_SIZE - 1u)];
         void *ptr = atomic_load_explicit(&slot->host_ptr, memory_order_relaxed);
         if (ptr) {
            *out_ptr = ptr;
            *out_type = (npt_object_type)atomic_load_explicit(
               &slot->type, memory_order_relaxed);
            return;
         }
      }
   }
   if (ctx->fast_obj_has_overflow) {
      const struct hash_entry *entry =
         _mesa_hash_table_search(ctx->object_table, &id);
      if (entry) {
         const struct npt_object *obj = entry->data;
         *out_ptr = obj->host_ptr;
         *out_type = obj->type;
         return;
      }
   }
   *out_ptr = NULL;
   *out_type = 0;
}

/* Callers pick an API family with this for an id that is legitimately
 * either one, so a mismatch is an expected answer rather than a violation
 * to diagnose. */
bool
npt_context_object_is(struct npt_context *ctx, uint64_t id,
                      npt_object_type want)
{
   if (!id)
      return false;
   void *host_ptr = NULL;
   npt_object_type actual = 0;
   const int rc = npt_fast_obj_lookup_raw(ctx, id, &host_ptr, &actual);
   if (likely(rc >= 0))
      return rc && npt_object_type_is_compatible(actual, want);

   mtx_lock(&ctx->object_mutex);
   npt_context_lookup_slow_locked(ctx, id, &host_ptr, &actual);
   mtx_unlock(&ctx->object_mutex);
   return host_ptr && npt_object_type_is_compatible(actual, want);
}

/* Diagnostic: ids that missed a lookup, gated behind NPT_DEBUG=object_diag. */
static _Atomic uint64_t npt_diag_missed[64];
static _Atomic unsigned npt_diag_missed_pos;
static void npt_diag_note_miss(uint64_t id)
{
   if (likely(!NPT_DEBUG(OBJECT_DIAG)))
      return;
   const unsigned pos =
      atomic_fetch_add_explicit(&npt_diag_missed_pos, 1u, memory_order_relaxed);
   atomic_store_explicit(&npt_diag_missed[pos & 63u], id, memory_order_relaxed);
}
static bool npt_diag_was_missed(uint64_t id)
{
   if (likely(!NPT_DEBUG(OBJECT_DIAG)))
      return false;
   if (atomic_load_explicit(&npt_diag_missed_pos, memory_order_relaxed) == 0u)
      return false;
   for (unsigned i = 0; i < 64u; i++) {
      if (atomic_load_explicit(&npt_diag_missed[i], memory_order_relaxed) == id)
         return true;
   }
   return false;
}

static inline struct npt_cs_lookup_entry *
npt_decoder_cache_slot_sync(struct npt_context *ctx,
                            struct npt_cs_decoder *dec,
                            uint64_t id)
{
   uint64_t gen =
      atomic_load_explicit(&ctx->object_gen, memory_order_acquire);
   if (unlikely(dec->lookup_gen != gen)) {
      uint64_t delta = gen - dec->lookup_gen;
      if (delta <= 8u) {
         for (uint64_t k = 0; k < delta; k++) {
            uint32_t slot = atomic_load_explicit(
               &ctx->unregister_slots[(dec->lookup_gen + k) & (NPT_UNREGISTER_RING_SIZE - 1u)],
               memory_order_acquire);
            dec->lookup_cache[slot].id = 0;
         }
         uint64_t gen2 =
            atomic_load_explicit(&ctx->object_gen, memory_order_acquire);
         if (unlikely(gen2 != gen)) {
            memset(dec->lookup_cache, 0, sizeof(dec->lookup_cache));
            gen = gen2;
         }
      } else {
         memset(dec->lookup_cache, 0, sizeof(dec->lookup_cache));
      }
      dec->lookup_gen = gen;
   }
   return &dec->lookup_cache[npt_lookup_cache_slot(id)];
}

void *
npt_context_lookup_object_cached(struct npt_context *ctx,
                                 struct npt_cs_decoder *dec,
                                 uint64_t id,
                                 npt_object_type expected,
                                 npt_object_type *out_actual_type)
{
   if (out_actual_type)
      *out_actual_type = 0;
   if (!id)
      return NULL;

   struct npt_cs_lookup_entry *ce = NULL;
   if (likely(dec)) {
      ce = npt_decoder_cache_slot_sync(ctx, dec, id);
      if (likely(ce->id == id)) {
         const npt_object_type cached_type = (npt_object_type)ce->type;
         if (out_actual_type)
            *out_actual_type = cached_type;
         return npt_object_type_is_compatible(cached_type, expected)
            ? ce->host_ptr : NULL;
      }
   }

   void *host_ptr = NULL;
   npt_object_type actual = 0;
   const int rc = npt_fast_obj_lookup_raw(ctx, id, &host_ptr, &actual);
   if (unlikely(rc < 0)) {
      mtx_lock(&ctx->object_mutex);
      npt_context_lookup_slow_locked(ctx, id, &host_ptr, &actual);
      mtx_unlock(&ctx->object_mutex);
   }
   if (!host_ptr)
      return NULL;

   if (ce) {
      ce->id = id;
      ce->host_ptr = host_ptr;
      ce->type = (uint32_t)actual;
   }
   if (out_actual_type)
      *out_actual_type = actual;
   return npt_object_type_is_compatible(actual, expected) ? host_ptr : NULL;
}

/* On a non-permissive failure of a nonzero id, sets *miss and leaves
 * the error policy to the caller: npt_context_lookup_object goes
 * decoder-fatal, npt_cs_handle_lookup records a decoder-private miss
 * the generated dispatch may absorb. */
static void *
npt_context_lookup_object_impl(struct npt_context *ctx,
                               struct npt_cs_decoder *dec,
                               uint64_t id,
                               npt_object_type expected,
                               bool *miss)
{
   if (!id)
      return NULL;

   /* Fast path: this decoder's private cache, valid while the context's
    * object generation has not moved (see npt_cs.h).  The acquire load
    * pairs with the release bump in unregister / type change, so a hit
    * can never hand out an id that was removed before this call. */
   struct npt_cs_lookup_entry *ce = NULL;
   if (likely(dec)) {
      ce = npt_decoder_cache_slot_sync(ctx, dec, id);
      if (likely(ce->id == id &&
                 npt_object_type_is_compatible((npt_object_type)ce->type,
                                               expected))) {
         if (unlikely(npt_profile_enabled()))
            npt_profile_record_lookup(0, false, 0);
         return ce->host_ptr;
      }
   }

   const uint64_t prof_t0 =
      unlikely(npt_profile_enabled()) ? npt_profile_now_ns() : 0;
   void *host_ptr = NULL;
   npt_object_type actual = 0;
   const int rc = npt_fast_obj_lookup_raw(ctx, id, &host_ptr, &actual);
   if (unlikely(rc < 0)) {
      mtx_lock(&ctx->object_mutex);
      npt_context_lookup_slow_locked(ctx, id, &host_ptr, &actual);
      mtx_unlock(&ctx->object_mutex);
   }
   if (host_ptr && ce) {
      ce->id = id;
      ce->host_ptr = host_ptr;
      ce->type = (uint32_t)actual;
   }
   if (unlikely(npt_profile_enabled())) {
      /* cmd_type=0: per-method attribution happens at the ring loop. */
      npt_profile_record_lookup(npt_profile_now_ns() - prof_t0,
                                !host_ptr || !npt_object_type_is_compatible(
                                               actual, expected),
                                0);
   }

   if (likely(host_ptr && npt_object_type_is_compatible(actual, expected)))
      return host_ptr;

   /* IUNKNOWN lookups are permissive: COM_RELEASE doesn't deref by type
    * and can legitimately race a Create that would register the id. */
   const bool permissive = (expected == NPT_OBJECT_TYPE_IUNKNOWN);
   if (host_ptr) {
      npt_log("object table: id 0x%016" PRIx64 " type mismatch "
              "(expected %u, registered %u)", id,
              (unsigned)expected, (unsigned)actual);
   } else if (!permissive) {
      bool is_null = false;
      if (unlikely(ctx->null_ids &&
                   atomic_load_explicit(&ctx->null_ids_count,
                                        memory_order_relaxed) != 0u)) {
         mtx_lock(&ctx->object_mutex);
         is_null = _mesa_hash_table_search(ctx->null_ids, &id) != NULL;
         mtx_unlock(&ctx->object_mutex);
      }
      if (is_null) {
         *miss = false;
         return NULL;  /* a guest id the host knows as NULL: bind/compare NULL, no fatal miss */
      }
      npt_log("object table: unregistered id 0x%016" PRIx64
              " (expected type %u)", id, (unsigned)expected);
      npt_diag_note_miss(id);
   }

   *miss = !permissive;
   return NULL;
}

void *
npt_context_lookup_object(struct npt_context *ctx,
                          struct npt_cs_decoder *dec,
                          uint64_t id,
                          npt_object_type expected)
{
   bool miss = false;
   void *obj = npt_context_lookup_object_impl(ctx, dec, id, expected, &miss);
   if (miss && dec)
      npt_cs_decoder_set_fatal(dec);
   return obj;
}

void
npt_context_release_object(struct npt_context *ctx, uint64_t guest_id)
{
   if (!guest_id)
      return;

   /* Permissive: stray RELEASE on an unregistered id (e.g. racing a
    * host-failed QI) is silent; the guest-side wrapper dtor emits
    * COM_RELEASE unconditionally. */
   npt_object_type actual_type = 0;
   void *obj = npt_context_lookup_object_cached(ctx, NULL, guest_id,
                                                NPT_OBJECT_TYPE_IUNKNOWN,
                                                &actual_type);
   (void)actual_type;

   /* Order: feedback_unregister BEFORE IUnknown::Release, otherwise a
    * between-commands poll could call GetData / GetCompletedValue on
    * a freed pointer. */
   if (unlikely(npt_diag_was_missed(guest_id)))
      npt_log("diag: COM_RELEASE of id 0x%016" PRIx64 " that a lookup missed", guest_id);
   if (unlikely(ctx->null_ids &&
                atomic_load_explicit(&ctx->null_ids_count,
                                     memory_order_relaxed) != 0u)) {
      mtx_lock(&ctx->object_mutex);
      struct hash_entry *ne = _mesa_hash_table_search(ctx->null_ids, &guest_id);
      if (ne) {
         void *k = (void *)ne->key;
         _mesa_hash_table_remove(ctx->null_ids, ne);
         atomic_fetch_sub_explicit(&ctx->null_ids_count, 1u, memory_order_relaxed);
         free(k);
      }
      mtx_unlock(&ctx->object_mutex);
   }
   npt_feedback_unregister(ctx, guest_id);
   npt_context_unregister_object(ctx, guest_id);

   if (!obj)
      return;

   if (unlikely(atomic_load_explicit(&ctx->unprotected_d3d11_count_atomic,
                                     memory_order_relaxed) != 0u)) {
      mtx_lock(&ctx->ring_mutex);
      for (uint32_t i = 0; i < ctx->unprotected_d3d11_count; i++) {
         if (ctx->unprotected_d3d11_devices[i].guest_id == guest_id) {
            ctx->unprotected_d3d11_devices[i] =
               ctx->unprotected_d3d11_devices[--ctx->unprotected_d3d11_count];
            atomic_store_explicit(&ctx->unprotected_d3d11_count_atomic,
                                  ctx->unprotected_d3d11_count,
                                  memory_order_relaxed);
            break;
         }
      }
      mtx_unlock(&ctx->ring_mutex);
   }

   npt_feedback_forget_orphan_signals(ctx, obj);
   if (unlikely(atomic_load_explicit(&ctx->shared_handles_count,
                                     memory_order_relaxed) != 0u) &&
       (npt_context_type_is(actual_type, NPT_OBJECT_TYPE_ID3D11RESOURCE) ||
        npt_context_type_is(actual_type, NPT_OBJECT_TYPE_IDXGIRESOURCE)))
      npt_shared_handles_on_release_object(ctx, obj);
   if (unlikely(npt_context_type_is(actual_type, NPT_OBJECT_TYPE_ID3D11DEVICE)))
      npt_staging_pool_flush_device(ctx, obj);
   if (npt_context_type_is(actual_type, NPT_OBJECT_TYPE_ID3D11TEXTURE2D) &&
       npt_staging_pool_try_recycle(ctx, guest_id, obj)) {
      npt_heap12_on_release_object(ctx, guest_id);
      return;
   }
   npt_com_release(obj);

   /* Only after the host library dropped the heap, and with it the
    * import: releasing the pin can complete a deferred munmap. */
   npt_heap12_on_release_object(ctx, guest_id);
}

HRESULT
npt_context_query_interface(struct npt_context *ctx,
                            uint64_t src_guest_id,
                            const GUID *riid,
                            uint64_t new_guest_id)
{
   void *src = npt_context_lookup_object(ctx, NULL, src_guest_id,
                                         NPT_OBJECT_TYPE_IUNKNOWN);
   if (!src || !new_guest_id)
      return NPT_E_NOINTERFACE;

   void *out = NULL;
   HRESULT hr = npt_com_query_interface(src, riid, &out);
   /* Resolve via IID table so later lookups validate exactly; unknown
    * IIDs fall back to IUNKNOWN. */
   if (NPT_SUCCEEDED(hr) && out)
      npt_context_register_object(ctx, new_guest_id, out,
                                  npt_object_type_from_iid(riid));
   return hr;
}

uint32_t
npt_context_query_version(struct npt_context *ctx, uint64_t guest_id,
                          const GUID *iids, uint32_t count)
{
   void *obj = npt_context_lookup_object(ctx, NULL, guest_id,
                                         NPT_OBJECT_TYPE_IUNKNOWN);
   if (!obj)
      return NPT_COM_QUERY_VERSION_NONE;

   for (uint32_t i = 0; i < count; i++) {
      void *out = NULL;
      if (NPT_FAILED(npt_com_query_interface(obj, &iids[i], &out)) || !out)
         continue;
      /* The guest keeps calling through this id, so the version only
       * counts when the object hands it out at the registered pointer:
       * single-inheritance COM, one vtable for every version. */
      const bool same = out == obj;
      npt_com_release(out);
      if (!same)
         continue;
      npt_context_register_object(ctx, guest_id, obj,
                                  npt_object_type_from_iid(&iids[i]));
      return i;
   }
   return NPT_COM_QUERY_VERSION_NONE;
}

/* Out-of-line because npt_cs.h must not include npt_context.h
 * (header cycle through the generated dispatch types). */
void *
npt_cs_handle_lookup(struct npt_dispatch_context *dispatch,
                     npt_object_id id,
                     npt_object_type type)
{
   if (!id)
      return NULL;
   struct npt_context *ctx = npt_context_from_dispatch(dispatch);
   bool miss = false;
   void *obj = npt_context_lookup_object_impl(ctx, dispatch->decoder, id,
                                              type, &miss);
   if (miss)
      npt_cs_decoder_note_handle_miss(dispatch->decoder);
   return obj;
}

void
npt_cs_handle_register_guest_id(struct npt_dispatch_context *dispatch,
                                uint64_t guest_id,
                                void *obj,
                                npt_object_type type)
{
   if (!guest_id)
      return;
   struct npt_context *ctx = npt_context_from_dispatch(dispatch);
   if (!obj) {
      /* Obelisk: remember that this guest id stands for "nothing" (see null_ids) */
      if (ctx->null_ids) {
         uint64_t *key = malloc(sizeof(*key));
         if (key) {
            *key = guest_id;
            mtx_lock(&ctx->object_mutex);
            if (!_mesa_hash_table_search(ctx->null_ids, key)) {
               _mesa_hash_table_insert(ctx->null_ids, key, NULL);
               atomic_fetch_add_explicit(&ctx->null_ids_count, 1u,
                                         memory_order_relaxed);
            } else {
               free(key);
            }
            mtx_unlock(&ctx->object_mutex);
         }
      }
      return;
   }
   if (unlikely(npt_diag_was_missed(guest_id)))
      npt_log("object table: id 0x%016" PRIx64 " (type %u) registered AFTER a lookup missed it (ordering race)",
              guest_id, (unsigned)type);
   npt_context_register_object(ctx, guest_id, obj, type);
}

struct npt_context *
npt_context_create(uint32_t ctx_id,
                   npt_renderer_retire_fence_callback_type retire_fence,
                   size_t debug_len,
                   const char *debug_name)
{
   struct npt_context *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return NULL;

   ctx->ctx_id = ctx_id;
   ctx->retire_fence = retire_fence;

#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   ctx->on_worker_thread = true;
#else
   ctx->on_worker_thread = false;
#endif

   if (debug_name && debug_len) {
      ctx->debug_name = malloc(debug_len + 1);
      if (!ctx->debug_name)
         goto err_debug_name;
      memcpy(ctx->debug_name, debug_name, debug_len);
      ctx->debug_name[debug_len] = '\0';
   }

   if (mtx_init(&ctx->ring_mutex, mtx_plain) != thrd_success)
      goto err_ring_mutex;

   list_inithead(&ctx->rings);

   if (mtx_init(&ctx->wait_ring.mutex, mtx_plain) != thrd_success)
      goto err_wait_ring_mutex;

   if (cnd_init(&ctx->wait_ring.cond) != thrd_success)
      goto err_wait_ring_cond;

   if (mtx_init(&ctx->resource_mutex, mtx_plain) != thrd_success)
      goto err_resource_mutex;

   ctx->resource_table = _mesa_hash_table_create(NULL, hash_uint32, equal_uint32);
   if (!ctx->resource_table)
      goto err_resource_table;

   npt_staging_pool_init(ctx);

   if (mtx_init(&ctx->pending_blob_mutex, mtx_plain) != thrd_success)
      goto err_pending_blob_mutex;

   ctx->pending_blob_table =
      _mesa_hash_table_create(NULL, hash_uint64, equal_uint64);
   if (!ctx->pending_blob_table)
      goto err_pending_blob_table;

   if (mtx_init(&ctx->heap_import_mutex, mtx_plain) != thrd_success)
      goto err_heap_import_mutex;

   ctx->heap_import_table =
      _mesa_hash_table_create(NULL, hash_uint64, equal_uint64);
   if (!ctx->heap_import_table)
      goto err_heap_import_table;

   if (mtx_init(&ctx->sync_queues_mutex, mtx_plain) != thrd_success)
      goto err_sync_queues_mutex;

   if (!npt_event_init(ctx))
      goto err_event;

   if (mtx_init(&ctx->object_mutex, mtx_plain) != thrd_success)
      goto err_object_mutex;
   atomic_store_explicit(&ctx->object_gen, 0, memory_order_relaxed);

   ctx->object_table =
      _mesa_hash_table_create(NULL, hash_uint64, equal_uint64);
   if (!ctx->object_table)
      goto err_object_table;
   ctx->null_ids = _mesa_hash_table_create(NULL, hash_uint64, equal_uint64);

   if (npt_cs_encoder_init(&ctx->encoder, &ctx->cs_fatal_error))
      goto err_encoder;

   if (npt_cs_decoder_init(&ctx->decoder, &ctx->cs_fatal_error))
      goto err_decoder;

   npt_feedback_init(ctx);

   npt_context_init_dispatch(ctx);

   list_inithead(&ctx->head);

   npt_log("created Neptune context %u (%.*s)", ctx_id, (int)debug_len,
           debug_name ? debug_name : "");

   return ctx;

err_decoder:
   npt_cs_encoder_fini(&ctx->encoder);
err_encoder:
   if (ctx->null_ids) {
      hash_table_foreach(ctx->null_ids, ne) {
         free((void *)ne->key);
      }
      _mesa_hash_table_destroy(ctx->null_ids, NULL);
   }
   _mesa_hash_table_destroy(ctx->object_table, NULL);
err_object_table:
   mtx_destroy(&ctx->object_mutex);
err_object_mutex:
   npt_event_fini(ctx);
err_event:
   mtx_destroy(&ctx->sync_queues_mutex);
err_sync_queues_mutex:
   _mesa_hash_table_destroy(ctx->heap_import_table, NULL);
err_heap_import_table:
   mtx_destroy(&ctx->heap_import_mutex);
err_heap_import_mutex:
   _mesa_hash_table_destroy(ctx->pending_blob_table, NULL);
err_pending_blob_table:
   mtx_destroy(&ctx->pending_blob_mutex);
err_pending_blob_mutex:
   _mesa_hash_table_destroy(ctx->resource_table, NULL);
err_resource_table:
   mtx_destroy(&ctx->resource_mutex);
err_resource_mutex:
   cnd_destroy(&ctx->wait_ring.cond);
err_wait_ring_cond:
   mtx_destroy(&ctx->wait_ring.mutex);
err_wait_ring_mutex:
   mtx_destroy(&ctx->ring_mutex);
err_ring_mutex:
   free(ctx->debug_name);
err_debug_name:
   free(ctx);
   return NULL;
}

void
npt_context_destroy(struct npt_context *ctx)
{
   npt_log("destroying Neptune context %u", ctx->ctx_id);

   /* Stop the ring monitor before the rings so it can't touch a ring
    * mid-teardown. */
   npt_context_ring_monitor_fini(ctx);

   /* Context destruction is single-threaded; no ring_mutex needed. */
   list_for_each_entry_safe (struct npt_ring, ring, &ctx->rings, head) {
      npt_ring_stop(ring);
      npt_ring_destroy(ring);
   }

   for (uint32_t i = 0; i < ARRAY_SIZE(ctx->sync_queues); i++) {
      if (ctx->sync_queues[i]) {
         npt_queue_destroy(ctx->sync_queues[i]);
         ctx->sync_queues[i] = NULL;
      }
   }
   mtx_destroy(&ctx->sync_queues_mutex);

   /* Retire fences still parked awaiting their ARM before the event
    * state (and its lists) go away, so guest waiters unblock. */
   npt_event_drain_parked_fences(ctx);
   npt_event_fini(ctx);

   /* Guests are expected to release every COM object before context
    * teardown.  Free any straggler entries to plug a guest leak. */
   for (uint32_t i = 0; i < NPT_FAST_OBJ_MAX_CHUNKS; i++) {
      struct npt_fast_obj_slot *chunk =
         atomic_load_explicit(&ctx->fast_obj_chunks[i], memory_order_relaxed);
      free(chunk);
   }
   if (ctx->null_ids) {
      hash_table_foreach(ctx->null_ids, ne) {
         free((void *)ne->key);
      }
      _mesa_hash_table_destroy(ctx->null_ids, NULL);
   }
   hash_table_foreach(ctx->object_table, entry) {
      free(entry->data);
   }
   _mesa_hash_table_destroy(ctx->object_table, NULL);
   mtx_destroy(&ctx->object_mutex);

   npt_feedback_fini(ctx);

   npt_cs_decoder_fini(&ctx->decoder);
   npt_cs_encoder_fini(&ctx->encoder);

   npt_staging_pool_fini(ctx);

   /* Before the resource table goes away, so a zombie held up only by
    * the import table is not freed twice. */
   npt_heap12_context_fini(ctx);
   _mesa_hash_table_destroy(ctx->heap_import_table, NULL);
   mtx_destroy(&ctx->heap_import_mutex);

   for (uint32_t i = 0; i < ctx->sync_maps.count; i++) {
      struct npt_sync_map_entry *e = &ctx->sync_maps.entries[i];
      if (e->direct_shm_res) {
         npt_context_unpin_resource(ctx, e->direct_shm_res);
         e->direct_shm_res = NULL;
      }
   }

   for (struct npt_resource_slab *slab = ctx->res_slabs; slab;) {
      struct npt_resource_slab *next = slab->next;
      for (uint32_t i = 0; i < NPT_RES_SLAB_SIZE; i++) {
         struct npt_resource *r = &slab->items[i];
         if ((uint32_t)atomic_load_explicit(&r->ref_state,
                                            memory_order_relaxed) > 0u)
            npt_resource_release_backing(r);
      }
      free(slab);
      slab = next;
   }
   for (uint32_t i = 0; i < NPT_FAST_RES_MAX_CHUNKS; i++) {
      struct npt_fast_res_slot *chunk =
         atomic_load_explicit(&ctx->fast_res_chunks[i], memory_order_relaxed);
      free(chunk);
   }
   _mesa_hash_table_destroy(ctx->resource_table, NULL);
   mtx_destroy(&ctx->resource_mutex);

   if (ctx->sync_maps.count)
      npt_log("context destroyed with %u sync map(s) still active",
              ctx->sync_maps.count);
   free(ctx->sync_maps.entries);

   npt_shared_handles_fini(ctx);

   hash_table_foreach(ctx->pending_blob_table, entry) {
      struct npt_pending_blob *pb = entry->data;
      if (pb->fd >= 0)
         close(pb->fd);
      free(pb);
   }
   _mesa_hash_table_destroy(ctx->pending_blob_table, NULL);
   mtx_destroy(&ctx->pending_blob_mutex);

   cnd_destroy(&ctx->wait_ring.cond);
   mtx_destroy(&ctx->wait_ring.mutex);

   free(ctx->unprotected_d3d11_devices);
   mtx_destroy(&ctx->ring_mutex);

   free(ctx->debug_name);
   free(ctx);
}

void
npt_context_on_ring_seqno_update(struct npt_context *ctx,
                                 uint64_t ring_id,
                                 uint32_t ring_seqno)
{
   /* Steady-state fast path skips the per-command mutex.  Writers
    * publish .id under the mutex with release semantics; an acquire
    * load returning 0 or a different ring_id means there is nothing
    * to signal.  The wait path re-checks the ring head after setting
    * .id, so a wakeup racing with a setter falls through to the
    * producer's next call. */
   if (likely(atomic_load_explicit(&ctx->wait_ring.id,
                                   memory_order_acquire) != ring_id))
      return;

   mtx_lock(&ctx->wait_ring.mutex);
   if (ctx->wait_ring.id == ring_id &&
       npt_seqno_ge(ring_seqno, ctx->wait_ring.seqno))
      cnd_signal(&ctx->wait_ring.cond);
   mtx_unlock(&ctx->wait_ring.mutex);
}

bool
npt_context_get_wait_ring_seqno(struct npt_context *ctx,
                                uint64_t ring_id,
                                uint32_t *out_seqno)
{
   bool wait_ring = false;
   mtx_lock(&ctx->wait_ring.mutex);
   if (ctx->wait_ring.id == ring_id) {
      wait_ring = true;
      *out_seqno = ctx->wait_ring.seqno;
   }
   mtx_unlock(&ctx->wait_ring.mutex);
   return wait_ring;
}

static void
npt_context_wake_rings(struct npt_context *ctx,
                       void (*wake)(struct npt_ring *ring))
{
   mtx_lock(&ctx->ring_mutex);
   list_for_each_entry(struct npt_ring, r, &ctx->rings, head) {
      wake(r);
   }
   mtx_unlock(&ctx->ring_mutex);
}

/* A feedback entry can be armed from a thread other than the ring
 * thread that will poll it, and a ring thread with an empty pending list
 * parks in an unbounded wait.  Without this the entry would sit unpolled
 * and the guest would wait forever on a value that is never published. */
void
npt_context_notify_rings_feedback(struct npt_context *ctx)
{
   if (!ctx)
      return;

   npt_context_wake_rings(ctx, npt_ring_notify_feedback);
}

void
npt_context_on_ring_fatal(struct npt_context *ctx)
{
   ctx->cs_fatal_error = true;

   mtx_lock(&ctx->wait_ring.mutex);
   cnd_signal(&ctx->wait_ring.cond);
   mtx_unlock(&ctx->wait_ring.mutex);

   /* Wake any ring thread parked in WAIT_VIRTQUEUE_SEQNO or idle so
    * it observes the fatal flag (both waits share ring->mutex/cond). */
   npt_context_wake_rings(ctx, npt_ring_wake);
}

/* Ring monitor (ALIVE-bit reporter) */

static struct timespec
npt_context_timespec_add(struct timespec a, struct timespec b)
{
   const long NS_PER_SEC = 1000000000;
   a.tv_sec += b.tv_sec;
   a.tv_nsec += b.tv_nsec;
   if (a.tv_nsec >= NS_PER_SEC) {
      a.tv_sec += 1;
      a.tv_nsec -= NS_PER_SEC;
   }
   return a;
}

static int
npt_context_ring_monitor_thread(void *arg)
{
   struct npt_context *ctx = arg;

   char thread_name[16];
   snprintf(thread_name, ARRAY_SIZE(thread_name), "npt-mon-%u", ctx->ctx_id);
   u_thread_setname(thread_name);

   int ret = thrd_busy;
   while (ctx->ring_monitor.started) {
      /* Fire ALIVE on first iteration AND on every period timeout.
       * Treating thrd_timeout as an error would silently wedge the
       * guest watchdog on the first period; only real errors break. */
      if (ret == thrd_busy || ret == thrd_timeout) {
         mtx_lock(&ctx->ring_mutex);
         list_for_each_entry (struct npt_ring, ring, &ctx->rings, head) {
            if (ring->monitor)
               npt_ring_stamp_alive(ring);
         }
         mtx_unlock(&ctx->ring_mutex);
         ret = 0;
      } else if (ret) {
         break;
      }
      /* ret == 0: thrd_success (explicit signal from monitor_fini or
       * period-tightening); re-check started flag at top of loop. */

      mtx_lock(&ctx->ring_monitor.mutex);
      struct timespec ts;
      if ((ret = clock_gettime(CLOCK_REALTIME, &ts))) {
         mtx_unlock(&ctx->ring_monitor.mutex);
         break;
      }

      const uint32_t period_us = ctx->ring_monitor.report_period_us;
      ts = npt_context_timespec_add(
         ts, (struct timespec){ period_us / 1000000,
                                (period_us % 1000000) * 1000 });
      ret = cnd_timedwait(&ctx->ring_monitor.cond, &ctx->ring_monitor.mutex,
                          &ts);
      mtx_unlock(&ctx->ring_monitor.mutex);
   }

   return ret;
}

bool
npt_context_track_unprotected_d3d11_device(struct npt_context *ctx,
                                           uint64_t guest_id,
                                           void *device)
{
   if (!ctx || !guest_id || !device)
      return false;
   mtx_lock(&ctx->ring_mutex);
   if (ctx->multi_ring_seen || ctx->ring_count > 1u) {
      mtx_unlock(&ctx->ring_mutex);
      return false;
   }
   if (ctx->unprotected_d3d11_count == ctx->unprotected_d3d11_cap) {
      uint32_t new_cap = ctx->unprotected_d3d11_cap
         ? ctx->unprotected_d3d11_cap * 2u : 4u;
      void *arr = realloc(ctx->unprotected_d3d11_devices,
                          new_cap * sizeof(*ctx->unprotected_d3d11_devices));
      if (!arr) {
         mtx_unlock(&ctx->ring_mutex);
         return false;
      }
      ctx->unprotected_d3d11_devices = arr;
      ctx->unprotected_d3d11_cap = new_cap;
   }
   ctx->unprotected_d3d11_devices[ctx->unprotected_d3d11_count].guest_id = guest_id;
   ctx->unprotected_d3d11_devices[ctx->unprotected_d3d11_count].device = device;
   ctx->unprotected_d3d11_count++;
   atomic_store_explicit(&ctx->unprotected_d3d11_count_atomic,
                         ctx->unprotected_d3d11_count, memory_order_relaxed);
   mtx_unlock(&ctx->ring_mutex);
   return true;
}

void
npt_context_on_ring_added_locked(struct npt_context *ctx)
{
   ctx->ring_count++;
   if (ctx->ring_count <= 1u)
      return;
   ctx->multi_ring_seen = true;
   for (uint32_t i = 0; i < ctx->unprotected_d3d11_count; i++)
      npt_protect_d3d11_device(ctx->unprotected_d3d11_devices[i].device);
   ctx->unprotected_d3d11_count = 0;
   atomic_store_explicit(&ctx->unprotected_d3d11_count_atomic, 0u,
                         memory_order_relaxed);
}

bool
npt_context_ring_monitor_init(struct npt_context *ctx,
                              uint32_t report_period_us)
{
   assert(report_period_us > 0);

   /* Already started: tighten the period if shorter, kick the thread
    * so it observes the new period. */
   if (ctx->ring_monitor.started) {
      mtx_lock(&ctx->ring_monitor.mutex);
      if (report_period_us < ctx->ring_monitor.report_period_us) {
         ctx->ring_monitor.report_period_us = report_period_us;
         cnd_signal(&ctx->ring_monitor.cond);
      }
      mtx_unlock(&ctx->ring_monitor.mutex);
      return true;
   }

   if (mtx_init(&ctx->ring_monitor.mutex, mtx_plain) != thrd_success)
      goto err_mtx;
   if (cnd_init(&ctx->ring_monitor.cond) != thrd_success)
      goto err_cnd;

   ctx->ring_monitor.report_period_us = report_period_us;
   ctx->ring_monitor.started = true;

   if (thrd_create(&ctx->ring_monitor.thread, npt_context_ring_monitor_thread,
                   ctx) != thrd_success)
      goto err_thrd;

   return true;

err_thrd:
   ctx->ring_monitor.started = false;
   cnd_destroy(&ctx->ring_monitor.cond);
err_cnd:
   mtx_destroy(&ctx->ring_monitor.mutex);
err_mtx:
   return false;
}

static void
npt_context_ring_monitor_fini(struct npt_context *ctx)
{
   if (!ctx->ring_monitor.started)
      return;

   mtx_lock(&ctx->ring_monitor.mutex);
   ctx->ring_monitor.started = false;
   cnd_signal(&ctx->ring_monitor.cond);
   mtx_unlock(&ctx->ring_monitor.mutex);

   thrd_join(ctx->ring_monitor.thread, NULL);

   cnd_destroy(&ctx->ring_monitor.cond);
   mtx_destroy(&ctx->ring_monitor.mutex);
}

bool
npt_context_wait_ring_seqno(struct npt_context *ctx,
                            struct npt_ring *ring,
                            uint32_t ring_seqno)
{
   bool ok = true;

   mtx_lock(&ctx->wait_ring.mutex);
   /* Release-store so the producer's lockless acquire-load in
    * on_ring_seqno_update sees this assignment before any subsequent
    * cmd-publish + on_ring_seqno_update races to wake us. */
   atomic_store_explicit(&ctx->wait_ring.id, ring->id,
                         memory_order_release);
   ctx->wait_ring.seqno = ring_seqno;
   while (!ctx->cs_fatal_error && ok &&
          !npt_seqno_ge(npt_ring_load_head(ring), ring_seqno)) {
      ok = cnd_wait(&ctx->wait_ring.cond, &ctx->wait_ring.mutex) ==
           thrd_success;
   }
   atomic_store_explicit(&ctx->wait_ring.id, (uint64_t)0,
                         memory_order_release);
   mtx_unlock(&ctx->wait_ring.mutex);

   return ok;
}

/* cmd_type groups: 0 = transport (consumer-defined), 1-3 = top-level,
 * 255 = COM.  Transport commands must be intercepted here; the
 * protocol's default dispatcher sets fatal on them. */
bool
npt_context_dispatch_one_command(struct npt_context *ctx,
                                 struct npt_dispatch_context *dispatch,
                                 struct npt_cs_decoder *dec,
                                 struct npt_cs_encoder *enc)
{
   struct npt_command_header peek;
   npt_cs_decoder_peek(dec, sizeof(peek), &peek, sizeof(peek));
   if (npt_cs_decoder_get_fatal(dec))
      return false;

   const uint32_t group = (peek.cmd_type >> 24) & 0xFFu;

   if (group == 0) {
      npt_cs_decoder_read(dec, sizeof(peek), &peek, sizeof(peek));
      if (!npt_transport_dispatch(ctx, dispatch, dec, enc, &peek)) {
         npt_log("unhandled transport command: cmd_type=0x%08x",
                 peek.cmd_type);
         npt_cs_decoder_set_fatal(dec);
         return false;
      }
      /* A matched transport handler may still set fatal; the common
       * tail check catches that. */
   } else {
      /* Generated dispatcher reads its own header. */
      npt_dispatch_command(dispatch);
      /* Event handles the decode substituted stay pinned for the
       * duration of the call they were passed to. */
      npt_event_unpin_dispatched(ctx);
   }

   return !npt_cs_decoder_get_fatal(dec);
}

bool
npt_context_submit_cmd(struct npt_context *ctx, const void *buffer, size_t size)
{
   if (ctx->cs_fatal_error)
      return false;

   struct npt_cs_decoder *dec = &ctx->decoder;
   npt_cs_decoder_set_buffer_stream(dec, buffer, size);

   while (npt_cs_decoder_has_command(dec)) {
      if (!npt_context_dispatch_one_command(ctx, &ctx->dispatch, dec,
                                            &ctx->encoder)) {
         npt_log("context %u: dispatch failed", ctx->ctx_id);
         npt_cs_decoder_reset(dec);
         return false;
      }
   }

   npt_cs_decoder_reset(dec);
   return true;
}

bool
npt_context_submit_fence(struct npt_context *ctx,
                         uint32_t ring_idx,
                         uint64_t fence_id)
{
   /* ring_idx 0 = CPU timeline, retire immediately. */
   if (ring_idx == 0) {
      ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
      return true;
   }

   if (ring_idx >= ARRAY_SIZE(ctx->sync_queues)) {
      npt_log("submit_fence: invalid ring_idx %u", ring_idx);
      return false;
   }

   /* Non-event rings (below NPT_EVENT_RING_BASE) carry no wait source;
    * retire on the CPU timeline. */
   if (ring_idx < NPT_EVENT_RING_BASE) {
      ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
      return true;
   }

   /* Event rings: the wait source comes from a pending ARM_EVENT_FENCE.
    * Fence and ARM travel on independent channels, so either may arrive
    * first; pop the ARM or park the fence atomically.  Retiring on a
    * miss is not an option -- it completes the guest's fence wait before
    * the GPU work has run. */
   struct npt_event_paired paired;
   int sync_fd = npt_event_pop_arm_or_park_fence(ctx, ring_idx, fence_id,
                                                 &paired);
   if (sync_fd == NPT_EVENT_FENCE_PARKED)
      return true;
   if (sync_fd < 0) {
      /* Allocation failure: retiring early is still wrong, but wedging
       * the guest is worse.  Loud. */
      npt_log("submit_fence: PARK FAILED (ring=%u id=%" PRIu64 ") -- "
              "retiring EARLY", ring_idx, fence_id);
      ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
      return true;
   }

   return npt_context_pair_event_fence(ctx, ring_idx, fence_id, &paired);
}

bool
npt_context_pair_event_fence(struct npt_context *ctx,
                             uint32_t ring_idx, uint64_t fence_id,
                             const struct npt_event_paired *paired)
{
   int sync_fd = paired->fd;
   /* No vkGetDeviceQueue2 equivalent: create the sync queue on
    * first use for a given ring_idx. */
   mtx_lock(&ctx->sync_queues_mutex);
   struct npt_queue *queue = ctx->sync_queues[ring_idx];
   if (!queue) {
      queue = npt_queue_create(ctx, ring_idx);
      if (!queue) {
         mtx_unlock(&ctx->sync_queues_mutex);
         npt_log("pair_event_fence: failed to create sync queue for "
                 "ring_idx %u", ring_idx);
         close(sync_fd);
         npt_event_release_proxy(ctx, paired->release_proxy);
         if (paired->check_fence)
            npt_d3d12_gate_release(paired->check_fence);
         ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
         return true;
      }
      ctx->sync_queues[ring_idx] = queue;
   }
   mtx_unlock(&ctx->sync_queues_mutex);

   if (!npt_queue_sync_submit(queue, ring_idx, fence_id, paired)) {
      /* The submit released the paired wait source, so nothing is left
       * that could ever retire this fence.  Retiring early is wrong;
       * leaving the guest's wait outstanding for good is worse. */
      npt_log("pair_event_fence: sync submit failed (ring=%u id=%" PRIu64
              ") -- retiring EARLY", ring_idx, fence_id);
      ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
      return false;
   }

   return true;
}

static bool
npt_context_insert_resource_locked(struct npt_context *ctx,
                                     struct npt_resource *res,
                                     uint32_t res_gen)
{
   const uint32_t res_id = res->res_id;
   if (res_id && (uint64_t)(res_id - 1u) < NPT_FAST_RES_MAX_ID) {
      const uint32_t idx = res_id - 1u;
      const uint32_t c = idx >> NPT_FAST_RES_CHUNK_SHIFT;
      const uint32_t s = idx & (NPT_FAST_RES_CHUNK_SIZE - 1u);
      struct npt_fast_res_slot *chunk =
         atomic_load_explicit(&ctx->fast_res_chunks[c], memory_order_relaxed);
      if (!chunk) {
         chunk = calloc(NPT_FAST_RES_CHUNK_SIZE, sizeof(*chunk));
         if (chunk)
            atomic_store_explicit(&ctx->fast_res_chunks[c], chunk,
                                  memory_order_release);
      }
      if (chunk) {
         npt_fast_res_write_slot(&chunk[s], res, res_gen);
         return true;
      }
      ctx->fast_res_has_overflow = true;
   } else {
      ctx->fast_res_has_overflow = true;
   }
   _mesa_hash_table_insert(ctx->resource_table, &res->res_id, res);
   return true;
}

bool
npt_context_create_resource(struct npt_context *ctx,
                            uint32_t res_id,
                            uint64_t blob_id,
                            uint64_t blob_size,
                            UNUSED uint32_t blob_flags,
                            struct virgl_context_blob *out_blob)
{
   if (blob_id == 0) {
      /* SHM resource (ring buffer or generic shared memory). */
      int fd = os_create_anonymous_file(blob_size, "npt-shmem");
      if (fd < 0)
         return false;

      void *data = mmap(NULL, blob_size, PROT_WRITE | PROT_READ, MAP_SHARED, fd, 0);
      if (data == MAP_FAILED) {
         close(fd);
         return false;
      }

#ifdef __linux__
      /* Seal against shrink so the memfd can back a udmabuf for a D3D12
       * heap import.  Failure is not fatal: UDMABUF_CREATE then fails
       * cleanly and the guest degrades to the sync-map path. */
      if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) < 0)
         npt_log("create_resource: F_ADD_SEALS(F_SEAL_SHRINK) on res %u "
                 "failed (errno %d); heap imports will fall back",
                 res_id, errno);
#endif

      /* Ownership of the original fd leaves via out_blob, so keep a dup
       * for a later heap import to wrap. */
      int dup_fd = dup(fd);
      if (dup_fd < 0)
         npt_log("create_resource: dup(fd) for res %u failed (errno %d); "
                 "heap imports will fall back", res_id, errno);

      mtx_lock(&ctx->resource_mutex);
      if (npt_context_get_resource_locked(ctx, res_id)) {
         mtx_unlock(&ctx->resource_mutex);
         npt_log("create_resource: duplicate res_id %u", res_id);
         munmap(data, blob_size);
         if (dup_fd >= 0)
            close(dup_fd);
         close(fd);
         return false;
      }
      uint32_t gen = 0;
      struct npt_resource *res = npt_resource_alloc_locked(ctx, &gen);
      if (!res) {
         mtx_unlock(&ctx->resource_mutex);
         munmap(data, blob_size);
         if (dup_fd >= 0)
            close(dup_fd);
         close(fd);
         return false;
      }
      res->res_id = res_id;
      res->fd_type = VIRGL_RESOURCE_FD_SHM;
      res->size = blob_size;
      res->u.data = data;
      res->u.fd = dup_fd;
      atomic_store_explicit(&res->ref_state, ((uint64_t)gen << 32) | 1ull,
                            memory_order_release);
      npt_context_insert_resource_locked(ctx, res, gen);
      mtx_unlock(&ctx->resource_mutex);

      /* CACHED, not WC: the host maps these pages write-back, so a WC
       * guest mapping of the same physical pages would alias two
       * incoherent cacheability attributes.  Persistently-mapped heaps
       * also hand these pages straight to the app, where write-back is
       * mandatory for read performance. */
      *out_blob = (struct virgl_context_blob){
         .type = VIRGL_RESOURCE_FD_SHM,
         .u.fd = fd,
         .map_info = VIRGL_RENDERER_MAP_CACHE_CACHED,
      };

      return true;
   } else {
      /* Server-created blob (a shared texture's dmabuf export) staged
       * earlier by EXPORT_BLOB. */
      mtx_lock(&ctx->pending_blob_mutex);
      struct hash_entry *entry =
         _mesa_hash_table_search(ctx->pending_blob_table, &blob_id);
      struct npt_pending_blob *pb = entry ? entry->data : NULL;
      if (pb)
         _mesa_hash_table_remove(ctx->pending_blob_table, entry);
      mtx_unlock(&ctx->pending_blob_mutex);

      if (!pb)
         return false;

      /* Record the binding in the resource table too, so a same-
       * context SHARED_OPEN_RES on this res_id resolves without an
       * attach round-trip (attach is deduped for the creating
       * context).  The table owns its own dup. */
      if (pb->fd_type == NPT_SHARED_FD_TYPE) {
         int table_fd = dup(pb->fd);
         if (table_fd >= 0 &&
             !npt_context_import_resource(ctx, res_id, pb->fd_type,
                                          table_fd, pb->size))
            close(table_fd);
      }

      *out_blob = (struct virgl_context_blob){
         .type = pb->fd_type,
         .u.fd = pb->fd,
         .map_info = 0,
         .export_format = pb->virgl_format,
      };
      free(pb);

      return true;
   }
}

bool
npt_context_register_pending_blob(struct npt_context *ctx,
                                  uint64_t blob_id,
                                  enum virgl_resource_fd_type fd_type,
                                  int fd,
                                  uint64_t size,
                                  uint32_t virgl_format)
{
   struct npt_pending_blob *pb = calloc(1, sizeof(*pb));
   if (!pb)
      return false;

   pb->blob_id = blob_id;
   pb->fd_type = fd_type;
   pb->fd = fd;
   pb->size = size;
   pb->virgl_format = virgl_format;

   mtx_lock(&ctx->pending_blob_mutex);
   _mesa_hash_table_insert(ctx->pending_blob_table, &pb->blob_id, pb);
   mtx_unlock(&ctx->pending_blob_mutex);

   return true;
}

bool
npt_context_import_resource(struct npt_context *ctx,
                            uint32_t res_id,
                            enum virgl_resource_fd_type fd_type,
                            int fd,
                            uint64_t size)
{
   uint8_t *data = NULL;

   /* Defer fd ownership until the table insert succeeds: on
    * duplicate-id rejection the caller still owns the original fd. */
   switch (fd_type) {
   case VIRGL_RESOURCE_FD_SHM:
      data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (data == MAP_FAILED)
         return false;
      break;
   case VIRGL_RESOURCE_FD_DMABUF:
   case VIRGL_RESOURCE_FD_OPAQUE:
      break;
   default:
      return false;
   }

   mtx_lock(&ctx->resource_mutex);
   if (npt_context_get_resource_locked(ctx, res_id)) {
      mtx_unlock(&ctx->resource_mutex);
      npt_log("import_resource: duplicate res_id %u", res_id);
      if (fd_type == VIRGL_RESOURCE_FD_SHM && data)
         munmap(data, size);
      return false;
   }

   uint32_t gen = 0;
   struct npt_resource *res = npt_resource_alloc_locked(ctx, &gen);
   if (!res) {
      mtx_unlock(&ctx->resource_mutex);
      if (fd_type == VIRGL_RESOURCE_FD_SHM && data)
         munmap(data, size);
      return false;
   }

   /* Take fd ownership.  For shm the mapping serves the data windows,
    * but the fd is kept as well: on hosts where shared textures ride
    * shm, SHARED_OPEN_RES re-exports it to the D3D library. */
   res->res_id = res_id;
   res->fd_type = fd_type;
   res->size = size;
   res->u.data = data;
   res->u.fd = fd;
   atomic_store_explicit(&res->ref_state, ((uint64_t)gen << 32) | 1ull,
                         memory_order_release);
   npt_context_insert_resource_locked(ctx, res, gen);
   mtx_unlock(&ctx->resource_mutex);

   return true;
}

void
npt_context_destroy_resource(struct npt_context *ctx, uint32_t res_id)
{
   /* Detach the table entry first; the local `res` pointer survives as
    * the stream-identity cookie for the ring scan below. */
   mtx_lock(&ctx->resource_mutex);
   struct npt_resource *res = NULL;
   if (res_id && (uint64_t)(res_id - 1u) < NPT_FAST_RES_MAX_ID) {
      const uint32_t idx = res_id - 1u;
      struct npt_fast_res_slot *chunk =
         atomic_load_explicit(&ctx->fast_res_chunks[idx >> NPT_FAST_RES_CHUNK_SHIFT],
                              memory_order_relaxed);
      if (chunk) {
         struct npt_fast_res_slot *slot =
            &chunk[idx & (NPT_FAST_RES_CHUNK_SIZE - 1u)];
         res = atomic_load_explicit(&slot->res, memory_order_relaxed);
         if (res)
            npt_fast_res_write_slot(slot, NULL, 0u);
      }
   }
   if (!res && ctx->fast_res_has_overflow) {
      struct hash_entry *entry =
         _mesa_hash_table_search(ctx->resource_table, &res_id);
      if (entry) {
         res = entry->data;
         _mesa_hash_table_remove(ctx->resource_table, entry);
      }
   }
   mtx_unlock(&ctx->resource_mutex);

   if (!res)
      return;

   /* Mark fatal if the resource is the active stream of the encoder
    * or any ring. */
   if (!npt_cs_encoder_check_stream(&ctx->encoder, res))
      ctx->cs_fatal_error = true;

   /* Detach doomed rings under ring_mutex, then stop+destroy after
    * dropping it: npt_ring_stop joins the ring thread, which can
    * re-enter via on_ring_seqno_update — holding ring_mutex across
    * the join would deadlock. */
   struct list_head doomed;
   list_inithead(&doomed);

   mtx_lock(&ctx->ring_mutex);
   list_for_each_entry_safe (struct npt_ring, ring, &ctx->rings, head) {
      if (ring->resource == res ||
          !npt_cs_decoder_check_stream(&ring->decoder, res) ||
          !npt_cs_encoder_check_stream(&ring->encoder, res)) {
         ctx->cs_fatal_error = true;
         list_del(&ring->head);
         list_addtail(&ring->head, &doomed);
      }
   }
   mtx_unlock(&ctx->ring_mutex);

   list_for_each_entry_safe (struct npt_ring, ring, &doomed, head) {
      npt_ring_stop(ring);
      npt_ring_destroy(ring);
   }

   /* Drop the table's ref (1 -> 0 unless a heap import or ring command
    * still holds a pin, in which case the last unpin completes the free). */
   const uint64_t prev = atomic_fetch_sub_explicit(&res->ref_state, 1ull,
                                                   memory_order_acq_rel);
   const uint32_t old_refs = (uint32_t)prev;
   assert(old_refs > 0u);
   if (old_refs > 1u) {
      npt_log("destroy_resource: res %u still pinned by %u D3D12 heap "
              "import(s) or ring command(s); DEFERRING munmap (zombie)",
              res_id, old_refs - 1u);
      return;
   }

   npt_resource_release_backing(res);
   mtx_lock(&ctx->resource_mutex);
   res->next_free = ctx->res_freelist;
   ctx->res_freelist = res;
   mtx_unlock(&ctx->resource_mutex);
}
