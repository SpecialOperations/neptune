/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D11 resource manipulation for the RESOURCE_{UPDATE, MAP, UNMAP}
 * transport commands.  Resolves host resources via the object table,
 * walks the COM vtable for D3D11 Map/Unmap/Update, and (for MAP)
 * stashes sync-map state per (resource, subresource) so the matching
 * UNMAP can write back.
 */

#include "npt_resource.h"

#include <stdlib.h>
#include <string.h>

#include "npt_com.h"
#include "npt_context.h"
#include "npt_transport_defs.h"
#include "npt_texture_copy.h"
#include "npt_library.h"
#include "npt_renderer.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d12resource.h"

/* Obelisk test trace (NPT_TRACE_TEXUPD=<max lines>): every texture update path with the texture's description, to
 * find which path the game's partial texture updates take. Off by default. */
#include <stdio.h>
#include <stdarg.h>
/* Obelisk test stats (NPT_TRACE_UNMAP=1): bytes copied by UNMAP per 5 s, split by map kind. */
#include <time.h>
static struct { uint64_t t0, n[3], bytes[3], maxb[3]; } npt_unmap_stats;

static void
npt_unmap_account(uint32_t access_flags, uint64_t bytes)
{
   const int k = !access_flags ? 0 : (access_flags & NPT_MAP_ACCESS_DISCARD) ? 1 : 2;
   npt_unmap_stats.n[k]++;
   npt_unmap_stats.bytes[k] += bytes;
   if (bytes > npt_unmap_stats.maxb[k])
      npt_unmap_stats.maxb[k] = bytes;
#ifdef __APPLE__
   const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
   struct timespec ts;
   const uint64_t now = clock_gettime(CLOCK_MONOTONIC, &ts) == 0
      ? (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec : 0;
#endif
   if (!npt_unmap_stats.t0)
      npt_unmap_stats.t0 = now;
   if (now - npt_unmap_stats.t0 >= 5000000000ull) {
      static const char *const names[3] = { "sync", "discard", "no_overwrite" };
      for (int i = 0; i < 3; i++)
         fprintf(stderr, "unmap stats 5 s: %s %llu unmaps, %.1f MiB copied, max %.1f KiB\n", names[i],
                 (unsigned long long)npt_unmap_stats.n[i], npt_unmap_stats.bytes[i] / 1048576.0,
                 npt_unmap_stats.maxb[i] / 1024.0);
      memset(npt_unmap_stats.n, 0, sizeof(npt_unmap_stats.n));
      memset(npt_unmap_stats.bytes, 0, sizeof(npt_unmap_stats.bytes));
      memset(npt_unmap_stats.maxb, 0, sizeof(npt_unmap_stats.maxb));
      npt_unmap_stats.t0 = now;
   }
}

static void
npt_trace_tex(void *resource, const char *fmt, ...)
{
   if (npt_trace_texupd_budget <= 0 || !resource)
      return;
   PFN_ID3D11Resource_GetType get_type =
      NPT_COM_VTBL_FUNC(PFN_ID3D11Resource_GetType, npt_com_vtable(resource), NPT_VTBL_ID3D11Resource_GetType);
   D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
   get_type(resource, &dim);
   if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
      return;
   D3D11_TEXTURE2D_DESC d;
   memset(&d, 0, sizeof(d));
   PFN_ID3D11Texture2D_GetDesc get_desc =
      NPT_COM_VTBL_FUNC(PFN_ID3D11Texture2D_GetDesc, npt_com_vtable(resource), NPT_VTBL_ID3D11Texture2D_GetDesc);
   get_desc(resource, &d);
   char msg[256];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(msg, sizeof(msg), fmt, ap);
   va_end(ap);
   npt_trace_texupd_budget--;
   fprintf(stderr, "texupd: tex %p %ux%u fmt %u mips %u arr %u usage %u bind 0x%x cpu 0x%x: %s\n", resource,
           d.Width, d.Height, (unsigned)d.Format, d.MipLevels, d.ArraySize, (unsigned)d.Usage, d.BindFlags,
           d.CPUAccessFlags, msg);
}

void
npt_resource_update(struct npt_context *ctx,
                    struct npt_cs_decoder *dec,
                    uint64_t resource_id, uint32_t subresource,
                    uint32_t row_pitch, uint32_t depth_pitch,
                    UNUSED uint32_t byte_size,
                    bool has_box,
                    uint32_t box_left, uint32_t box_top, uint32_t box_front,
                    uint32_t box_right, uint32_t box_bottom, uint32_t box_back,
                    const void *payload)
{
   /* Recover the device and immediate context from the resource.
    * Both calls add refs that we release after UpdateSubresource. */
   npt_object_type res_type = 0;
   void *resource = npt_context_lookup_object_cached(
      ctx, dec, resource_id, NPT_OBJECT_TYPE_IUNKNOWN, &res_type);
   if (!resource) {
      npt_log("resource_update: NULL resource");
      return;
   }

   /* A D3D12 resource is not an ID3D11DeviceChild: slot 3 of its vtable is
    * GetPrivateData, so the D3D11 path below would call the wrong method
    * entirely and the update would be lost with no error anywhere. Route it
    * through the D3D12 API, which takes the same (subresource, box, pitches)
    * shape. WriteToSubresource requires the resource to be mapped, and the
    * guest's no-pointer Map is local bookkeeping that never reaches the host,
    * so the bracket has to be applied here. */
   if (npt_context_type_is(res_type, NPT_OBJECT_TYPE_ID3D12RESOURCE)) {
      PFN_ID3D12Resource_WriteToSubresource wts12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_WriteToSubresource,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_WriteToSubresource);
      if (!wts12) {
         npt_log("resource_update: no D3D12 WriteToSubresource");
         return;
      }
      D3D12_BOX box12;
      const D3D12_BOX *box12_arg = NULL;
      if (has_box) {
         box12.left   = box_left;
         box12.top    = box_top;
         box12.front  = box_front;
         box12.right  = box_right;
         box12.bottom = box_bottom;
         box12.back   = box_back;
         box12_arg = &box12;
      }
      PFN_ID3D12Resource_Map map12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Map, npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Map);
      PFN_ID3D12Resource_Unmap unmap12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Unmap, npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Unmap);
      const bool mapped = map12 && !NPT_FAILED(map12(resource, subresource,
                                                     NULL, NULL));
      HRESULT hr = wts12(resource, subresource, box12_arg, payload,
                         row_pitch, depth_pitch);
      if (mapped && unmap12)
         unmap12(resource, subresource, NULL);
      if (NPT_FAILED(hr))
         npt_log("resource_update: D3D12 WriteToSubresource sub %u failed "
                 "0x%08x (mapped=%d pitch=%u/%u)", subresource,
                 (unsigned)hr, (int)mapped, row_pitch, depth_pitch);
      return;
   }

   ID3D11Device *device = NULL;
   PFN_ID3D11DeviceChild_GetDevice get_dev =
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceChild_GetDevice,
                        npt_com_vtable(resource),
                        NPT_VTBL_ID3D11DeviceChild_GetDevice);
   get_dev(resource, &device);
   if (!device) {
      npt_log("resource_update: GetDevice returned NULL");
      return;
   }

   ID3D11DeviceContext *imm_ctx = NULL;
   PFN_ID3D11Device_GetImmediateContext get_ctx =
      NPT_COM_VTBL_FUNC(PFN_ID3D11Device_GetImmediateContext,
                        npt_com_vtable(device),
                        NPT_VTBL_ID3D11Device_GetImmediateContext);
   get_ctx(device, &imm_ctx);
   if (!imm_ctx) {
      npt_log("resource_update: GetImmediateContext returned NULL");
      npt_com_release(device);
      return;
   }

   D3D11_BOX box;
   const D3D11_BOX *box_arg = NULL;
   if (has_box) {
      box.left   = box_left;
      box.top    = box_top;
      box.front  = box_front;
      box.right  = box_right;
      box.bottom = box_bottom;
      box.back   = box_back;
      box_arg = &box;
   }

   PFN_ID3D11DeviceContext_UpdateSubresource update =
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_UpdateSubresource,
                        npt_com_vtable(imm_ctx),
                        NPT_VTBL_ID3D11DeviceContext_UpdateSubresource);
   if (unlikely(npt_trace_texupd_budget > 0))
      npt_trace_tex(resource, "update sub %u box %s %u,%u-%u,%u pitch %u bytes %u", subresource, has_box ? "yes" : "no",
                    box_left, box_top, box_right, box_bottom, row_pitch, byte_size);
   update(imm_ctx, resource, subresource, box_arg, payload,
          row_pitch, depth_pitch);

   npt_com_release(imm_ctx);
   npt_com_release(device);
}

