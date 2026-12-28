/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * ID3D11Buffer overrides: GetDesc answers from the create-time desc in
 * the aux (falling back to the wire for wrappers minted outside
 * CreateBuffer); Map/Unmap go through the immediate-context override.
 * Also registers aux_size / aux_init for the runtime.
 */

#include "npt_com.h"
#include "npt_device.h"
#include "npt_dispatch.h"
#include "npt_overrides.h"
#include "npt_renderer.h"
#include "npt_resource.h"
#include "npt_ring.h"
#include "npt_transport_defs.h"

#include "neptune-protocol/npt_protocol_client_id3d11buffer.h"
#include "neptune-protocol/npt_protocol_defs.h"

static const GUID *const buffer_tiers[] = { &NPT_IID_ID3D11Buffer, NULL };

/* Opt-in zero-copy direct-SHM import for GPU-fenced dynamic ring buffers
 * (e.g. d3d9 ConstantRing). Caller passes a struct { ID3D11DeviceContext *ctx;
 * uint32_t *out_ok; } and guarantees GPU event fencing before reusing the buffer. */
static const GUID NPT_GUID_DIRECT_SHM_RING = {
   0x8a5c3b1e, 0x4d2f, 0x4e91, { 0xb7, 0xa0, 0x3c, 0x9f, 0x1d, 0x2e, 0x5b, 0x84 }
};

struct npt_direct_shm_ring_req {
   ID3D11DeviceContext *ctx;
   uint32_t *out_ok;
};

static void NPT_STDMETHODCALLTYPE
buf_GetDesc_override(void *self, D3D11_BUFFER_DESC *pDesc)
{
   if (!pDesc) return;
   struct npt_d3d11_buffer *b = npt_d3d11_buffer_cast(self);
   if (b && npt_d3d11_buffer_fill_desc(b, pDesc))
      return;
   npt_id3d11buffer_default_GetDesc(self, pDesc);
}

static HRESULT NPT_STDMETHODCALLTYPE
buf_SetPrivateData_override(void *self, const GUID *guid, UINT DataSize, const void *pData)
{
   if (guid && memcmp(guid, &NPT_GUID_DIRECT_SHM_RING, sizeof(GUID)) == 0 &&
       DataSize == sizeof(struct npt_direct_shm_ring_req) && pData) {
      const struct npt_direct_shm_ring_req *req = pData;
      if (req->out_ok)
         *req->out_ok = 0;
      struct npt_d3d11_buffer *b = npt_d3d11_buffer_cast(self);
      struct npt_d3d11_buffer_aux *aux = b ? npt_d3d11_buffer_get_aux(b) : NULL;
      if (!aux || !req->ctx || !req->out_ok || !aux->has_desc ||
          npt_com_self_device(req->ctx) != npt_com_self_device(self) ||
          aux->desc.BindFlags != D3D11_BIND_CONSTANT_BUFFER ||
          aux->byte_width > UINT32_MAX - 16383u ||
          aux->desc.Usage != D3D11_USAGE_DYNAMIC ||
          !(aux->desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) ||
          !aux->byte_width)
         return NPT_S_OK;
      if (aux->direct_shm_ptr) {
         if (req->out_ok)
            *req->out_ok = 1;
         return NPT_S_OK;
      }
      struct npt_device *dev = npt_com_self_device(self);
      struct npt_ring *ring = npt_com_self_ring(req->ctx);
      if (!dev || !dev->renderer || !ring)
         return NPT_S_OK;
      const size_t aligned_sz = ((size_t)aux->byte_width + 16383u) & ~(size_t)16383u;
      struct npt_renderer_shmem *shm = npt_renderer_shmem_create(dev->renderer, aligned_sz);
      if (!shm || !shm->mmap_ptr) {
         if (shm)
            npt_renderer_shmem_unref(dev->renderer, shm);
         return NPT_S_OK;
      }
      npt_ring_force_roundtrip(ring);
      const uint64_t ctx_id = ((struct npt_com_base *)req->ctx)->base.id;
      const uint64_t buf_id = ((struct npt_com_base *)self)->base.id;
      uint32_t rp = 0, dp = 0;
      HRESULT hr = npt_dispatch_resource_map(
         ring, ctx_id, buf_id, 0,
         NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD | NPT_MAP_ACCESS_DIRECT_SHM, 0,
         shm->res_id, aux->byte_width, 0, 0, 0, &rp, &dp);
      /* Balance a legacy host's ordinary discard map too. Never use
       * the SHM as GPU storage unless the host confirmed the import. */
      if (NPT_SUCCEEDED(hr) &&
          npt_dispatch_resource_unmap(ring, ctx_id, buf_id, 0, shm->res_id, 0, 0, 0) &&
          hr == NPT_S_DIRECT_SHM) {
         aux->direct_shm = shm;
         aux->direct_shm_ptr = shm->mmap_ptr;
         aux->defer = 0;
         if (req->out_ok)
            *req->out_ok = 1;
      } else {
         npt_renderer_shmem_unref(dev->renderer, shm);
      }
      return NPT_S_OK;
   }
   return npt_id3d11devicechild_default_SetPrivateData(self, guid, DataSize, pData);
}

void
npt_overrides_d3d11_buffer_init(void)
{
   NPT_REGISTER_OVERRIDE(id3d11buffer, GetDesc, buf_GetDesc_override);
   NPT_REGISTER_OVERRIDE(id3d11buffer, SetPrivateData, buf_SetPrivateData_override);
   npt_com_register_family(buffer_tiers,
                           sizeof(struct npt_d3d11_buffer_aux),
                           npt_d3d11_buffer_aux_init);
}