/* MAP and UNMAP name their API family with context_id: zero means a
 * D3D12 resource the guest maps directly, non-zero the ID3D11DeviceContext
 * to map it through.  Each family keeps an unrelated method at the slots
 * the other's path calls (ID3D12Resource::Map is slot 8, SetEvictionPriority
 * on an ID3D11Resource), so a context_id disagreeing with what the resource
 * is would call the wrong method and report nothing.  The field still
 * selects -- a resource registered under no precise type answers to either
 * family -- and the object table only vetoes a definite contradiction. */
static inline bool
npt_resource_family_matches_type(npt_object_type actual_type,
                                 uint64_t resource_id,
                                 uint64_t context_id, const char *what)
{
   const npt_object_type want = context_id ? NPT_OBJECT_TYPE_ID3D11RESOURCE
                                           : NPT_OBJECT_TYPE_ID3D12RESOURCE;
   if (likely(npt_context_type_is(actual_type, want)))
      return true;

   npt_log("%s: resource 0x%" PRIx64 " is not a D3D%s resource "
           "(context_id 0x%" PRIx64 ")", what, resource_id,
           context_id ? "11" : "12", context_id);
   return false;
}

/* Returns 0 on invalid flags (causes D3D11 Map to fail). */
static D3D11_MAP
npt_access_flags_to_d3d11_map(uint32_t access_flags)
{
   const bool read = access_flags & NPT_MAP_ACCESS_READ;
   const bool write = access_flags & NPT_MAP_ACCESS_WRITE;

   if (read && write)
      return D3D11_MAP_READ_WRITE;
   if (read)
      return D3D11_MAP_READ;
   if (access_flags & NPT_MAP_ACCESS_DISCARD)
      return D3D11_MAP_WRITE_DISCARD;
   if (access_flags & NPT_MAP_ACCESS_NO_OVERWRITE)
      return D3D11_MAP_WRITE_NO_OVERWRITE;
   if (write)
      return D3D11_MAP_WRITE;

   return (D3D11_MAP)0;
}

/* ---- per-context sync-map bookkeeping --------------------------------- */

static struct npt_sync_map_entry *
npt_sync_map_find(struct npt_context *ctx, uint64_t resource_id,
                  uint32_t subresource)
{
   for (uint32_t i = 0; i < ctx->sync_maps.count; ++i) {
      struct npt_sync_map_entry *e = &ctx->sync_maps.entries[i];
      if (e->resource_id == resource_id && e->subresource == subresource)
         return e;
   }
   return NULL;
}

static struct npt_sync_map_entry *
npt_sync_map_add(struct npt_context *ctx)
{
   if (ctx->sync_maps.count == ctx->sync_maps.cap) {
      uint32_t cap = ctx->sync_maps.cap ? ctx->sync_maps.cap * 2 : 8;
      struct npt_sync_map_entry *e =
         realloc(ctx->sync_maps.entries, cap * sizeof(*e));
      if (!e)
         return NULL;
      ctx->sync_maps.entries = e;
      ctx->sync_maps.cap = cap;
   }
   return &ctx->sync_maps.entries[ctx->sync_maps.count++];
}

static void
npt_sync_map_remove(struct npt_context *ctx, struct npt_sync_map_entry *e)
{
   uint32_t idx = (uint32_t)(e - ctx->sync_maps.entries);
   ctx->sync_maps.entries[idx] =
      ctx->sync_maps.entries[--ctx->sync_maps.count];
}

HRESULT
npt_resource_map(struct npt_context *ctx,
                 struct npt_cs_decoder *dec,
                 uint64_t context_id, uint64_t resource_id,
                 uint32_t subresource, uint32_t access_flags,
                 uint32_t api_map_flags,
                 struct npt_resource *shmem_res, uint32_t shmem_res_id,
                 uint64_t read_range_begin,
                 uint64_t read_range_end,
                 uint64_t byte_size,
                 uint32_t mip_height, uint32_t mip_depth,
                 uint32_t shmem_offset,
                 uint32_t *out_row_pitch, uint32_t *out_depth_pitch,
                 uint32_t *out_mapped_size)
{
   *out_row_pitch = 0;
   *out_depth_pitch = 0;
   *out_mapped_size = 0;

   npt_object_type res_type = 0;
   void *resource = npt_context_lookup_object_cached(
      ctx, dec, resource_id, NPT_OBJECT_TYPE_IUNKNOWN, &res_type);
   if (!resource) {
      npt_log("map_resource: NULL resource");
      return NPT_E_FAIL;
   }
   if (!npt_resource_family_matches_type(res_type, resource_id, context_id,
                                         "map_resource"))
      return NPT_E_INVALIDARG;

   if (!shmem_res) {
      npt_log("map_resource: invalid SHM resource %u", shmem_res_id);
      return NPT_E_FAIL;
   }

   if ((uint64_t)shmem_offset >= shmem_res->size) {
      npt_log("map_resource: shmem_offset %u exceeds shmem size %zu",
              shmem_offset, shmem_res->size);
      return NPT_E_FAIL;
   }

   D3D11_MAPPED_SUBRESOURCE mapped;
   memset(&mapped, 0, sizeof(mapped));
   HRESULT hr;

   if (!context_id) {
      /* RowPitch/DepthPitch stay 0: this path serves buffers, and the
       * guest computes texture layouts via GetCopyableFootprints. */
      D3D12_RANGE read_range;
      const D3D12_RANGE *rr = NULL;
      if (read_range_begin != NPT_MAP_RANGE_NULL) {
         read_range.Begin = (SIZE_T)read_range_begin;
         read_range.End = (SIZE_T)read_range_end;
         rr = &read_range;
      }

      void *pData = NULL;
      PFN_ID3D12Resource_Map map12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Map,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Map);
      if (!map12) {
         npt_log("map_resource: no D3D12 Map");
         return NPT_E_FAIL;
      }
      hr = map12(resource, subresource, rr, &pData);
      if (NPT_FAILED(hr))
         return hr;
      if (!pData) {
         npt_log("map_resource: D3D12 Map returned NULL data");
         return NPT_E_FAIL;
      }
      mapped.pData = pData;
   } else {
      void *imm_ctx = npt_context_lookup_object_cached(
         ctx, dec, context_id, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT, NULL);
      if (!imm_ctx) {
         npt_log("map_resource: NULL immediate context");
         return NPT_E_FAIL;
      }

      /* Direct SHM import aliases guest memory without staging copies, so
       * restrict it strictly to ID3D11Buffer objects backed by dedicated
       * persistent SHM (never transient reusable map_pool slots or READ maps). */
      struct npt_d3d_library *lib = npt_renderer_get_library();
      const bool direct = (access_flags & NPT_MAP_ACCESS_DIRECT_SHM) != 0;
      if (lib && lib->backend == NPT_BACKEND_DXMT && lib->pfn_buffer_import_shm &&
          npt_context_type_is(res_type, NPT_OBJECT_TYPE_ID3D11BUFFER) &&
          !mip_height && !mip_depth &&
          (direct || (access_flags & NPT_MAP_ACCESS_PERSISTENT)) &&
          !(access_flags & NPT_MAP_ACCESS_READ) &&
          api_map_flags == 0 &&
          shmem_res->fd_type == VIRGL_RESOURCE_FD_SHM && shmem_res->u.fd >= 0 &&
          !npt_disable_direct_map_pool) {
         uint64_t direct_sz = byte_size ? byte_size : shmem_res->size - shmem_offset;
         if (direct_sz > shmem_res->size - shmem_offset)
            direct_sz = shmem_res->size - shmem_offset;
         struct npt_resource *pinned_shm =
            npt_context_pin_shm_resource(ctx, shmem_res_id);
         if (pinned_shm) {
            ID3D11Device *dev11 = NULL;
            PFN_ID3D11DeviceChild_GetDevice get_dev11 = NPT_COM_VTBL_FUNC(
               PFN_ID3D11DeviceChild_GetDevice, npt_com_vtable(resource),
               NPT_VTBL_ID3D11DeviceChild_GetDevice);
            if (get_dev11)
               get_dev11(resource, &dev11);
            if (dev11) {
               HRESULT dhr = lib->pfn_buffer_import_shm(
                  dev11, resource, pinned_shm->u.fd, shmem_offset, direct_sz);
               npt_com_release(dev11);
               if (!NPT_FAILED(dhr)) {
                  struct npt_resource *old_shm_res = NULL;
                  mtx_lock(&ctx->sync_maps.mutex);
                  struct npt_sync_map_entry *entry =
                     npt_sync_map_find(ctx, resource_id, subresource);
                  if (entry) {
                     old_shm_res = entry->direct_shm_res;
                     entry->direct_shm_res = NULL;
                  } else {
                     entry = npt_sync_map_add(ctx);
                  }
                  if (!entry) {
                     mtx_unlock(&ctx->sync_maps.mutex);
                     if (old_shm_res)
                        npt_context_unpin_resource(ctx, old_shm_res);
                     npt_context_unpin_resource(ctx, pinned_shm);
                     return NPT_E_OUTOFMEMORY;
                  }
                  *entry = (struct npt_sync_map_entry){
                     .resource_id    = resource_id,
                     .subresource    = subresource,
                     .access_flags   = access_flags,
                     .mapped_data    = NULL,
                     .mapped_size    = (uint32_t)direct_sz,
                     .persistent     = false,
                     .direct_shm     = true,
                     .direct_shm_res = pinned_shm,
                  };
                  mtx_unlock(&ctx->sync_maps.mutex);
                  if (old_shm_res)
                     npt_context_unpin_resource(ctx, old_shm_res);
                  *out_row_pitch = (uint32_t)direct_sz;
                  *out_depth_pitch = (uint32_t)direct_sz;
                  *out_mapped_size = (uint32_t)direct_sz;
                  return direct ? NPT_S_DIRECT_SHM : dhr;
               }
            }
            npt_context_unpin_resource(ctx, pinned_shm);
         }
      }

      if (direct)
         return NPT_E_FAIL;
      D3D11_MAP d3d11_map_type = npt_access_flags_to_d3d11_map(access_flags);

      /* May block on GPU sync; the guest's spin on the ring head
       * propagates the stall. */
      PFN_ID3D11DeviceContext_Map map_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Map);
      hr = map_fn(imm_ctx, resource, subresource,
                  d3d11_map_type, api_map_flags, &mapped);

      if (NPT_FAILED(hr))
         return hr;
   }

   /* Memcpy bound for READ (and matching WRITE on the Unmap path):
    *   1. (mip_height, mip_depth) for textures — tightest, required
    *      since the guest can't know RowPitch ahead of Map.
    *   2. byte_size for buffers.
    *   3. shmem size as fallback.
    * Clamped to shmem_res->size so an oversized blob can't over-read
    * past D3D's mapped region into unrelated host memory. */
   uint64_t bound;
   if (mip_height && mip_depth) {
      bound = (uint64_t)mapped.RowPitch *
              (uint64_t)mip_height *
              (uint64_t)mip_depth;
   } else {
      bound = byte_size ? byte_size : shmem_res->size - shmem_offset;
   }
   if (bound > shmem_res->size - shmem_offset)
      bound = shmem_res->size - shmem_offset;
   const uint32_t mapped_size = (uint32_t)bound;

   /* Obelisk: a D3D11 Map that is not WRITE_DISCARD keeps the resource contents (MAP_WRITE, READ_WRITE, and
    * WRITE_NO_OVERWRITE, whose unwritten bytes stay valid), and the Unmap ships the whole slot back. Copy the
    * current contents into the slot for those too, not only for READ: Rocket League's Scaleform glyph cache copies
    * its atlas into a CPU-write staging texture, maps it with MAP_WRITE, adds glyphs and uploads the whole mapped
    * image; with an empty slot each upload erased the older glyphs (text disappearing, run 20261003T025108). */
   const bool keep_contents = context_id && (access_flags & NPT_MAP_ACCESS_WRITE) &&
                              !(access_flags & (NPT_MAP_ACCESS_DISCARD | NPT_MAP_ACCESS_SKIP_READBACK));
   if ((access_flags & NPT_MAP_ACCESS_READ) || keep_contents)
      memcpy((uint8_t *)shmem_res->u.data + shmem_offset, mapped.pData,
             mapped_size);

   struct npt_resource *old_shm_res = NULL;
   mtx_lock(&ctx->sync_maps.mutex);
   struct npt_sync_map_entry *entry =
      npt_sync_map_find(ctx, resource_id, subresource);
   if (entry) {
      /* Double-map of the same subresource: D3D11 disallows it, so
       * this indicates guest state drift; replace the stale entry. */
      npt_log("map_resource: resource 0x%" PRIx64 " sub %u already "
              "mapped, replacing stale entry", resource_id, subresource);
      old_shm_res = entry->direct_shm_res;
      entry->direct_shm_res = NULL;
   } else {
      entry = npt_sync_map_add(ctx);
      if (!entry) {
         mtx_unlock(&ctx->sync_maps.mutex);
         npt_log("map_resource: sync map table OOM");
         return NPT_E_OUTOFMEMORY;
      }
   }
   *entry = (struct npt_sync_map_entry){
      .resource_id  = resource_id,
      .subresource  = subresource,
      .access_flags = access_flags,
      .mapped_data  = mapped.pData,
      .mapped_size  = mapped_size,
      .persistent   = !!(access_flags & NPT_MAP_ACCESS_PERSISTENT),
   };
   mtx_unlock(&ctx->sync_maps.mutex);
   if (old_shm_res)
      npt_context_unpin_resource(ctx, old_shm_res);

   if (unlikely(npt_trace_texupd_budget > 0) && context_id)
      npt_trace_tex(resource, "sync map sub %u access 0x%x rowpitch %u size %u slot_off %u", subresource,
                    access_flags, mapped.RowPitch, mapped_size, shmem_offset);
   *out_row_pitch = mapped.RowPitch;
   *out_depth_pitch = mapped.DepthPitch;
   *out_mapped_size = mapped_size;
   return hr;
}

HRESULT
npt_resource_unmap(struct npt_context *ctx,
                   struct npt_cs_decoder *dec,
                   uint64_t context_id, uint64_t resource_id,
                   uint32_t subresource,
                   struct npt_resource *shmem_res, uint32_t shmem_res_id,
                   uint32_t shmem_offset, uint64_t byte_size,
                   uint32_t access_flags,
                   uint64_t written_range_begin,
                   uint64_t written_range_end)
{
   npt_object_type res_type = 0;
   void *resource = npt_context_lookup_object_cached(
      ctx, dec, resource_id, NPT_OBJECT_TYPE_IUNKNOWN, &res_type);
   if (!resource) {
      npt_log("unmap_resource: NULL resource");
      return NPT_E_FAIL;
   }
   if (!npt_resource_family_matches_type(res_type, resource_id, context_id,
                                         "unmap_resource"))
      return NPT_E_INVALIDARG;

   if (!shmem_res) {
      npt_log("unmap_resource: invalid SHM resource %u", shmem_res_id);
      return NPT_E_FAIL;
   }

   /* Bounds check the slot window. */
   if ((uint64_t)shmem_offset + byte_size > shmem_res->size) {
      npt_log("unmap_resource: slot window [%u, %u+%" PRIu64 ") "
              "exceeds shmem size %zu",
              shmem_offset, shmem_offset, byte_size,
              shmem_res->size);
      return NPT_E_FAIL;
   }
   const uint8_t *slot_src =
      (const uint8_t *)shmem_res->u.data + shmem_offset;
   if (unlikely(npt_trace_texupd_budget > 0) && context_id)
      npt_trace_tex(resource, "unmap sub %u access 0x%x bytes %llu slot_off %u", subresource, access_flags,
                    (unsigned long long)byte_size, shmem_offset);

   if (access_flags) {
      /* Rename-ring path: no prior MAP_RESOURCE; replay the full
       * Map + memcpy + Unmap cycle here. */
      if (!context_id) {
         npt_log("unmap_resource: access_flags path requires context_id");
         return NPT_E_FAIL;
      }

      void *imm_ctx = npt_context_lookup_object_cached(
         ctx, dec, context_id, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT, NULL);
      if (!imm_ctx) {
         npt_log("unmap_resource: NULL immediate context");
         return NPT_E_FAIL;
      }

      D3D11_MAP d3d11_map_type =
         npt_access_flags_to_d3d11_map(access_flags);

      PFN_ID3D11DeviceContext_Map map_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Map);
      PFN_ID3D11DeviceContext_Unmap unmap_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Unmap);

      D3D11_MAPPED_SUBRESOURCE mapped;
      memset(&mapped, 0, sizeof(mapped));
      HRESULT hr = map_fn(imm_ctx, resource, subresource,
                          d3d11_map_type, 0, &mapped);
      if (NPT_FAILED(hr)) {
         npt_log("unmap_resource: rename-ring Map failed 0x%08x", hr);
         return NPT_E_FAIL;
      }

      if ((access_flags & NPT_MAP_ACCESS_WRITE) && mapped.pData) {
         uint64_t bound = byte_size;
         if ((uint64_t)shmem_offset + bound > shmem_res->size)
            bound = shmem_res->size - shmem_offset;
         if (access_flags & NPT_MAP_ACCESS_TEXTURE_PITCH) {
            const uint32_t guest_rp = (uint32_t)(written_range_begin & 0xffffffffu);
            const uint32_t guest_dp = (uint32_t)(written_range_begin >> 32);
            const uint32_t rows = (uint32_t)(written_range_end & 0xffffffffu);
            const uint32_t depth = (uint32_t)(written_range_end >> 32);
            const bool is_1d_or_2d =
               res_type == NPT_OBJECT_TYPE_ID3D11TEXTURE1D ||
               res_type == NPT_OBJECT_TYPE_ID3D11TEXTURE2D ||
               res_type == NPT_OBJECT_TYPE_ID3D11TEXTURE2D1;
            const uint64_t copied = npt_copy_texture_pitch_unmap(
               mapped.pData, mapped.RowPitch, mapped.DepthPitch,
               slot_src, bound, guest_rp, guest_dp, rows, depth, is_1d_or_2d);
            if (unlikely(npt_trace_unmap_enabled))
               npt_unmap_account(access_flags, copied);
         } else {
            /* Obelisk: a D3D11 rename replay may name the byte range the guest needs shipped (deferred dynamic
             * vertex/index buffers); only that range is copied, at the same offset. 0/0 means the whole slot. */
            uint64_t from = 0;
            if (written_range_end > written_range_begin && written_range_begin != NPT_MAP_RANGE_NULL) {
               from = written_range_begin < bound ? written_range_begin : bound;
               if (written_range_end < bound)
                  bound = written_range_end;
            }
            memcpy((uint8_t *)mapped.pData + from, slot_src + from, (size_t)(bound - from));
            if (unlikely(npt_trace_unmap_enabled))
               npt_unmap_account(access_flags, bound - from);
         }
      }

      unmap_fn(imm_ctx, resource, subresource);
      return NPT_S_OK;
   }

   /* Paired with a prior MAP_RESOURCE. */
   mtx_lock(&ctx->sync_maps.mutex);
   struct npt_sync_map_entry *entry =
      npt_sync_map_find(ctx, resource_id, subresource);
   if (!entry) {
      mtx_unlock(&ctx->sync_maps.mutex);
      npt_log("unmap_resource: resource 0x%" PRIx64 " sub %u not mapped",
              resource_id, subresource);
      return NPT_E_FAIL;
   }

   if (entry->persistent) {
      mtx_unlock(&ctx->sync_maps.mutex);
      npt_log("unmap_resource: resource 0x%" PRIx64 " is persistent, "
              "ignoring unmap", resource_id);
      return NPT_E_FAIL;
   }

   if (entry->direct_shm) {
      struct npt_resource *direct_res = entry->direct_shm_res;
      entry->direct_shm_res = NULL;
      npt_sync_map_remove(ctx, entry);
      mtx_unlock(&ctx->sync_maps.mutex);
      if (direct_res)
         npt_context_unpin_resource(ctx, direct_res);
      return NPT_S_OK;
   }

   const struct npt_sync_map_entry saved = *entry;
   mtx_unlock(&ctx->sync_maps.mutex);

   if (saved.access_flags & NPT_MAP_ACCESS_WRITE) {
      /* MIN(guest byte_size, recorded mapped_size) so we don't
       * overrun the D3D region with stale/padded SHM bytes.  0 means
       * "use the full mapped_size". */
      uint64_t bound = byte_size ? byte_size : saved.mapped_size;
      if (bound > saved.mapped_size)
         bound = saved.mapped_size;
      memcpy(saved.mapped_data, slot_src, (size_t)bound);
      if (unlikely(npt_trace_unmap_enabled))
         npt_unmap_account(0, bound);
   }

   if (!context_id) {
      D3D12_RANGE written_range;
      const D3D12_RANGE *wr = NULL;
      if (written_range_begin != NPT_MAP_RANGE_NULL) {
         written_range.Begin = (SIZE_T)written_range_begin;
         written_range.End = (SIZE_T)written_range_end;
         wr = &written_range;
      }
      PFN_ID3D12Resource_Unmap unmap12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Unmap,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Unmap);
      if (!unmap12) {
         npt_log("unmap_resource: no D3D12 Unmap");
         return NPT_E_FAIL;
      }
      unmap12(resource, subresource, wr);
   } else {
      void *imm_ctx = npt_context_lookup_object_cached(
         ctx, dec, context_id, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT, NULL);
      if (!imm_ctx) {
         npt_log("unmap_resource: NULL immediate context");
         return NPT_E_FAIL;
      }

      PFN_ID3D11DeviceContext_Unmap unmap_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Unmap);
      unmap_fn(imm_ctx, resource, subresource);
   }

   mtx_lock(&ctx->sync_maps.mutex);
   struct npt_sync_map_entry *cur =
      npt_sync_map_find(ctx, resource_id, subresource);
   if (cur)
      npt_sync_map_remove(ctx, cur);
   mtx_unlock(&ctx->sync_maps.mutex);
   return NPT_S_OK;
}

HRESULT
npt_resource_unmap_batch(struct npt_context *ctx,
                         struct npt_cs_decoder *dec,
                         uint64_t context_id, uint64_t resource_id,
                         uint32_t subresource, uint32_t access_flags,
                         const struct npt_unmap_batch_item *items,
                         uint32_t count)
{
   if (!count || !context_id || !access_flags)
      return NPT_E_INVALIDARG;

   npt_object_type res_type = 0;
   void *resource = npt_context_lookup_object_cached(
      ctx, dec, resource_id, NPT_OBJECT_TYPE_IUNKNOWN, &res_type);
   if (!resource)
      return NPT_E_FAIL;
   if (!npt_resource_family_matches_type(res_type, resource_id, context_id,
                                         "unmap_resource_batch"))
      return NPT_E_INVALIDARG;

   void *imm_ctx = npt_context_lookup_object_cached(
      ctx, dec, context_id, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT, NULL);
   if (!imm_ctx)
      return NPT_E_FAIL;

   D3D11_MAP d3d11_map_type = npt_access_flags_to_d3d11_map(access_flags);
   PFN_ID3D11DeviceContext_Map map_fn = NPT_COM_VTBL_FUNC(
      PFN_ID3D11DeviceContext_Map, npt_com_vtable(imm_ctx),
      NPT_VTBL_ID3D11DeviceContext_Map);
   PFN_ID3D11DeviceContext_Unmap unmap_fn = NPT_COM_VTBL_FUNC(
      PFN_ID3D11DeviceContext_Unmap, npt_com_vtable(imm_ctx),
      NPT_VTBL_ID3D11DeviceContext_Unmap);

   D3D11_MAPPED_SUBRESOURCE mapped;
   memset(&mapped, 0, sizeof(mapped));
   HRESULT hr = map_fn(imm_ctx, resource, subresource, d3d11_map_type, 0, &mapped);
   if (NPT_FAILED(hr))
      return NPT_E_FAIL;

   if ((access_flags & NPT_MAP_ACCESS_WRITE) && mapped.pData) {
      for (uint32_t i = 0; i < count; i++) {
         const struct npt_unmap_batch_item *it = &items[i];
         if (!it->shmem_res || (uint64_t)it->shmem_offset + it->byte_size > it->shmem_res->size)
            continue;
         const uint8_t *slot_src = (const uint8_t *)it->shmem_res->u.data + it->shmem_offset;
         uint64_t bound = it->byte_size;
         if ((uint64_t)it->shmem_offset + bound > it->shmem_res->size)
            bound = it->shmem_res->size - it->shmem_offset;
         uint64_t from = 0;
         if (it->written_range_end > it->written_range_begin &&
             it->written_range_begin != NPT_MAP_RANGE_NULL) {
            from = it->written_range_begin < bound ? it->written_range_begin : bound;
            if (it->written_range_end < bound)
               bound = it->written_range_end;
         }
         memcpy((uint8_t *)mapped.pData + from, slot_src + from, (size_t)(bound - from));
         if (unlikely(npt_trace_unmap_enabled))
            npt_unmap_account(access_flags, bound - from);
      }
   }

   unmap_fn(imm_ctx, resource, subresource);
   return NPT_S_OK;
}

HRESULT
npt_resource_inline_write(struct npt_context *ctx,
                          struct npt_cs_decoder *dec,
                          uint64_t context_id, uint64_t resource_id,
                          uint32_t subresource, uint32_t byte_size,
                          uint32_t access_flags, const void *data)
{
   if (!context_id || !resource_id || !data || !byte_size ||
       byte_size > NPT_INLINE_WRITE_MAX_BYTES)
      return NPT_E_INVALIDARG;

   npt_object_type res_type = 0;
   void *resource = npt_context_lookup_object_cached(
      ctx, dec, resource_id, NPT_OBJECT_TYPE_IUNKNOWN, &res_type);
   if (!resource)
      return NPT_E_FAIL;
   if (!npt_resource_family_matches_type(res_type, resource_id, context_id,
                                         "inline_write_resource"))
      return NPT_E_INVALIDARG;

   void *imm_ctx = npt_context_lookup_object_cached(
      ctx, dec, context_id, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT, NULL);
   if (!imm_ctx)
      return NPT_E_FAIL;

   D3D11_MAP d3d11_map_type = npt_access_flags_to_d3d11_map(
      access_flags ? access_flags : (NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD));

   PFN_ID3D11DeviceContext_Map map_fn = NPT_COM_VTBL_FUNC(
      PFN_ID3D11DeviceContext_Map, npt_com_vtable(imm_ctx),
      NPT_VTBL_ID3D11DeviceContext_Map);
   PFN_ID3D11DeviceContext_Unmap unmap_fn = NPT_COM_VTBL_FUNC(
      PFN_ID3D11DeviceContext_Unmap, npt_com_vtable(imm_ctx),
      NPT_VTBL_ID3D11DeviceContext_Unmap);

   D3D11_MAPPED_SUBRESOURCE mapped;
   memset(&mapped, 0, sizeof(mapped));
   HRESULT hr = map_fn(imm_ctx, resource, subresource, d3d11_map_type, 0, &mapped);
   if (NPT_FAILED(hr)) {
      npt_log("inline_write: Map failed 0x%08x", hr);
      return NPT_E_FAIL;
   }

   if (mapped.pData)
      memcpy(mapped.pData, data, byte_size);

   unmap_fn(imm_ctx, resource, subresource);
   return NPT_S_OK;
}

static uint64_t
npt_staging_now_ns(void)
{
#if defined(__APPLE__)
   return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC, &ts))
      return 0;
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static void *
npt_com_canonical_unk(void *obj)
{
   if (!obj)
      return NULL;
   void *unk = NULL;
   if (NPT_FAILED(npt_com_query_interface(obj, &NPT_IID_IUnknown, &unk)) || !unk)
      return obj;
   npt_com_release(unk);
   return unk;
}

static uint64_t
npt_staging_est_bytes(uint32_t width, uint32_t height, uint32_t mip_levels,
                      uint32_t array_size, DXGI_FORMAT fmt)
{
   uint32_t bpp = 4u;
   switch ((int)fmt) {
   case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT:
   case DXGI_FORMAT_R32G32B32A32_UINT:     case DXGI_FORMAT_R32G32B32A32_SINT:
      bpp = 16u; break;
   case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
   case DXGI_FORMAT_R16G16B16A16_UNORM:    case DXGI_FORMAT_R16G16B16A16_UINT:
   case DXGI_FORMAT_R16G16B16A16_SNORM:    case DXGI_FORMAT_R16G16B16A16_SINT:
   case DXGI_FORMAT_R32G32_TYPELESS:       case DXGI_FORMAT_R32G32_FLOAT:
   case DXGI_FORMAT_R32G32_UINT:           case DXGI_FORMAT_R32G32_SINT:
      bpp = 8u; break;
   case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM:
   case DXGI_FORMAT_R8_UINT:     case DXGI_FORMAT_R8_SNORM:
   case DXGI_FORMAT_R8_SINT:     case DXGI_FORMAT_A8_UNORM:
   case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
   case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
      bpp = 1u; break;
   case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM:
   case DXGI_FORMAT_R16_UINT:     case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT:
   case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT:
   case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM:
   case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
   case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
   case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
   case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
   case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
      bpp = 2u; break;
   default: break;
   }
   uint64_t base = (uint64_t)width * (uint64_t)height * bpp * (array_size ? array_size : 1u);
   return mip_levels > 1u ? base + (base >> 1) : base;
}

void
npt_staging_pool_init(struct npt_context *ctx)
{
   if (mtx_init(&ctx->staging_pool.mutex, mtx_plain) == thrd_success)
      ctx->staging_pool.inited = true;
}

void
npt_staging_pool_fini(struct npt_context *ctx)
{
   if (!ctx->staging_pool.inited)
      return;
   for (uint32_t i = 0; i < ctx->staging_pool.count; i++) {
      if (ctx->staging_pool.entries[i].tex)
         npt_com_release(ctx->staging_pool.entries[i].tex);
   }
   ctx->staging_pool.count = 0;
   ctx->staging_pool.total_bytes = 0;
   atomic_store_explicit(&ctx->staging_pool.count_atomic, 0u, memory_order_relaxed);
   mtx_destroy(&ctx->staging_pool.mutex);
   ctx->staging_pool.inited = false;
}

static inline void
npt_staging_pool_remove_at(struct npt_context *ctx, uint32_t idx)
{
   ctx->staging_pool.total_bytes -= ctx->staging_pool.entries[idx].est_bytes;
   const uint32_t tail = --ctx->staging_pool.count;
   if (idx < tail) {
      memmove(&ctx->staging_pool.entries[idx],
              &ctx->staging_pool.entries[idx + 1u],
              (size_t)(tail - idx) * sizeof(ctx->staging_pool.entries[0]));
   }
}

void *
npt_staging_pool_acquire(struct npt_context *ctx, void *device,
                         uint32_t width, uint32_t height,
                         uint32_t mip_levels, uint32_t array_size,
                         DXGI_FORMAT format, uint32_t cpu_access_flags)
{
   if (npt_disable_staging_pool || !ctx || !ctx->staging_pool.inited || !device)
      return NULL;
   if (atomic_load_explicit(&ctx->staging_pool.count_atomic, memory_order_relaxed) == 0u)
      return NULL;

   void *dev_unk = npt_com_canonical_unk(device);
   const uint32_t mips = mip_levels ? mip_levels : 1u;
   const uint32_t arr = array_size ? array_size : 1u;
   void *found = NULL;

   mtx_lock(&ctx->staging_pool.mutex);
   /* Pop oldest matching entry (FIFO) so in-flight GPU work referencing
    * recently recycled textures drains before reuse. */
   for (uint32_t i = 0; i < ctx->staging_pool.count; i++) {
      if (ctx->staging_pool.entries[i].device_unk == dev_unk &&
          ctx->staging_pool.entries[i].width == width &&
          ctx->staging_pool.entries[i].height == height &&
          ctx->staging_pool.entries[i].mip_levels == mips &&
          ctx->staging_pool.entries[i].array_size == arr &&
          ctx->staging_pool.entries[i].format == (uint32_t)format &&
          ctx->staging_pool.entries[i].cpu_access_flags == cpu_access_flags) {
         found = ctx->staging_pool.entries[i].tex;
         npt_staging_pool_remove_at(ctx, i);
         atomic_store_explicit(&ctx->staging_pool.count_atomic,
                               ctx->staging_pool.count, memory_order_relaxed);
         break;
      }
   }
   mtx_unlock(&ctx->staging_pool.mutex);
   return found;
}

bool
npt_staging_pool_try_recycle(struct npt_context *ctx, uint64_t guest_id,
                             void *tex, npt_object_type actual_type)
{
   if (npt_disable_staging_pool || !ctx || !ctx->staging_pool.inited || !tex)
      return false;

   bool mapped = false;
   mtx_lock(&ctx->sync_maps.mutex);
   for (uint32_t i = 0; i < ctx->sync_maps.count; i++) {
      if (ctx->sync_maps.entries[i].resource_id == guest_id) {
         mapped = true;
         break;
      }
   }
   mtx_unlock(&ctx->sync_maps.mutex);
   if (mapped)
      return false;

   D3D11_TEXTURE2D_DESC desc;
   memset(&desc, 0, sizeof(desc));
   if (actual_type == NPT_OBJECT_TYPE_ID3D11TEXTURE2D) {
      PFN_ID3D11Texture2D_GetDesc get_desc = NPT_COM_VTBL_FUNC(
         PFN_ID3D11Texture2D_GetDesc, npt_com_vtable(tex),
         NPT_VTBL_ID3D11Texture2D_GetDesc);
      if (!get_desc)
         return false;
      get_desc(tex, &desc);
   } else if (actual_type == NPT_OBJECT_TYPE_ID3D11TEXTURE2D1) {
      D3D11_TEXTURE2D_DESC1 desc1;
      memset(&desc1, 0, sizeof(desc1));
      PFN_ID3D11Texture2D1_GetDesc1 get_desc1 = NPT_COM_VTBL_FUNC(
         PFN_ID3D11Texture2D1_GetDesc1, npt_com_vtable(tex),
         NPT_VTBL_ID3D11Texture2D1_GetDesc1);
      if (!get_desc1)
         return false;
      get_desc1(tex, &desc1);
      if (desc1.TextureLayout != 0)
         return false;
      desc.Width = desc1.Width;
      desc.Height = desc1.Height;
      desc.MipLevels = desc1.MipLevels;
      desc.ArraySize = desc1.ArraySize;
      desc.Format = desc1.Format;
      desc.SampleDesc = desc1.SampleDesc;
      desc.Usage = desc1.Usage;
      desc.BindFlags = desc1.BindFlags;
      desc.CPUAccessFlags = desc1.CPUAccessFlags;
      desc.MiscFlags = desc1.MiscFlags;
   } else {
      return false;
   }

   /* Pool only CPU_ACCESS_WRITE-only staging textures; CPU_ACCESS_READ
    * readbacks often stay referenced by in-flight GPU DMA or transient pools. */
   if (desc.Usage != D3D11_USAGE_STAGING || desc.BindFlags != 0 ||
       desc.MiscFlags != 0 || desc.SampleDesc.Count > 1u ||
       desc.SampleDesc.Quality != 0 || !desc.Width || !desc.Height ||
       !desc.MipLevels || !desc.ArraySize ||
       (desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ) != 0 ||
       (desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) == 0)
      return false;

   const uint64_t est = npt_staging_est_bytes(
      desc.Width, desc.Height, desc.MipLevels, desc.ArraySize, desc.Format);
   if (!est || est > (NPT_STAGING_POOL_MAX_BYTES / 2u))
      return false;

   /* Only pool when the caller holds the sole host COM reference. */
   uint32_t refs = npt_com_add_ref(tex);
   npt_com_release(tex);
   if (refs != 2u)
      return false;

   ID3D11Device *dev11 = NULL;
   PFN_ID3D11DeviceChild_GetDevice get_dev = NPT_COM_VTBL_FUNC(
      PFN_ID3D11DeviceChild_GetDevice, npt_com_vtable(tex),
      NPT_VTBL_ID3D11DeviceChild_GetDevice);
   if (!get_dev)
      return false;
   get_dev(tex, &dev11);
   if (!dev11)
      return false;
   void *dev_unk = npt_com_canonical_unk(dev11);
   npt_com_release(dev11);

   void *pool_tex = tex;
   if (actual_type == NPT_OBJECT_TYPE_ID3D11TEXTURE2D1) {
      void *tex2d = NULL;
      if (NPT_FAILED(npt_com_query_interface(tex, &NPT_IID_ID3D11Texture2D, &tex2d)) || !tex2d)
         return false;
      npt_com_release(tex);
      pool_tex = tex2d;
   }

   void *evict[NPT_STAGING_POOL_MAX_ENTRIES];
   uint32_t evict_count = 0;
   const uint64_t now = npt_staging_now_ns();

   mtx_lock(&ctx->staging_pool.mutex);
   while (ctx->staging_pool.count >= NPT_STAGING_POOL_MAX_ENTRIES ||
          (ctx->staging_pool.count > 0 &&
           ctx->staging_pool.total_bytes + est > NPT_STAGING_POOL_MAX_BYTES)) {
      uint32_t oldest = 0;
      for (uint32_t i = 1; i < ctx->staging_pool.count; i++) {
         if (ctx->staging_pool.entries[i].last_used_ns <
             ctx->staging_pool.entries[oldest].last_used_ns)
            oldest = i;
      }
      evict[evict_count++] = ctx->staging_pool.entries[oldest].tex;
      npt_staging_pool_remove_at(ctx, oldest);
   }
   uint32_t idx = ctx->staging_pool.count++;
   ctx->staging_pool.entries[idx].device_unk = dev_unk;
   ctx->staging_pool.entries[idx].tex = pool_tex;
   ctx->staging_pool.entries[idx].width = desc.Width;
   ctx->staging_pool.entries[idx].height = desc.Height;
   ctx->staging_pool.entries[idx].mip_levels = desc.MipLevels;
   ctx->staging_pool.entries[idx].array_size = desc.ArraySize;
   ctx->staging_pool.entries[idx].format = (uint32_t)desc.Format;
   ctx->staging_pool.entries[idx].cpu_access_flags = desc.CPUAccessFlags;
   ctx->staging_pool.entries[idx].est_bytes = est;
   ctx->staging_pool.entries[idx].last_used_ns = now;
   ctx->staging_pool.total_bytes += est;
   atomic_store_explicit(&ctx->staging_pool.count_atomic,
                         ctx->staging_pool.count, memory_order_relaxed);
   mtx_unlock(&ctx->staging_pool.mutex);

   for (uint32_t i = 0; i < evict_count; i++)
      npt_com_release(evict[i]);
   return true;
}

void
npt_staging_pool_flush_device(struct npt_context *ctx, void *device)
{
   if (!ctx || !ctx->staging_pool.inited || !device)
      return;
   if (atomic_load_explicit(&ctx->staging_pool.count_atomic, memory_order_relaxed) == 0u)
      return;
   void *dev_unk = npt_com_canonical_unk(device);
   void *evict[NPT_STAGING_POOL_MAX_ENTRIES];
   uint32_t evict_count = 0;

   mtx_lock(&ctx->staging_pool.mutex);
   for (uint32_t i = 0; i < ctx->staging_pool.count;) {
      if (ctx->staging_pool.entries[i].device_unk == dev_unk) {
         evict[evict_count++] = ctx->staging_pool.entries[i].tex;
         npt_staging_pool_remove_at(ctx, i);
      } else {
         i++;
      }
   }
   atomic_store_explicit(&ctx->staging_pool.count_atomic,
                         ctx->staging_pool.count, memory_order_relaxed);
   mtx_unlock(&ctx->staging_pool.mutex);

   for (uint32_t i = 0; i < evict_count; i++)
      npt_com_release(evict[i]);
}

void
npt_staging_pool_gc(struct npt_context *ctx, uint64_t now_ns)
{
   if (!ctx || !ctx->staging_pool.inited)
      return;
   if (atomic_load_explicit(&ctx->staging_pool.count_atomic, memory_order_relaxed) == 0u)
      return;
   void *evict[NPT_STAGING_POOL_MAX_ENTRIES];
   uint32_t evict_count = 0;

   mtx_lock(&ctx->staging_pool.mutex);
   for (uint32_t i = 0; i < ctx->staging_pool.count;) {
      if (now_ns >= ctx->staging_pool.entries[i].last_used_ns &&
          now_ns - ctx->staging_pool.entries[i].last_used_ns >= NPT_STAGING_POOL_IDLE_NS) {
         evict[evict_count++] = ctx->staging_pool.entries[i].tex;
         npt_staging_pool_remove_at(ctx, i);
      } else {
         i++;
      }
   }
   atomic_store_explicit(&ctx->staging_pool.count_atomic,
                         ctx->staging_pool.count, memory_order_relaxed);
   mtx_unlock(&ctx->staging_pool.mutex);

   for (uint32_t i = 0; i < evict_count; i++)
      npt_com_release(evict[i]);
}
