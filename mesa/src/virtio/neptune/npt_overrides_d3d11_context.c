#include <stdlib.h>
/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * ID3D11DeviceContext{,1..4}: Map/Unmap shadow staging,
 * UpdateSubresource (registry-skipped because pSrcData is unsized),
 * and Begin/End/GetData with shared-memory query feedback.
 */

#include "npt_com.h"
#include "npt_overrides_d3d11_feedback.h"
#include "npt_device.h"
#include "npt_dispatch.h"
#include "npt_env.h"
#include "npt_overrides.h"
#include "npt_profile.h"
#include "npt_resource.h"
#include "npt_ring.h"
#include "npt_transport_defs.h"
#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
#include <cpuid.h>
#endif

#include "neptune-protocol/npt_protocol_client_id3d11device.h"
#include "neptune-protocol/npt_protocol_client_id3d11devicecontext.h"
#include "neptune-protocol/npt_protocol_client_id3d11inputlayout.h"
#include "neptune-protocol/npt_protocol_client_id3duserdefinedannotation.h"
#include "neptune-protocol/npt_protocol_defs.h"

#define NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT4(m, f) \
   NPT_REGISTER_OVERRIDE(id3d11devicecontext4, m, f)
#define NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT3(m, f) \
   NPT_REGISTER_OVERRIDE(id3d11devicecontext3, m, f); \
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT4(m, f)
#define NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT2(m, f) \
   NPT_REGISTER_OVERRIDE(id3d11devicecontext2, m, f); \
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT3(m, f)
#define NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(m, f) \
   NPT_REGISTER_OVERRIDE(id3d11devicecontext1, m, f); \
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT2(m, f)
#define NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(m, f) \
   NPT_REGISTER_OVERRIDE(id3d11devicecontext, m, f); \
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(m, f)

static const GUID *const context_tiers[] = {
   &NPT_IID_ID3D11DeviceContext,  &NPT_IID_ID3D11DeviceContext1,
   &NPT_IID_ID3D11DeviceContext2, &NPT_IID_ID3D11DeviceContext3,
   &NPT_IID_ID3D11DeviceContext4, NULL,
};

/* Obelisk test trace (NPT_TRACE_STAGING=<max lines>): every context call that touches a STAGING or mapped texture,
 * to follow the Scaleform glyph cache (staging R8 textures). Off by default. */
static inline bool
npt_trace_staging_enabled(void)
{
   return unlikely(atomic_load_explicit(&npt_env.trace_staging_budget,
                                        memory_order_relaxed) > 0);
}

static int
npt_trace_staging_take(void)
{
   int cur = atomic_load_explicit(&npt_env.trace_staging_budget,
                                  memory_order_relaxed);
   while (cur > 0) {
      if (atomic_compare_exchange_weak_explicit(
             &npt_env.trace_staging_budget, &cur, cur - 1,
             memory_order_relaxed, memory_order_relaxed))
         return 1;
   }
   return 0;
}

static bool
npt_trace_staging_interesting(void *res)
{
   struct npt_d3d11_texture *t = npt_d3d11_texture_cast(res);
   return t && (npt_d3d11_texture_get_usage(t) == D3D11_USAGE_STAGING || npt_d3d11_texture_get_is_mapped(t));
}

static const char *
npt_trace_res(void *res, char *buf, size_t len)
{
   struct npt_d3d11_texture *t = npt_d3d11_texture_cast(res);
   if (t)
      snprintf(buf, len, "tex %p(u%u m%d)", res, npt_d3d11_texture_get_usage(t), npt_d3d11_texture_get_is_mapped(t));
   else if (npt_d3d11_buffer_cast(res))
      snprintf(buf, len, "buf %p", res);
   else
      snprintf(buf, len, "res %p", res);
   return buf;
}

static uint32_t
npt_d3d11_map_to_access_flags(D3D11_MAP map_type)
{
   switch (map_type) {
   case D3D11_MAP_READ:
      return NPT_MAP_ACCESS_READ;
   case D3D11_MAP_WRITE:
      return NPT_MAP_ACCESS_WRITE;
   case D3D11_MAP_READ_WRITE:
      return NPT_MAP_ACCESS_READ | NPT_MAP_ACCESS_WRITE;
   case D3D11_MAP_WRITE_DISCARD:
      return NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD;
   case D3D11_MAP_WRITE_NO_OVERWRITE:
      return NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_NO_OVERWRITE;
   default:
      return NPT_MAP_ACCESS_WRITE;
   }
}


/*
 * Obelisk: render targets and viewports answered from what the game set.
 *
 * OMGetRenderTargets and RSGetViewports were wire round trips, each waiting for the host to drain the ring; Rocket
 * League (UE3) saves and restores its render targets this way several times a frame, then asks each returned view for
 * its resource and that resource for its description, more round trips each.  Each context wrapper records what it
 * set.  Several wrappers can name one host context (D3D11CreateDevice's and GetImmediateContext1's, say), so a record
 * answers only while its wrapper is the last one that changed that state on any context; otherwise the host answers,
 * as before.  The views returned are the ones the game bound, as on Windows, and a record holds them privately as a
 * D3D11 context holds what is bound to it.
 */
#define NPT_CTX_RTV_SLOTS 8
#define NPT_CTX_VIEWPORTS 16
#define NPT_DEFER_VB_SLOTS 32

#define NPT_SHADOW_STAGE_VS 0u
#define NPT_SHADOW_STAGE_PS 1u
#define NPT_SHADOW_STAGE_GS 2u
#define NPT_SHADOW_STAGE_HS 3u
#define NPT_SHADOW_STAGE_DS 4u
#define NPT_SHADOW_STAGE_CS 5u
#define NPT_SHADOW_NUM_STAGES 6u
#define NPT_SHADOW_CB_SLOTS 14u
#define NPT_SHADOW_SRV_SLOTS 128u
#define NPT_SHADOW_SAMPLER_SLOTS 16u
#define NPT_SHADOW_SCISSORS 16u
#define NPT_SHADOW_INVALID_ID (~0ull)

struct npt_d3d11_state_shadow {
   bool initialized;
   uint64_t shader_id[NPT_SHADOW_NUM_STAGES];
   uint64_t cb_id[NPT_SHADOW_NUM_STAGES][NPT_SHADOW_CB_SLOTS];
   UINT cb_first[NPT_SHADOW_NUM_STAGES][NPT_SHADOW_CB_SLOTS];
   UINT cb_num_tag[NPT_SHADOW_NUM_STAGES][NPT_SHADOW_CB_SLOTS]; /* 0 = non-1 full; |0x80000000 = CB1 num */
   uint64_t srv_id[NPT_SHADOW_NUM_STAGES][NPT_SHADOW_SRV_SLOTS];
   uint64_t sampler_id[NPT_SHADOW_NUM_STAGES][NPT_SHADOW_SAMPLER_SLOTS];
   uint64_t ia_il_id;
   uint64_t ia_ib_id;
   DXGI_FORMAT ia_ib_fmt;
   UINT ia_ib_off;
   D3D11_PRIMITIVE_TOPOLOGY ia_topo;
   bool ia_topo_valid;
   uint64_t ia_vb_id[NPT_DEFER_VB_SLOTS];
   UINT ia_vb_stride[NPT_DEFER_VB_SLOTS];
   UINT ia_vb_off[NPT_DEFER_VB_SLOTS];
   uint64_t rs_state_id;
   bool rs_vp_valid;
   UINT rs_vp_count;
   D3D11_VIEWPORT rs_vp[NPT_CTX_VIEWPORTS];
   bool rs_sc_valid;
   UINT rs_sc_count;
   D3D11_RECT rs_sc[NPT_SHADOW_SCISSORS];
   uint64_t om_blend_id;
   float om_blend_factor[4];
   UINT om_sample_mask;
   bool om_blend_valid;
   uint64_t om_dss_id;
   UINT om_stencil_ref;
   bool om_dss_valid;
   bool om_rtv_valid;
   uint64_t om_rtv_id[NPT_CTX_RTV_SLOTS];
   uint64_t om_dsv_id;
};

struct npt_d3d11_context_aux {
   bool om_known;
   void *rtv[NPT_CTX_RTV_SLOTS];
   void *dsv;
   bool rs_known;
   UINT viewport_count;
   D3D11_VIEWPORT viewports[NPT_CTX_VIEWPORTS];
   struct npt_device *dev;
   uint64_t d3d11_dev_id;
   struct list_head ctx_list_head;
   _Atomic int8_t immediate_state; /* -1 unknown, 0 deferred, 1 immediate */
   _Atomic uint64_t flush_seq;
   _Atomic uint64_t last_flush_ns;
   atomic_flag ia_lock;
   bool ia_bindings_unknown;
   bool il_known;
   bool has_instanced_elements;
   uint32_t instanced_slots;
   uint32_t per_vertex_slots;
   uint32_t vb_bound;
   struct npt_d3d11_buffer *vb[NPT_DEFER_VB_SLOTS];
   UINT vb_stride[NPT_DEFER_VB_SLOTS], vb_offset[NPT_DEFER_VB_SLOTS];
   struct npt_d3d11_buffer *ib;
   DXGI_FORMAT ib_format;
   UINT ib_offset;
   uint16_t cb_bound[NPT_SHADOW_NUM_STAGES];
   struct npt_d3d11_buffer *cb[NPT_SHADOW_NUM_STAGES][NPT_SHADOW_CB_SLOTS];
   uint32_t cb_lo[NPT_SHADOW_NUM_STAGES][NPT_SHADOW_CB_SLOTS];
   uint32_t cb_hi[NPT_SHADOW_NUM_STAGES][NPT_SHADOW_CB_SLOTS]; /* 0 => full width */
   struct npt_d3d11_state_shadow shadow;
};

static atomic_flag npt_ctx_state_lock = ATOMIC_FLAG_INIT;
static struct npt_d3d11_context_aux *npt_om_writer, *npt_rs_writer;
static struct npt_defer_ia_tracker npt_defer_ia_tracker;
static struct list_head npt_ctx_aux_list = { &npt_ctx_aux_list, &npt_ctx_aux_list };
static struct list_head npt_defer_pend_list = { &npt_defer_pend_list, &npt_defer_pend_list };
static _Atomic uint32_t npt_defer_pend_count;
static struct list_head npt_inline_pend_list = { &npt_inline_pend_list, &npt_inline_pend_list };
static _Atomic uint32_t npt_inline_pend_count;
static _Atomic uint32_t npt_imm_ctx_count;
static struct npt_d3d11_context_aux *_Atomic npt_shadow_owner;
static _Atomic uint64_t npt_defer_sync_epoch = 1;

static inline void
npt_ia_lock(struct npt_d3d11_context_aux *c)
{
   while (atomic_flag_test_and_set_explicit(&c->ia_lock, memory_order_acquire))
      ;
}

static inline void
npt_ia_unlock(struct npt_d3d11_context_aux *c)
{
   atomic_flag_clear_explicit(&c->ia_lock, memory_order_release);
}

static inline void
npt_shadow_invalidate_all(struct npt_d3d11_context_aux *c)
{
   memset(&c->shadow, 0xff, sizeof(c->shadow));
   c->shadow.initialized = true;
   c->shadow.ia_topo_valid = false;
   c->shadow.rs_vp_valid = false;
   c->shadow.rs_vp_count = 0;
   c->shadow.rs_sc_valid = false;
   c->shadow.rs_sc_count = 0;
   c->shadow.om_blend_valid = false;
   c->shadow.om_dss_valid = false;
   c->shadow.om_rtv_valid = false;
}

static inline void
npt_shadow_invalidate_srvs(struct npt_d3d11_context_aux *c)
{
   memset(c->shadow.srv_id, 0xff, sizeof(c->shadow.srv_id));
}

static inline void
npt_shadow_invalidate_ia_buffers(struct npt_d3d11_context_aux *c)
{
   memset(c->shadow.ia_vb_id, 0xff, sizeof(c->shadow.ia_vb_id));
   c->shadow.ia_ib_id = NPT_SHADOW_INVALID_ID;
}

static struct npt_d3d11_context_aux *npt_defer_ctx_get(void *self);
static bool npt_defer_ctx_is_immediate(void *self, struct npt_d3d11_context_aux *c);
static inline struct npt_d3d11_context_aux *npt_shadow_ensure_owner(void *self);
static void npt_inline_flush_all_pending(void *self);

static void
npt_ctx_state_take(void)
{
   while (atomic_flag_test_and_set_explicit(&npt_ctx_state_lock, memory_order_acquire))
      ;
}

static void
npt_ctx_state_give(void)
{
   atomic_flag_clear_explicit(&npt_ctx_state_lock, memory_order_release);
}

static void
npt_ctx_unhold_views(void *const *views, unsigned count)
{
   for (unsigned i = 0; i < count; i++)
      if (views[i])
         npt_com_unhold(views[i]);
}

static void
npt_ctx_aux_destroy(void *aux_raw)
{
   struct npt_d3d11_context_aux *aux = aux_raw;
   if (aux && atomic_load_explicit(&aux->immediate_state, memory_order_relaxed) == 1)
      atomic_fetch_sub_explicit(&npt_imm_ctx_count, 1u, memory_order_release);
   if (aux) {
      struct npt_d3d11_context_aux *expected = aux;
      atomic_compare_exchange_strong_explicit(
         &npt_shadow_owner, &expected, NULL,
         memory_order_release, memory_order_relaxed);
   }
   npt_ctx_state_take();
   if (npt_om_writer == aux)
      npt_om_writer = NULL;
   if (npt_rs_writer == aux)
      npt_rs_writer = NULL;
   if (aux) {
      npt_defer_ia_on_ctx_destroy(&npt_defer_ia_tracker, aux->dev,
                                  aux->d3d11_dev_id, aux);
      list_delinit(&aux->ctx_list_head);
   }
   npt_ctx_state_give();
   if (aux) {
      npt_ctx_unhold_views(aux->rtv, NPT_CTX_RTV_SLOTS);
      npt_ctx_unhold_views(&aux->dsv, 1);
   }
   free(aux);
}

static void
npt_ctx_aux_init(struct npt_com_base *com, struct npt_device *dev, uint64_t host_id)
{
   (void)host_id;
   struct npt_d3d11_context_aux *aux = com->aux;
   com->aux_destroy = npt_ctx_aux_destroy;
   if (aux) {
      aux->dev = dev;
      aux->d3d11_dev_id = npt_d3d11_device_get_id(com->base.parent);
      atomic_init(&aux->immediate_state, -1);
      atomic_init(&aux->flush_seq, 0);
      atomic_init(&aux->last_flush_ns, 0);
      atomic_flag_clear_explicit(&aux->ia_lock, memory_order_relaxed);
      aux->has_instanced_elements = true;
      aux->instanced_slots = ~0u;
      aux->per_vertex_slots = ~0u;
      npt_shadow_invalidate_all(aux);
      npt_ctx_state_take();
      list_addtail(&aux->ctx_list_head, &npt_ctx_aux_list);
      npt_ctx_state_give();
   }
}

void
npt_defer_on_d3d11_device_destroyed(struct npt_device *dev,
                                     uint64_t d3d11_dev_id)
{
   npt_ctx_state_take();
   npt_defer_ia_on_device_destroy(&npt_defer_ia_tracker, dev, d3d11_dev_id);
   npt_ctx_state_give();
}

/* known = false: this context changed its render targets in a way not mirrored here. */
static void
npt_ctx_record_om(void *self, bool known, UINT count, ID3D11RenderTargetView **rtvs, ID3D11DepthStencilView *dsv)
{
   struct npt_d3d11_context_aux *aux = ((struct npt_com_base *)self)->aux;
   known = known && count <= NPT_CTX_RTV_SLOTS;
   /* Only a known record names views.  The new ones are held before the old ones are let go, so a view in both
    * survives. */
   void *rtv[NPT_CTX_RTV_SLOTS] = {0}, *depth = NULL;
   if (aux && known) {
      for (unsigned i = 0; rtvs && i < count; i++)
         if ((rtv[i] = rtvs[i]))
            npt_com_hold(rtv[i]);
      if ((depth = dsv))
         npt_com_hold(depth);
   }
   npt_ctx_state_take();
   if (aux) {
      aux->om_known = known;
      for (unsigned i = 0; i < NPT_CTX_RTV_SLOTS; i++) {
         void *old = aux->rtv[i];
         aux->rtv[i] = rtv[i];
         rtv[i] = old;
      }
      void *old = aux->dsv;
      aux->dsv = depth;
      depth = old;
   }
   npt_om_writer = aux;
   npt_ctx_state_give();
   npt_ctx_unhold_views(rtv, NPT_CTX_RTV_SLOTS);
   npt_ctx_unhold_views(&depth, 1);
}

static void
npt_ctx_record_rs(void *self, bool known, UINT count, const D3D11_VIEWPORT *viewports)
{
   struct npt_d3d11_context_aux *aux = ((struct npt_com_base *)self)->aux;
   npt_ctx_state_take();
   if (aux) {
      /* The host ignores more than 16 viewports, leaving the old ones. */
      if (count > NPT_CTX_VIEWPORTS || (count && !viewports)) {
         if (npt_rs_writer != aux)
            aux->rs_known = false;
      } else {
         aux->rs_known = known;
         aux->viewport_count = count;
         if (count)
            memcpy(aux->viewports, viewports, count * sizeof(*viewports));
      }
   }
   npt_rs_writer = aux;
   npt_ctx_state_give();
}

/* ClearState, and the command list calls that reset a context to it. */
static void
npt_ctx_record_cleared(void *self)
{
   npt_ctx_record_om(self, true, 0, NULL, NULL);
   npt_ctx_record_rs(self, true, 0, NULL);
}

static void NPT_STDMETHODCALLTYPE
ctx_OMSetRenderTargets_override(void *self, UINT NumViews, ID3D11RenderTargetView **ppRenderTargetViews,
                                ID3D11DepthStencilView *pDepthStencilView)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc && NumViews <= NPT_CTX_RTV_SLOTS && (NumViews == 0 || ppRenderTargetViews)) {
      const uint64_t dsv_id = pDepthStencilView ? npt_com_self_id(pDepthStencilView) : 0ull;
      bool match = sc->shadow.om_rtv_valid && sc->shadow.om_dsv_id == dsv_id;
      uint64_t new_rtv[NPT_CTX_RTV_SLOTS] = { 0 };
      for (UINT i = 0; i < NPT_CTX_RTV_SLOTS; i++) {
         new_rtv[i] = (i < NumViews && ppRenderTargetViews[i])
            ? npt_com_self_id(ppRenderTargetViews[i]) : 0ull;
         if (match && sc->shadow.om_rtv_id[i] != new_rtv[i])
            match = false;
      }
      if (match)
         return;
      npt_shadow_invalidate_srvs(sc);
      sc->shadow.om_rtv_valid = true;
      sc->shadow.om_dsv_id = dsv_id;
      memcpy(sc->shadow.om_rtv_id, new_rtv, sizeof(new_rtv));
   } else if (sc) {
      npt_shadow_invalidate_srvs(sc);
      sc->shadow.om_rtv_valid = false;
   }
   npt_ctx_record_om(self, true, NumViews, ppRenderTargetViews, pDepthStencilView);
   npt_id3d11devicecontext_default_OMSetRenderTargets(self, NumViews, ppRenderTargetViews, pDepthStencilView);
}

static void NPT_STDMETHODCALLTYPE
ctx_OMSetRenderTargetsAndUnorderedAccessViews_override(void *self, UINT NumRTVs,
                                                       ID3D11RenderTargetView **ppRenderTargetViews,
                                                       ID3D11DepthStencilView *pDepthStencilView, UINT UAVStartSlot,
                                                       UINT NumUAVs, ID3D11UnorderedAccessView **ppUnorderedAccessViews,
                                                       const UINT *pUAVInitialCounts)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc) {
      sc->shadow.om_rtv_valid = false;
      npt_shadow_invalidate_srvs(sc);
      npt_shadow_invalidate_ia_buffers(sc);
   }
   if (NumRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
      /* Kept: still known only if this context set them last. */
      struct npt_d3d11_context_aux *aux = ((struct npt_com_base *)self)->aux;
      npt_ctx_state_take();
      if (aux && npt_om_writer != aux)
         aux->om_known = false;
      npt_om_writer = aux;
      npt_ctx_state_give();
   } else {
      /* The host unbinds render targets that overlap the new UAVs. */
      bool uavs = false;
      if (NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS && ppUnorderedAccessViews)
         for (UINT i = 0; i < NumUAVs; i++)
            uavs |= ppUnorderedAccessViews[i] != NULL;
      npt_ctx_record_om(self, !uavs, NumRTVs, ppRenderTargetViews, pDepthStencilView);
   }
   npt_id3d11devicecontext_default_OMSetRenderTargetsAndUnorderedAccessViews(
      self, NumRTVs, ppRenderTargetViews, pDepthStencilView, UAVStartSlot, NumUAVs, ppUnorderedAccessViews,
      pUAVInitialCounts);
}

static bool
npt_ctx_answer_om(void *self, UINT NumViews, ID3D11RenderTargetView **views, ID3D11DepthStencilView **depth)
{
   struct npt_d3d11_context_aux *aux = ((struct npt_com_base *)self)->aux;
   npt_ctx_state_take();
   const bool known = aux && aux->om_known && npt_om_writer == aux;
   if (known) {
      if (views)
         for (UINT i = 0; i < NumViews; i++) {
            void *v = i < NPT_CTX_RTV_SLOTS ? aux->rtv[i] : NULL;
            if (v)
               npt_com_default_addref(v);
            views[i] = v;
         }
      if (depth) {
         if (aux->dsv)
            npt_com_default_addref(aux->dsv);
         *depth = aux->dsv;
      }
   }
   npt_ctx_state_give();
   return known;
}

static void NPT_STDMETHODCALLTYPE
ctx_RSSetViewports_override(void *self, UINT NumViewports, const D3D11_VIEWPORT *pViewports)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc && NumViewports <= NPT_CTX_VIEWPORTS && (NumViewports == 0 || pViewports)) {
      if (sc->shadow.rs_vp_valid && sc->shadow.rs_vp_count == NumViewports &&
          (NumViewports == 0 ||
           memcmp(sc->shadow.rs_vp, pViewports, NumViewports * sizeof(*pViewports)) == 0))
         return;
      sc->shadow.rs_vp_valid = true;
      sc->shadow.rs_vp_count = NumViewports;
      if (NumViewports)
         memcpy(sc->shadow.rs_vp, pViewports, NumViewports * sizeof(*pViewports));
   } else if (sc && NumViewports > NPT_CTX_VIEWPORTS) {
      /* Host ignores > 16 viewports, preserving old ones. */
   } else if (sc) {
      sc->shadow.rs_vp_valid = false;
   }
   npt_ctx_record_rs(self, true, NumViewports, pViewports);
   npt_id3d11devicecontext_default_RSSetViewports(self, NumViewports, pViewports);
}

static void NPT_STDMETHODCALLTYPE
ctx_RSGetViewports_override(void *self, UINT *pNumViewports, D3D11_VIEWPORT *pViewports)
{
   struct npt_d3d11_context_aux *aux = ((struct npt_com_base *)self)->aux;
   npt_ctx_state_take();
   const bool known = pNumViewports && aux && aux->rs_known && npt_rs_writer == aux;
   if (known) {
      /* As the host's RSGetViewports does. */
      const UINT available = aux->viewport_count, requested = *pNumViewports;
      if (pViewports) {
         for (UINT i = 0; i < requested; i++) {
            if (i < available)
               pViewports[i] = aux->viewports[i];
            else
               memset(&pViewports[i], 0, sizeof(pViewports[i]));
         }
         *pNumViewports = available < requested ? available : requested;
      } else {
         *pNumViewports = available;
      }
   }
   npt_ctx_state_give();
   if (!known)
      npt_id3d11devicecontext_default_RSGetViewports(self, pNumViewports, pViewports);
}

static void npt_defer_reset_bindings(void *self, bool il_known, bool unknown);
static void npt_defer_flush_all_pending(void *self);

static void NPT_STDMETHODCALLTYPE
ctx1_SwapDeviceContextState_override(void *self, ID3DDeviceContextState *pState,
                                     ID3DDeviceContextState **ppPreviousState)
{
   npt_inline_flush_all_pending(self);
   npt_defer_flush_all_pending(self);
   npt_defer_reset_bindings(self, false, true);
   npt_ctx_record_om(self, false, 0, NULL, NULL);
   npt_ctx_record_rs(self, false, 0, NULL);
   {
      struct npt_d3d11_context_aux *sc = npt_defer_ctx_get(self);
      if (sc && npt_defer_ctx_is_immediate(self, sc))
         npt_shadow_invalidate_all(sc);
   }
   npt_id3d11devicecontext1_default_SwapDeviceContextState(self, pState, ppPreviousState);
}

static void NPT_STDMETHODCALLTYPE
ctx_ExecuteCommandList_override(void *self, ID3D11CommandList *pCommandList, BOOL RestoreContextState)
{
   npt_inline_flush_all_pending(self);
   npt_defer_flush_all_pending(self);
   if (!RestoreContextState) {
      npt_defer_reset_bindings(self, true, false);
      npt_ctx_record_cleared(self);
      struct npt_d3d11_context_aux *sc = npt_defer_ctx_get(self);
      if (sc && npt_defer_ctx_is_immediate(self, sc))
         npt_shadow_invalidate_all(sc);
   }
   npt_id3d11devicecontext_default_ExecuteCommandList(self, pCommandList, RestoreContextState);
}

static HRESULT NPT_STDMETHODCALLTYPE
ctx_FinishCommandList_override(void *self, BOOL RestoreDeferredContextState, ID3D11CommandList **ppCommandList)
{
   if (!RestoreDeferredContextState) {
      npt_defer_reset_bindings(self, true, false);
      npt_ctx_record_cleared(self);
   }
   return npt_id3d11devicecontext_default_FinishCommandList(self, RestoreDeferredContextState, ppCommandList);
}


/*
 * Obelisk: deferred, ranged sync of dynamic vertex and index buffers.
 *
 * The rename-ring path ships the whole buffer at every Unmap. Rocket League (UE3) streams its immediate-mode geometry
 * through a 4 MiB dynamic vertex buffer and index buffer with Map(WRITE_NO_OVERWRITE) appends: about 7000 Unmaps per
 * second, each copying 4 MiB on the host (about 30 GB/s of memcpy, half the renderer's ring thread). A dynamic buffer
 * whose only bind flags are VERTEX_BUFFER/INDEX_BUFFER can only be read by input-assembler draws (and copies), so its
 * Unmap is deferred and each draw ships just the bytes it reads: the vertex range of its vertex buffers and the index
 * range of its index buffer (the vertex range of an indexed draw comes from scanning the indices, which the guest has
 * in the same slot memory). Draws whose reads cannot be bounded (instancing, indirect, DrawAuto, a static index buffer)
 * ship whole buffers, as before. Copies flush whole buffers first. NPT_DEFER_DYNAMIC=0 turns this off.
 */
struct npt_d3d11_input_layout_aux {
   bool known;
   bool has_instanced_elements;
   uint32_t instanced_slots;
   uint32_t per_vertex_slots;
};

static const GUID *const input_layout_tiers[] = {
   &NPT_IID_ID3D11InputLayout, NULL,
};

static void
npt_input_layout_aux_destroy(void *aux_raw)
{
   free(aux_raw);
}

static void
npt_input_layout_aux_init(struct npt_com_base *com, struct npt_device *dev, uint64_t host_id)
{
   (void)dev; (void)host_id;
   com->aux_destroy = npt_input_layout_aux_destroy;
}

static HRESULT NPT_STDMETHODCALLTYPE
dev_CreateInputLayout_override(void *self, const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs,
                               UINT NumElements, const void *pShaderBytecodeWithInputSignature,
                               SIZE_T BytecodeLength, ID3D11InputLayout **ppInputLayout)
{
   HRESULT hr = npt_id3d11device_default_CreateInputLayout(
      self, pInputElementDescs, NumElements, pShaderBytecodeWithInputSignature, BytecodeLength,
      ppInputLayout);
   if (NPT_SUCCEEDED(hr) && ppInputLayout && *ppInputLayout) {
      struct npt_d3d11_input_layout_aux *la =
         npt_com_family_aux(*ppInputLayout, npt_input_layout_aux_destroy);
      if (la) {
         bool has_inst = false;
         uint32_t inst_slots = 0, vert_slots = 0;
         if (pInputElementDescs) {
            for (UINT i = 0; i < NumElements; i++) {
               const uint32_t bit = pInputElementDescs[i].InputSlot < 32
                                       ? (1u << pInputElementDescs[i].InputSlot)
                                       : ~0u;
               if (pInputElementDescs[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA) {
                  has_inst = true;
                  inst_slots |= bit;
               } else {
                  vert_slots |= bit;
               }
            }
         }
         la->known = true;
         la->has_instanced_elements = has_inst;
         la->instanced_slots = inst_slots;
         la->per_vertex_slots = vert_slots;
      }
   }
   return hr;
}

static struct { uint64_t ships, bytes, full, skipped; } npt_defer_stats;

static bool npt_defer_on;
static bool npt_defer_batch_enabled;
static bool npt_defer_sse41;
static atomic_int npt_defer_init_once = 0;

void
npt_defer_on_gpu_sync(void)
{
   atomic_fetch_add_explicit(&npt_defer_sync_epoch, 1, memory_order_release);
}

static void
npt_defer_init_impl(void)
{
   char buf[8];
   DWORD n = GetEnvironmentVariableA("NPT_DEFER_DYNAMIC", buf, sizeof(buf));
   npt_defer_on = !(n > 0 && n < sizeof(buf) && buf[0] == '0');
   n = GetEnvironmentVariableA("NPT_DEFER_BATCH", buf, sizeof(buf));
   npt_defer_batch_enabled = npt_defer_on && !(n > 0 && n < sizeof(buf) && buf[0] == '0');
#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
   unsigned a, b, c, d;
   npt_defer_sse41 = npt_defer_on && __get_cpuid(1, &a, &b, &c, &d) && (c & bit_SSE4_1);
#endif
   npt_log("deferred dynamic VB/IB sync %s, batch %d, SSE4.1 %d",
           npt_defer_on ? "on" : "off", npt_defer_batch_enabled, npt_defer_sse41);
}

static bool
npt_defer_enabled(void)
{
   NPT_CALL_ONCE(npt_defer_init_once, npt_defer_init_impl());
   return npt_defer_on;
}

static struct npt_d3d11_context_aux *
npt_defer_ctx_get(void *self)
{
   return (struct npt_d3d11_context_aux *)
      npt_com_family_aux(self, npt_ctx_aux_destroy);
}

static bool
npt_defer_ctx_is_immediate(void *self, struct npt_d3d11_context_aux *c)
{
   if (!c)
      return false;
   int8_t st = atomic_load_explicit(&c->immediate_state, memory_order_acquire);
   if (unlikely(st < 0)) {
      const bool imm =
         npt_id3d11devicecontext_default_GetType(self) == D3D11_DEVICE_CONTEXT_IMMEDIATE;
      npt_ctx_state_take();
      st = atomic_load_explicit(&c->immediate_state, memory_order_relaxed);
      if (st < 0) {
         st = imm ? 1 : 0;
         if (imm) {
            atomic_fetch_add_explicit(&npt_imm_ctx_count, 1u, memory_order_release);
            npt_defer_ia_note_writer(&npt_defer_ia_tracker, c->dev, c->d3d11_dev_id,
                                     c, &c->ia_bindings_unknown);
         }
         atomic_store_explicit(&c->immediate_state, st, memory_order_release);
      }
      npt_ctx_state_give();
   }
   return st == 1;
}

static inline struct npt_d3d11_context_aux *
npt_shadow_ensure_owner(void *self)
{
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (!c || !npt_defer_ctx_is_immediate(self, c))
      return NULL;
   struct npt_d3d11_context_aux *owner =
      atomic_load_explicit(&npt_shadow_owner, memory_order_acquire);
   if (unlikely(owner != c || !c->shadow.initialized)) {
      npt_shadow_invalidate_all(c);
      atomic_store_explicit(&npt_shadow_owner, c, memory_order_release);
   }
   return c;
}

static void
npt_defer_pend_list_add(struct npt_d3d11_buffer_aux *aux)
{
   if (!aux)
      return;
   npt_ctx_state_take();
   if (!aux->in_pend_list) {
      list_addtail(&aux->pend_head, &npt_defer_pend_list);
      aux->in_pend_list = true;
      atomic_fetch_add_explicit(&npt_defer_pend_count, 1, memory_order_release);
   }
   npt_ctx_state_give();
}

static void
npt_defer_pend_list_remove(struct npt_d3d11_buffer_aux *aux)
{
   if (!aux)
      return;
   npt_ctx_state_take();
   if (aux->in_pend_list) {
      list_delinit(&aux->pend_head);
      aux->in_pend_list = false;
      atomic_fetch_sub_explicit(&npt_defer_pend_count, 1, memory_order_release);
   }
   npt_ctx_state_give();
}

/* Whether this buffer's DISCARD/NO_OVERWRITE Unmaps on this context are deferred. */
static bool
npt_defer_buffer(void *self, struct npt_d3d11_buffer *b)
{
   struct npt_d3d11_buffer_aux *aux = npt_d3d11_buffer_get_aux(b);
   if (!aux)
      return false;
   if (aux->defer < 0) {
      D3D11_BUFFER_DESC d;
      const UINT defer_binds = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER |
                               D3D11_BIND_CONSTANT_BUFFER;
      aux->defer = npt_defer_enabled() && npt_d3d11_buffer_fill_desc(b, &d) && d.Usage == D3D11_USAGE_DYNAMIC &&
                   d.BindFlags && !(d.BindFlags & ~defer_binds) && !d.MiscFlags;
   }
   if (!aux->defer)
      return false;
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   return npt_defer_ctx_is_immediate(self, c);
}

static void
npt_defer_reset_bindings(void *self, bool il_known, bool unknown)
{
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (!c)
      return;
   const bool is_imm = npt_defer_enabled() && npt_defer_ctx_is_immediate(self, c);
   npt_ctx_state_take();
   npt_ia_lock(c);
   memset(c->vb, 0, sizeof(c->vb));
   c->vb_bound = 0;
   c->ib = NULL;
   memset(c->cb, 0, sizeof(c->cb));
   memset(c->cb_bound, 0, sizeof(c->cb_bound));
   c->ia_bindings_unknown = unknown;
   c->il_known = il_known;
   c->has_instanced_elements = !il_known;
   c->instanced_slots = il_known ? 0u : ~0u;
   c->per_vertex_slots = il_known ? 0u : ~0u;
   npt_ia_unlock(c);
   if (is_imm)
      npt_defer_ia_reset(&npt_defer_ia_tracker, c->dev, c->d3d11_dev_id, c,
                         unknown, &c->ia_bindings_unknown);
   npt_ctx_state_give();
}

/* Only batch adjacent uploads within a single call. Each command retains
 * its own header and the host consumes them in order. The final tail is
 * a conservative completion point for every slot in the group. */
struct npt_defer_batch {
   void *self;
   unsigned count;
   bool immediate;
   struct npt_defer_batch_entry entries[NPT_DEFER_BATCH_SIZE];
};

static void
npt_defer_flush_batch(struct npt_defer_batch *batch)
{
   if (!batch->count)
      return;
   struct npt_cmd_unmap_resource cmds[NPT_DEFER_BATCH_SIZE];
   const uint64_t context_id = ((struct npt_com_base *)batch->self)->base.id;
   for (unsigned i = 0; i < batch->count; i++) {
      struct npt_d3d11_buffer *b = (struct npt_d3d11_buffer *)batch->entries[i].buf;
      const uint32_t slot = batch->entries[i].slot;
      const uint32_t flags = NPT_MAP_ACCESS_WRITE |
         (batch->entries[i].discard ? NPT_MAP_ACCESS_DISCARD : NPT_MAP_ACCESS_NO_OVERWRITE);
      npt_dispatch_prepare_unmap_range(&cmds[i], context_id,
                                       ((struct npt_com_base *)b)->base.id,
                                       npt_d3d11_buffer_get_slot_shmem_res_id(b, slot),
                                       npt_d3d11_buffer_get_byte_width(b),
                                       npt_d3d11_buffer_slot_offset(b, slot),
                                       flags,
                                       batch->entries[i].lo,
                                       batch->entries[i].hi);
   }
   struct npt_ring *ring = npt_com_self_ring(batch->self);
   uint32_t seqno = 0;
   if (!npt_ring_submit_raw_seqno(ring, cmds, batch->count * sizeof(cmds[0]), &seqno)) {
      /* A failed submission cannot advance a slot's completion point. */
      for (unsigned i = 0; i < batch->count; i++) {
         struct npt_d3d11_buffer *b = (struct npt_d3d11_buffer *)batch->entries[i].buf;
         struct npt_d3d11_buffer_aux *aux = npt_d3d11_buffer_get_aux(b);
         npt_defer_tracker_on_submit_failed(&aux->defer_sync, batch->entries[i].discard);
         npt_defer_pend_list_add(aux);
      }
      batch->count = 0;
      return;
   }
   for (unsigned i = 0; i < batch->count; i++) {
      struct npt_d3d11_buffer *b = (struct npt_d3d11_buffer *)batch->entries[i].buf;
      npt_d3d11_buffer_mark_slot_submitted(b, batch->entries[i].slot, seqno, ring);
   }
   batch->count = 0;
}

static inline __attribute__((always_inline)) void
npt_defer_ship(struct npt_defer_batch *batch, struct npt_d3d11_buffer *b,
               uint64_t lo, uint64_t hi, bool record_exact)
{
   struct npt_d3d11_buffer_aux *aux = npt_d3d11_buffer_get_aux(b);
   if (!aux)
      return;
   npt_defer_tracker_sync_epoch(
      &aux->defer_sync,
      atomic_load_explicit(&npt_defer_sync_epoch, memory_order_acquire));
   const uint32_t width = npt_d3d11_buffer_get_byte_width(b);
   uint32_t req_lo = 0, req_hi = 0, ship_lo = 0, ship_hi = 0;
   bool discard = false, skipped = false;
   if (!npt_defer_tracker_plan_ship(&aux->defer_sync, width, lo, hi, record_exact,
                                    &req_lo, &req_hi, &ship_lo, &ship_hi,
                                    &discard, &skipped)) {
      if (skipped)
         npt_defer_stats.skipped++;
      return;
   }

   const uint32_t slot = npt_d3d11_buffer_get_current_slot(b);
   bool new_ship = false;
   if (batch->immediate) {
      struct npt_ring *ring = npt_com_self_ring(batch->self);
      uint32_t seqno = 0;
      const uint32_t flags = NPT_MAP_ACCESS_WRITE |
         (discard ? NPT_MAP_ACCESS_DISCARD : NPT_MAP_ACCESS_NO_OVERWRITE);
      if (!npt_dispatch_resource_unmap_range_seqno(
             ring, ((struct npt_com_base *)batch->self)->base.id,
             ((struct npt_com_base *)b)->base.id, 0,
             npt_d3d11_buffer_get_slot_shmem_res_id(b, slot),
             width, npt_d3d11_buffer_slot_offset(b, slot),
             flags, ship_lo, ship_hi, &seqno))
         return;
      npt_d3d11_buffer_mark_slot_submitted(b, slot, seqno, ring);
      npt_defer_tracker_commit_ship(&aux->defer_sync, width, req_lo, req_hi,
                                    ship_lo, ship_hi, record_exact);
      if (!aux->defer_sync.pend_dirty)
         npt_defer_pend_list_remove(aux);
      npt_defer_stats.ships++;
      npt_defer_stats.bytes += ship_hi - ship_lo;
      if (ship_lo == 0 && ship_hi == width)
         npt_defer_stats.full++;
      new_ship = true;
   } else {
      uint32_t merged_lo = 0, merged_hi = 0;
      int64_t byte_delta = 0;
      if (npt_defer_batch_coalesce(batch->entries, &batch->count, b, slot,
                                   ship_lo, ship_hi, discard,
                                   &merged_lo, &merged_hi, &byte_delta)) {
         npt_defer_tracker_commit_ship(&aux->defer_sync, width, req_lo, req_hi,
                                       merged_lo, merged_hi, record_exact);
         if (!aux->defer_sync.pend_dirty)
            npt_defer_pend_list_remove(aux);
         if (byte_delta > 0)
            npt_defer_stats.bytes += (uint64_t)byte_delta;
         if (merged_lo == 0 && merged_hi == width)
            npt_defer_stats.full++;
      } else {
         const unsigned i = batch->count++;
         batch->entries[i].buf = b;
         batch->entries[i].slot = slot;
         batch->entries[i].lo = ship_lo;
         batch->entries[i].hi = ship_hi;
         batch->entries[i].discard = discard;
         npt_defer_tracker_commit_ship(&aux->defer_sync, width, req_lo, req_hi,
                                       ship_lo, ship_hi, record_exact);
         if (!aux->defer_sync.pend_dirty)
            npt_defer_pend_list_remove(aux);
         npt_defer_stats.ships++;
         npt_defer_stats.bytes += ship_hi - ship_lo;
         if (ship_lo == 0 && ship_hi == width)
            npt_defer_stats.full++;
         new_ship = true;
         if (batch->count == NPT_DEFER_BATCH_SIZE)
            npt_defer_flush_batch(batch);
      }
   }

   if (NPT_DEBUG(PROFILE) && new_ship && npt_defer_stats.ships % 20000 == 0)
      npt_log("deferred VB/IB sync: %llu ships, %.1f MiB shipped, %llu whole-buffer, %llu skipped",
              (unsigned long long)npt_defer_stats.ships, npt_defer_stats.bytes / 1048576.0,
              (unsigned long long)npt_defer_stats.full, (unsigned long long)npt_defer_stats.skipped);
}

static void
npt_defer_ship_all(struct npt_defer_batch *batch, struct npt_d3d11_buffer *b)
{
   if (b)
      npt_defer_ship(batch, b, 0, npt_d3d11_buffer_get_byte_width(b), false);
}

/* Bindings hold no reference (that would change the game's visible refcounts); a destroyed buffer is dropped from
 * every binding by the destroy hook instead. */
/* Consume slots in binding order. Only called for nonzero masks. */
static inline unsigned
npt_defer_next_slot(uint32_t *mask)
{
#ifdef _WIN32
   unsigned long slot;
   _BitScanForward(&slot, *mask);
#else
   unsigned slot = __builtin_ctz(*mask);
#endif
   *mask &= *mask - 1;
   return (unsigned)slot;
}

static void
npt_defer_bind_vertex(struct npt_d3d11_context_aux *c, unsigned slot, struct npt_d3d11_buffer *b)
{
   c->vb[slot] = b;
   if (b)
      c->vb_bound |= 1u << slot;
   else
      c->vb_bound &= ~(1u << slot);
}

static void
npt_inline_pend_list_add(struct npt_d3d11_buffer_aux *aux,
                         struct npt_ring *ring, uint64_t ctx_id)
{
   if (!aux)
      return;
   npt_ctx_state_take();
   aux->inline_ring = ring;
   aux->inline_ctx_id = ctx_id;
   if (!aux->in_inline_pend_list) {
      list_addtail(&aux->inline_pend_head, &npt_inline_pend_list);
      aux->in_inline_pend_list = true;
      atomic_fetch_add_explicit(&npt_inline_pend_count, 1, memory_order_release);
   }
   npt_ctx_state_give();
}

static void
npt_inline_pend_list_remove(struct npt_d3d11_buffer_aux *aux)
{
   if (!aux || !aux->in_inline_pend_list)
      return;
   npt_ctx_state_take();
   if (aux->in_inline_pend_list) {
      list_delinit(&aux->inline_pend_head);
      aux->in_inline_pend_list = false;
      atomic_fetch_sub_explicit(&npt_inline_pend_count, 1, memory_order_release);
   }
   npt_ctx_state_give();
}

static void
npt_inline_flush_buffer(void *self, struct npt_d3d11_buffer *b)
{
   struct npt_d3d11_buffer_aux *aux = b ? npt_d3d11_buffer_get_aux(b) : NULL;
   if (!aux || !aux->in_inline_pend_list || !aux->inline_buf)
      return;
   struct npt_ring *ring = NULL;
   uint64_t ctx_id = 0;
   npt_ctx_state_take();
   if (aux->in_inline_pend_list) {
      ring = aux->inline_ring;
      ctx_id = aux->inline_ctx_id;
      list_delinit(&aux->inline_pend_head);
      aux->in_inline_pend_list = false;
      atomic_fetch_sub_explicit(&npt_inline_pend_count, 1, memory_order_release);
   } else {
      npt_ctx_state_give();
      return;
   }
   npt_ctx_state_give();
   if (!ring)
      ring = npt_com_self_ring(self);
   if (!ctx_id)
      ctx_id = ((struct npt_com_base *)self)->base.id;
   (void)npt_dispatch_resource_inline_write(
      ring, ctx_id, ((struct npt_com_base *)b)->base.id,
      0u, aux->inline_buf, aux->byte_width,
      NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD);
}

static void
npt_inline_flush_all_pending(void *self)
{
   if (likely(atomic_load_explicit(&npt_inline_pend_count, memory_order_acquire) == 0))
      return;
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (!c || !npt_defer_ctx_is_immediate(self, c))
      return;
   struct npt_device *dev = npt_com_self_device(self);
   const uint64_t ctx_dev_id = c->d3d11_dev_id;
   struct npt_ring *fallback_ring = npt_com_self_ring(self);
   const uint64_t fallback_ctx_id = ((struct npt_com_base *)self)->base.id;

   for (;;) {
      struct npt_d3d11_buffer *b = NULL;
      struct npt_d3d11_buffer_aux *picked = NULL;
      struct npt_ring *ring = NULL;
      uint64_t ctx_id = 0;
      npt_ctx_state_take();
      list_for_each_entry(struct npt_d3d11_buffer_aux, baux,
                          &npt_inline_pend_list, inline_pend_head) {
         if (!baux->com || baux->com->base.device != dev)
            continue;
         if (ctx_dev_id && baux->d3d11_dev_id &&
             baux->d3d11_dev_id != ctx_dev_id)
            continue;
         if (!npt_defer_try_addref_pub(&baux->com->base.pub_ref))
            continue;
         ring = baux->inline_ring;
         ctx_id = baux->inline_ctx_id;
         list_delinit(&baux->inline_pend_head);
         baux->in_inline_pend_list = false;
         atomic_fetch_sub_explicit(&npt_inline_pend_count, 1, memory_order_release);
         b = (struct npt_d3d11_buffer *)baux->com;
         picked = baux;
         break;
      }
      npt_ctx_state_give();
      if (!b)
         break;
      if (!ring)
         ring = fallback_ring;
      if (!ctx_id)
         ctx_id = fallback_ctx_id;
      if (picked->inline_buf && picked->byte_width) {
         (void)npt_dispatch_resource_inline_write(
            ring, ctx_id, ((struct npt_com_base *)b)->base.id,
            0u, picked->inline_buf, picked->byte_width,
            NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD);
      }
      npt_com_default_release(b);
   }
}

static void
npt_defer_buffer_destroyed(void *buffer)
{
   struct npt_d3d11_buffer_aux *baux =
      npt_d3d11_buffer_get_aux((struct npt_d3d11_buffer *)buffer);
   if (!baux)
      return;
   const bool ia_bound =
      atomic_load_explicit(&baux->ia_bound_ever, memory_order_acquire);
   if (!baux->in_pend_list && !baux->in_inline_pend_list && !ia_bound)
      return;

   npt_ctx_state_take();
   if (baux->in_pend_list) {
      list_delinit(&baux->pend_head);
      baux->in_pend_list = false;
      atomic_fetch_sub_explicit(&npt_defer_pend_count, 1, memory_order_release);
   }
   if (baux->in_inline_pend_list) {
      list_delinit(&baux->inline_pend_head);
      baux->in_inline_pend_list = false;
      atomic_fetch_sub_explicit(&npt_inline_pend_count, 1, memory_order_release);
   }
   if (ia_bound) {
      list_for_each_entry(struct npt_d3d11_context_aux, c, &npt_ctx_aux_list,
                          ctx_list_head) {
         npt_ia_lock(c);
         for (uint32_t mask = c->vb_bound; mask;) {
            unsigned k = npt_defer_next_slot(&mask);
            if ((void *)c->vb[k] == buffer)
               npt_defer_bind_vertex(c, k, NULL);
         }
         if ((void *)c->ib == buffer)
            c->ib = NULL;
         for (unsigned st = 0; st < NPT_SHADOW_NUM_STAGES; st++) {
            for (uint32_t mask = c->cb_bound[st]; mask;) {
               unsigned k = npt_defer_next_slot(&mask);
               if ((void *)c->cb[st][k] == buffer) {
                  c->cb[st][k] = NULL;
                  c->cb_bound[st] &= (uint16_t)~(1u << k);
               }
            }
         }
         npt_ia_unlock(c);
      }
   }
   npt_ctx_state_give();
}

static struct npt_d3d11_buffer *
npt_defer_pending(struct npt_d3d11_buffer *b)
{
   struct npt_d3d11_buffer_aux *aux = b ? npt_d3d11_buffer_get_aux(b) : NULL;
   return aux && aux->defer == 1 && aux->defer_sync.pend_dirty ? b : NULL;
}

static void
npt_defer_flush_all_pending(void *self)
{
   if (atomic_load_explicit(&npt_defer_pend_count, memory_order_acquire) == 0)
      return;
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (!c || !npt_defer_ctx_is_immediate(self, c))
      return;
   struct npt_device *dev = npt_com_self_device(self);
   const uint64_t ctx_dev_id = c->d3d11_dev_id;
   struct npt_defer_batch batch;
   batch.self = self;
   batch.count = 0;
   batch.immediate = true;

   for (;;) {
      struct npt_d3d11_buffer *b = NULL;
      npt_ctx_state_take();
      list_for_each_entry(struct npt_d3d11_buffer_aux, baux,
                          &npt_defer_pend_list, pend_head) {
         if (!baux->com || baux->com->base.device != dev)
            continue;
         if (ctx_dev_id && baux->d3d11_dev_id &&
             baux->d3d11_dev_id != ctx_dev_id)
            continue;
         if (!npt_defer_try_addref_pub(&baux->com->base.pub_ref))
            continue;
         list_delinit(&baux->pend_head);
         baux->in_pend_list = false;
         atomic_fetch_sub_explicit(&npt_defer_pend_count, 1, memory_order_release);
         b = (struct npt_d3d11_buffer *)baux->com;
         break;
      }
      npt_ctx_state_give();
      if (!b)
         break;
      if (npt_defer_pending(b))
         npt_defer_ship_all(&batch, b);
      npt_com_default_release(b);
   }
}

static void
npt_defer_invalidate_dst_buffer(void *self, ID3D11Resource *dst)
{
   struct npt_d3d11_buffer *b = npt_d3d11_buffer_cast(dst);
   if (!b)
      return;
   if (npt_defer_pending(b)) {
      struct npt_defer_batch batch;
      batch.self = self;
      batch.count = 0;
      batch.immediate = true;
      npt_defer_ship_all(&batch, b);
   }
   npt_inline_flush_buffer(self, b);
   npt_d3d11_buffer_invalidate_static_ib(b);
   struct npt_d3d11_buffer_aux *aux = npt_d3d11_buffer_get_aux(b);
   if (aux) {
      aux->defer = 0;
      aux->index_size = 0;
      aux->inline_last_write = false;
      aux->host_dirty_from_gpu = true;
      aux->readback_flush_pending = false;
      npt_defer_tracker_on_map(&aux->defer_sync, true);
      npt_defer_pend_list_remove(aux);
   }
}

struct npt_defer_draw_snapshot {
   bool il_known;
   bool has_instanced_elements;
   uint32_t instanced_slots;
   uint32_t per_vertex_slots;
   struct npt_d3d11_buffer *vb[NPT_DEFER_VB_SLOTS];
   UINT vb_stride[NPT_DEFER_VB_SLOTS];
   UINT vb_offset[NPT_DEFER_VB_SLOTS];
   struct npt_d3d11_buffer *ib;
   DXGI_FORMAT ib_format;
   UINT ib_offset;
};

/* Ships whole every pending buffer bound to the input assembler. */
static void
npt_defer_ship_bound_all(struct npt_defer_batch *batch,
                         const struct npt_defer_draw_snapshot *snap,
                         uint32_t pending)
{
   while (pending)
      npt_defer_ship_all(batch, snap->vb[npt_defer_next_slot(&pending)]);
   if (npt_defer_pending(snap->ib))
      npt_defer_ship_all(batch, snap->ib);
}

static void
npt_defer_ship_vertices(struct npt_defer_batch *batch,
                        const struct npt_defer_draw_snapshot *snap,
                        uint32_t pending, uint64_t first, uint64_t count,
                        bool record_exact_vertices)
{
   while (pending) {
      unsigned i = npt_defer_next_slot(&pending);
      struct npt_d3d11_buffer *b = snap->vb[i];
      const uint64_t stride = snap->vb_stride[i], off = snap->vb_offset[i];
      const bool need_vert = count &&
         npt_defer_slot_needs_vertices(snap->il_known, snap->per_vertex_slots, i);
      const bool need_inst0 =
         npt_defer_slot_needs_instance0(snap->il_known, snap->has_instanced_elements,
                                        snap->instanced_slots, need_vert, i,
                                        first, count);
      if (!stride) {
         if (need_vert || need_inst0)
            npt_defer_ship_all(batch, b);
         continue;
      }
      if (need_inst0)
         npt_defer_ship(batch, b, off, off + stride, true);
      if (need_vert)
         npt_defer_ship(batch, b, off + first * stride, off + (first + count) * stride,
                        record_exact_vertices);
   }
}

static inline __attribute__((always_inline)) bool
npt_defer_bounds(const uint8_t *p, UINT count, uint32_t isz, uint32_t *vmin, uint32_t *vmax)
{
   return npt_defer_scan_indices(p, count, isz, vmin, vmax);
}

#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
/* Packed unsigned min/max translate directly on Apple Silicon. Keep the
 * rest of the DLL at its baseline ISA, including the short scalar tails. */
static __attribute__((target("sse4.1"), noinline)) bool
npt_defer_bounds_sse41(const uint8_t *p, UINT count, uint32_t isz, uint32_t *vmin, uint32_t *vmax)
{
   return npt_defer_scan_indices(p, count, isz, vmin, vmax);
}
#endif

/* Ships the index range of an indexed draw and returns the vertex range it references (false: unknown). */
static bool
npt_defer_index_range(struct npt_defer_batch *batch,
                      const struct npt_defer_draw_snapshot *snap,
                      UINT count, UINT start, bool need_bounds,
                      uint32_t *vmin, uint32_t *vmax)
{
   if (!snap->ib || !count)
      return false;
   const uint32_t isz = snap->ib_format == DXGI_FORMAT_R32_UINT ? 4 : snap->ib_format == DXGI_FORMAT_R16_UINT ? 2 : 0;
   if (!isz)
      return false;
   struct npt_d3d11_buffer_aux *aux = npt_d3d11_buffer_get_aux(snap->ib);
   if (!aux)
      return false;
   const uint32_t ib_bytes = npt_d3d11_buffer_get_byte_width(snap->ib);
   const uint64_t lo = (uint64_t)snap->ib_offset + (uint64_t)start * isz, hi = lo + (uint64_t)count * isz;
   if (hi > ib_bytes)
      return false;

   if (aux->inline_mapped)
      return false;
   const bool use_inline = aux->inline_last_write && aux->inline_buf;

   if (!use_inline && aux->defer != 1) {
      if (!need_bounds)
         return true;
      if (!aux->ib_blocks_valid || (lo % isz) != 0)
         return false;
      const struct npt_static_ib_block *blocks =
         (isz == 2u) ? aux->ib_blocks16 : aux->ib_blocks32;
      const uint32_t block_cnt =
         (isz == 2u) ? aux->ib_blocks16_count : aux->ib_blocks32_count;
      const uint32_t first_idx = (uint32_t)(lo / isz);
      const uint32_t last_idx = first_idx + count - 1u;
      const uint32_t b0 = first_idx >> NPT_STATIC_IB_BLOCK_SHIFT;
      const uint32_t b1 = last_idx >> NPT_STATIC_IB_BLOCK_SHIFT;
      if (!blocks || b1 >= block_cnt)
         return false;
      uint32_t mn = UINT32_MAX, mx = 0;
      for (uint32_t bi = b0; bi <= b1; bi++) {
         if (blocks[bi].min_idx < mn)
            mn = blocks[bi].min_idx;
         if (blocks[bi].max_idx > mx)
            mx = blocks[bi].max_idx;
      }
      if (mn > mx)
         return false;
      *vmin = mn;
      *vmax = mx;
      return true;
   }

   if (!use_inline)
      npt_defer_ship(batch, snap->ib, lo, hi, true);
   /* An index-only update still needs the upload, but no vertex bounds. */
   if (!need_bounds)
      return true;
   if ((lo % isz) != 0)
      return false;
   /* Repeated passes over the same mesh need the same bounds. The base
    * vertex is applied by the caller and may differ between draws. */
   if (aux->index_size == isz && aux->index_offset == lo && aux->index_count == count) {
      *vmin = aux->index_min;
      *vmax = aux->index_max;
      return true;
   }
   const uint8_t *p = use_inline ? aux->inline_buf :
      npt_d3d11_buffer_slot_ptr(snap->ib, npt_d3d11_buffer_get_current_slot(snap->ib));
   if (!p)
      return false;
   uint32_t mn = 0, mx = 0;
   bool ok;
#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
   if (npt_defer_sse41)
      ok = npt_defer_bounds_sse41(p + lo, count, isz, &mn, &mx);
   else
#endif
      ok = npt_defer_bounds(p + lo, count, isz, &mn, &mx);
   if (!ok)
      return false;
   aux->index_offset = (uint32_t)lo;
   aux->index_count = count;
   aux->index_size = (uint8_t)isz;
   *vmin = aux->index_min = mn;
   *vmax = aux->index_max = mx;
   return true;
}

struct npt_defer_cb_snap {
   struct npt_d3d11_buffer *buf;
   uint32_t lo;
   uint32_t hi;
};

static void
npt_defer_before_draw(void *self, bool indexed, UINT count, UINT start, INT base,
                      UINT instance_count, UINT start_instance, bool allow_bounded)
{
   npt_inline_flush_all_pending(self);
   if (atomic_load_explicit(&npt_defer_pend_count, memory_order_acquire) == 0)
      return;
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (!c || !npt_defer_ctx_is_immediate(self, c))
      return;
   struct npt_defer_draw_snapshot snap;
   snap.ib = NULL;
   struct npt_defer_cb_snap cb_snap[NPT_SHADOW_STAGE_CS * NPT_SHADOW_CB_SLOTS];
   unsigned cb_count = 0;
   bool unknown = false;
   bool bounded = false;
   bool ib_pending = false;
   uint32_t pending = 0;

   const bool multi_imm =
      unlikely(atomic_load_explicit(&npt_imm_ctx_count, memory_order_acquire) > 1u);
   if (multi_imm)
      npt_ctx_state_take();
   npt_ia_lock(c);
   if (multi_imm)
      npt_defer_ia_check_draw(&npt_defer_ia_tracker, c->dev, c->d3d11_dev_id,
                              c, &c->ia_bindings_unknown);
   unknown = c->ia_bindings_unknown;
   if (!unknown) {
      snap.il_known = c->il_known;
      snap.has_instanced_elements = c->has_instanced_elements;
      snap.instanced_slots = c->instanced_slots;
      snap.per_vertex_slots = c->per_vertex_slots;
      bounded = allow_bounded &&
         npt_defer_draw_is_bounded(snap.il_known, snap.has_instanced_elements,
                                   instance_count, start_instance);
      /* A buffer may be mapped again without rebinding. Cache only bindings
       * across draws and sample their pending state + retain live refs here. */
      for (uint32_t mask = c->vb_bound; mask;) {
         unsigned i = npt_defer_next_slot(&mask);
         if (npt_defer_pending(c->vb[i]) &&
             npt_defer_try_addref_pub(&((struct npt_com_base *)c->vb[i])->base.pub_ref)) {
            snap.vb[i] = c->vb[i];
            snap.vb_stride[i] = c->vb_stride[i];
            snap.vb_offset[i] = c->vb_offset[i];
            pending |= 1u << i;
         }
      }
      ib_pending = npt_defer_pending(c->ib) != NULL;
      const bool need_ib = c->ib != NULL &&
         ((bounded && indexed) ? (pending != 0 || ib_pending)
                               : (!bounded && ib_pending));
      if (need_ib &&
          npt_defer_try_addref_pub(&((struct npt_com_base *)c->ib)->base.pub_ref)) {
         snap.ib = c->ib;
         snap.ib_format = c->ib_format;
         snap.ib_offset = c->ib_offset;
      }
      for (unsigned st = 0; st < NPT_SHADOW_STAGE_CS; st++) {
         for (uint32_t mask = c->cb_bound[st]; mask;) {
            unsigned k = npt_defer_next_slot(&mask);
            struct npt_d3d11_buffer *cb = c->cb[st][k];
            if (npt_defer_pending(cb) &&
                npt_defer_try_addref_pub(&((struct npt_com_base *)cb)->base.pub_ref)) {
               cb_snap[cb_count].buf = cb;
               cb_snap[cb_count].lo = c->cb_lo[st][k];
               cb_snap[cb_count].hi = c->cb_hi[st][k];
               cb_count++;
            }
         }
      }
   }
   npt_ia_unlock(c);
   if (multi_imm)
      npt_ctx_state_give();

   if (unknown) {
      npt_defer_flush_all_pending(self);
      return;
   }
   if (!pending && !cb_count && ((bounded && !indexed) || !snap.ib || !ib_pending)) {
      if (snap.ib)
         npt_com_default_release(snap.ib);
      return;
   }

   const uint32_t retained_vb = pending;
   struct npt_defer_batch batch;
   batch.self = self;
   batch.count = 0;
   /* A single stream starting at vertex zero needs at most one upload.
    * Keep it on the direct path without building the slot list. */
   if (bounded && !indexed && !start && pending && !(pending & (pending - 1)) && !cb_count) {
      const unsigned i = npt_defer_next_slot(&pending);
      const uint64_t stride = snap.vb_stride[i], off = snap.vb_offset[i];
      const bool need_vert = count &&
         npt_defer_slot_needs_vertices(snap.il_known, snap.per_vertex_slots, i);
      const bool need_inst0 =
         npt_defer_slot_needs_instance0(snap.il_known, snap.has_instanced_elements,
                                        snap.instanced_slots, need_vert, i, 0, 0);
      batch.immediate = true;
      if (!stride) {
         if (need_vert || need_inst0)
            npt_defer_ship_all(&batch, snap.vb[i]);
      } else if (need_vert) {
         npt_defer_ship(&batch, snap.vb[i], off, off + count * stride, true);
      } else if (need_inst0) {
         npt_defer_ship(&batch, snap.vb[i], off, off + stride, true);
      }
      goto out_release;
   }
   batch.immediate = !npt_defer_batch_enabled || (!pending && !ib_pending && cb_count <= 1);
   if (pending || ib_pending) {
      if (!bounded) {
         npt_defer_ship_bound_all(&batch, &snap, pending);
      } else if (!indexed) {
         npt_defer_ship_vertices(&batch, &snap, pending, start, count, true);
      } else {
         uint32_t vmin = 0, vmax = 0;
         const bool need_bounds = pending || base < 0;
         const bool valid = npt_defer_index_range(&batch, &snap, count, start, need_bounds, &vmin, &vmax);
         if (!valid ||
             (need_bounds &&
              ((int64_t)base + vmin < 0 ||
               (int64_t)base + vmax > (int64_t)UINT32_MAX)))
            npt_defer_ship_bound_all(&batch, &snap, pending);
         else if (need_bounds)
            npt_defer_ship_vertices(&batch, &snap, pending, (int64_t)base + vmin,
                                    (uint64_t)vmax - vmin + 1, false);
      }
   }
   for (unsigned ci = 0; ci < cb_count; ci++) {
      if (cb_snap[ci].hi > cb_snap[ci].lo)
         npt_defer_ship(&batch, cb_snap[ci].buf, cb_snap[ci].lo, cb_snap[ci].hi, true);
      else
         npt_defer_ship_all(&batch, cb_snap[ci].buf);
   }
   npt_defer_flush_batch(&batch);

out_release:
   for (unsigned ci = 0; ci < cb_count; ci++)
      npt_com_default_release(cb_snap[ci].buf);
   for (uint32_t mask = retained_vb; mask;) {
      unsigned i = npt_defer_next_slot(&mask);
      npt_com_default_release(snap.vb[i]);
   }
   if (snap.ib)
      npt_com_default_release(snap.ib);
}

static void
npt_defer_before_dispatch(void *self)
{
   npt_inline_flush_all_pending(self);
   if (atomic_load_explicit(&npt_defer_pend_count, memory_order_acquire) == 0)
      return;
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (!c || !npt_defer_ctx_is_immediate(self, c))
      return;
   struct npt_defer_cb_snap cb_snap[NPT_SHADOW_CB_SLOTS];
   unsigned cb_count = 0;
   bool unknown = false;
   const bool multi_imm =
      unlikely(atomic_load_explicit(&npt_imm_ctx_count, memory_order_acquire) > 1u);
   if (multi_imm)
      npt_ctx_state_take();
   npt_ia_lock(c);
   if (multi_imm)
      npt_defer_ia_check_draw(&npt_defer_ia_tracker, c->dev, c->d3d11_dev_id,
                              c, &c->ia_bindings_unknown);
   unknown = c->ia_bindings_unknown;
   if (!unknown) {
      for (uint32_t mask = c->cb_bound[NPT_SHADOW_STAGE_CS]; mask;) {
         unsigned k = npt_defer_next_slot(&mask);
         struct npt_d3d11_buffer *cb = c->cb[NPT_SHADOW_STAGE_CS][k];
         if (npt_defer_pending(cb) &&
             npt_defer_try_addref_pub(&((struct npt_com_base *)cb)->base.pub_ref)) {
            cb_snap[cb_count].buf = cb;
            cb_snap[cb_count].lo = c->cb_lo[NPT_SHADOW_STAGE_CS][k];
            cb_snap[cb_count].hi = c->cb_hi[NPT_SHADOW_STAGE_CS][k];
            cb_count++;
         }
      }
   }
   npt_ia_unlock(c);
   if (multi_imm)
      npt_ctx_state_give();
   if (unknown) {
      npt_defer_flush_all_pending(self);
      return;
   }
   if (!cb_count)
      return;
   struct npt_defer_batch batch;
   batch.self = self;
   batch.count = 0;
   batch.immediate = !npt_defer_batch_enabled || cb_count <= 1;
   for (unsigned ci = 0; ci < cb_count; ci++) {
      if (cb_snap[ci].hi > cb_snap[ci].lo)
         npt_defer_ship(&batch, cb_snap[ci].buf, cb_snap[ci].lo, cb_snap[ci].hi, true);
      else
         npt_defer_ship_all(&batch, cb_snap[ci].buf);
   }
   npt_defer_flush_batch(&batch);
   for (unsigned ci = 0; ci < cb_count; ci++)
      npt_com_default_release(cb_snap[ci].buf);
}

/*
 * WRITE_DISCARD / WRITE_NO_OVERWRITE take the rename-ring fast path
 * (no round-trip; Unmap replays Map+memcpy+Unmap on the host).
 * Other Map types take the sync MAP_RESOURCE path on slot 0.
 */
static HRESULT
ctx_Map_buffer(void *self, struct npt_d3d11_buffer *b, UINT Subresource,
               D3D11_MAP MapType, UINT MapFlags,
               D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
   struct npt_d3d11_buffer_aux *aux = npt_d3d11_buffer_get_aux(b);
   if (aux && aux->direct_shm_ptr && Subresource == 0 &&
       (MapType == D3D11_MAP_WRITE_NO_OVERWRITE || MapType == D3D11_MAP_WRITE_DISCARD)) {
      pMappedResource->pData = aux->direct_shm_ptr;
      pMappedResource->RowPitch = aux->byte_width;
      pMappedResource->DepthPitch = aux->byte_width;
      npt_d3d11_buffer_set_is_mapped(b, true);
      return NPT_S_OK;
   }
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   /* Inline WRITE_DISCARD path for small dynamic CB/VB/IB/SRV buffers
    * (<= min(NPT_INLINE_WRITE_MAX_BYTES, ring_direct_cap)) on the
    * immediate context: skips map_pool shmem and defers upload until Draw/Dispatch. */
   const uint32_t inline_bind_mask =
      D3D11_BIND_CONSTANT_BUFFER | D3D11_BIND_VERTEX_BUFFER |
      D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE;
   struct npt_ring *inline_ring = npt_com_self_ring(self);
   const uint32_t inline_hdr =
      (uint32_t)sizeof(struct npt_cmd_inline_write_resource);
   uint32_t inline_cap = 0;
   if (inline_ring && inline_ring->direct_size > inline_hdr) {
      const uint32_t ring_direct_cap = (inline_ring->direct_size - inline_hdr) & ~7u;
      inline_cap = NPT_INLINE_WRITE_MAX_BYTES < ring_direct_cap
         ? NPT_INLINE_WRITE_MAX_BYTES : ring_direct_cap;
   }
   if (aux && aux->has_desc && c && npt_defer_ctx_is_immediate(self, c) &&
       aux->desc.Usage == D3D11_USAGE_DYNAMIC &&
       (aux->desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) &&
       (aux->desc.BindFlags & inline_bind_mask) &&
       !(aux->desc.BindFlags & ~inline_bind_mask) &&
       aux->byte_width > 0 && aux->byte_width <= inline_cap &&
       Subresource == 0 && MapType == D3D11_MAP_WRITE_DISCARD && MapFlags == 0 &&
       !npt_d3d11_buffer_get_is_mapped(b)) {
      if (!aux->inline_buf)
         aux->inline_buf = malloc(aux->byte_width);
      if (aux->inline_buf) {
         npt_inline_pend_list_remove(aux);
         npt_defer_tracker_sync_epoch(
            &aux->defer_sync,
            atomic_load_explicit(&npt_defer_sync_epoch, memory_order_acquire));
         npt_defer_tracker_on_map(&aux->defer_sync, true);
         npt_defer_pend_list_remove(aux);
         aux->inline_last_write = false;
         aux->index_size = 0;
         aux->readback_flush_pending = false;
         aux->inline_mapped = true;
         pMappedResource->pData = aux->inline_buf;
         pMappedResource->RowPitch = aux->byte_width;
         pMappedResource->DepthPitch = aux->byte_width;
         npt_d3d11_buffer_set_last_map_access_flags(
            b, NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD);
         npt_d3d11_buffer_set_is_mapped(b, true);
         return NPT_S_OK;
      }
   }
   if (aux && aux->in_inline_pend_list)
      npt_inline_flush_buffer(self, b);

   if (!npt_d3d11_buffer_ensure_map_shmem(b))
      return NPT_E_OUTOFMEMORY;

   /* Even a NO_OVERWRITE map can append indices in a previously
    * unused range. Never carry bounds across a map or a slot change. */
   if (aux) {
      aux->index_size = 0;
      aux->readback_flush_pending = false;
   }
   if (MapType == D3D11_MAP_WRITE_DISCARD ||
       MapType == D3D11_MAP_WRITE_NO_OVERWRITE) {
      const uint32_t flags = npt_d3d11_map_to_access_flags(MapType);
      npt_defer_tracker_sync_epoch(
         &aux->defer_sync,
         atomic_load_explicit(&npt_defer_sync_epoch, memory_order_acquire));
      if (MapType == D3D11_MAP_WRITE_DISCARD) {
         if (aux)
            aux->inline_last_write = false;
         npt_defer_tracker_on_map(&aux->defer_sync, true);
         npt_defer_pend_list_remove(aux);
         npt_d3d11_buffer_rotate_slot(b);
      } else if (npt_defer_buffer(self, b)) {
         npt_defer_tracker_on_map(&aux->defer_sync, false);
      }
      const uint32_t byte_width = npt_d3d11_buffer_get_byte_width(b);
      if (MapType == D3D11_MAP_WRITE_NO_OVERWRITE &&
          aux && aux->inline_last_write && aux->inline_buf && byte_width) {
         npt_d3d11_buffer_rotate_slot(b);
         void *dst_ptr =
            npt_d3d11_buffer_slot_ptr(b, npt_d3d11_buffer_get_current_slot(b));
         if (dst_ptr)
            memcpy(dst_ptr, aux->inline_buf, byte_width);
         aux->inline_last_write = false;
      }
      void *slot_ptr =
         npt_d3d11_buffer_slot_ptr(b, npt_d3d11_buffer_get_current_slot(b));
      pMappedResource->pData = slot_ptr;
      pMappedResource->RowPitch = byte_width;
      pMappedResource->DepthPitch = byte_width;
      npt_d3d11_buffer_set_last_map_access_flags(b, flags);
      npt_d3d11_buffer_set_is_mapped(b, true);
      return NPT_S_OK;
   }

   /* Write-only STAGING buffers not touched by GPU can rename-rotate async on
    * CPU slots; partial re-maps carry forward the prior slot bytes locally. */
   if (aux && aux->has_desc &&
       aux->desc.Usage == D3D11_USAGE_STAGING &&
       (aux->desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) &&
       !(aux->desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ) &&
       !aux->host_dirty_from_gpu &&
       !npt_d3d11_buffer_get_is_mapped(b) &&
       MapType == D3D11_MAP_WRITE && MapFlags == 0) {
      const uint32_t byte_width = npt_d3d11_buffer_get_byte_width(b);
      const uint32_t prev_slot = npt_d3d11_buffer_get_current_slot(b);
      const uint32_t slot = npt_d3d11_buffer_rotate_slot(b);
      void *dst_ptr = npt_d3d11_buffer_slot_ptr(b, slot);
      if (aux->cpu_written && slot != prev_slot) {
         const void *src_ptr = npt_d3d11_buffer_slot_ptr(b, prev_slot);
         if (src_ptr && dst_ptr)
            memcpy(dst_ptr, src_ptr, byte_width);
      }
      pMappedResource->pData = dst_ptr;
      pMappedResource->RowPitch = byte_width;
      pMappedResource->DepthPitch = byte_width;
      npt_d3d11_buffer_set_last_map_access_flags(b, NPT_MAP_ACCESS_WRITE);
      npt_d3d11_buffer_set_is_mapped(b, true);
      return NPT_S_OK;
   }

   /* Sync round-trip, slot 0. */
   uint64_t context_id = ((struct npt_com_base *)self)->base.id;
   uint64_t buffer_id  = ((struct npt_com_base *)b)->base.id;
   uint32_t sync_access = npt_d3d11_map_to_access_flags(MapType);
   if (aux && MapType == D3D11_MAP_WRITE && !aux->host_dirty_from_gpu && !aux->cpu_written)
      sync_access |= NPT_MAP_ACCESS_SKIP_READBACK;

   uint32_t row_pitch = 0, depth_pitch = 0;
   HRESULT hr = npt_dispatch_resource_map(
      npt_com_self_ring(self), context_id, buffer_id, Subresource,
      sync_access, MapFlags,
      npt_d3d11_buffer_get_map_shmem_res_id(b),
      /*pessimistic_size=*/npt_d3d11_buffer_get_byte_width(b),
      /*mip_height=*/0, /*mip_depth=*/0,
      /*shmem_offset=*/npt_d3d11_buffer_slot_offset(b, 0),
      &row_pitch, &depth_pitch);
   if (NPT_FAILED(hr))
      return hr;

   if (aux) {
      aux->inline_last_write = false;
      if (MapType == D3D11_MAP_WRITE || MapType == D3D11_MAP_READ_WRITE)
         aux->cpu_written = true;
      npt_defer_tracker_sync_epoch(
         &aux->defer_sync,
         atomic_load_explicit(&npt_defer_sync_epoch, memory_order_acquire));
      npt_defer_tracker_on_map(&aux->defer_sync, true);
      npt_defer_pend_list_remove(aux);
   }
   /* access_flags=0 => Unmap reuses sync-MAP map_state. */
   npt_d3d11_buffer_set_current_slot(b, 0);
   pMappedResource->pData = npt_d3d11_buffer_slot_ptr(b, 0);
   pMappedResource->RowPitch = row_pitch;
   pMappedResource->DepthPitch = depth_pitch;
   npt_d3d11_buffer_set_last_map_access_flags(b, 0);
   npt_d3d11_buffer_set_is_mapped(b, true);
   return NPT_S_OK;
}

/*
 * 1D/2D/3D unified.  WRITE_DISCARD/NO_OVERWRITE with a cached
 * RowPitch take the rename-ring fast path (no round-trip; first Map
 * pays the sync cost).  All other paths go through the sync
 * MAP_RESOURCE on slot 0; host RowPitch/DepthPitch are stashed for
 * the next fast-path Map.
 */
static bool
npt_texture_try_deterministic_pitch(DXGI_FORMAT fmt, uint32_t dim,
                                    uint32_t tex_layout,
                                    uint32_t mip_w, uint32_t mip_h,
                                    uint32_t *out_rp, uint32_t *out_dp)
{
   if (tex_layout != 0 || !dim || !mip_w || !mip_h)
      return false;
   /* Matches DXMT GetLinearTextureLayout for block-compressed textures,
    * which does not depend on per-device Metal linear texture alignment. */
   switch ((int)fmt) {
   case DXGI_FORMAT_BC1_TYPELESS:
   case DXGI_FORMAT_BC1_UNORM:
   case DXGI_FORMAT_BC1_UNORM_SRGB:
   case DXGI_FORMAT_BC2_TYPELESS:
   case DXGI_FORMAT_BC2_UNORM:
   case DXGI_FORMAT_BC2_UNORM_SRGB:
   case DXGI_FORMAT_BC3_TYPELESS:
   case DXGI_FORMAT_BC3_UNORM:
   case DXGI_FORMAT_BC3_UNORM_SRGB:
   case DXGI_FORMAT_BC4_TYPELESS:
   case DXGI_FORMAT_BC4_UNORM:
   case DXGI_FORMAT_BC4_SNORM:
   case DXGI_FORMAT_BC5_TYPELESS:
   case DXGI_FORMAT_BC5_UNORM:
   case DXGI_FORMAT_BC5_SNORM:
   case DXGI_FORMAT_BC6H_TYPELESS:
   case DXGI_FORMAT_BC6H_UF16:
   case DXGI_FORMAT_BC6H_SF16:
   case DXGI_FORMAT_BC7_TYPELESS:
   case DXGI_FORMAT_BC7_UNORM:
   case DXGI_FORMAT_BC7_UNORM_SRGB: {
      const uint32_t rp = npt_dxgi_format_row_bytes(fmt, mip_w);
      const uint32_t rows = npt_dxgi_format_subresource_rows(fmt, mip_h);
      if (!rp || !rows)
         return false;
      const uint64_t dp = (uint64_t)rp * rows;
      if (dp > 0xffffffffu)
         return false;
      *out_rp = rp;
      *out_dp = (dim == 1u) ? rp : (uint32_t)dp;
      return true;
   }
   default:
      return false;
   }
}

static HRESULT
ctx_Map_texture(void *self, struct npt_d3d11_texture *t, UINT Subresource,
                D3D11_MAP MapType, UINT MapFlags,
                D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
   if (!npt_d3d11_texture_is_mappable(t))
      return NPT_E_NOTIMPL;
   if (!npt_d3d11_texture_ensure_map_shmem(t))
      return NPT_E_OUTOFMEMORY;

   const uint32_t per_slot    = npt_d3d11_texture_get_slot_size(t);
   const uint32_t shmem_total = npt_d3d11_texture_get_shmem_size(t);
   const uint32_t cached_rp   = npt_d3d11_texture_get_cached_row_pitch(t);
   const uint32_t cached_dp   = npt_d3d11_texture_get_cached_depth_pitch(t);
   const uint32_t cached_sub  = npt_d3d11_texture_get_cached_pitch_subresource(t);
   struct npt_d3d11_texture_aux *taux = npt_d3d11_texture_get_aux(t);
   if (taux)
      taux->readback_flush_pending = false;

   const bool is_mapped = npt_d3d11_texture_get_is_mapped(t);
   const bool is_staging = taux && (taux->usage == D3D11_USAGE_STAGING);
   const bool sub_in_bounds =
      taux && npt_d3d11_texture_subresource_in_bounds(
         Subresource, taux->mip_levels, taux->array_size);
   const bool staging_wo =
      is_staging && sub_in_bounds && !is_mapped &&
      MapType == D3D11_MAP_WRITE && MapFlags == 0 &&
      ((taux->cpu_access_flags & D3D11_CPU_ACCESS_WRITE) != 0) &&
      ((taux->cpu_access_flags & D3D11_CPU_ACCESS_READ) == 0) &&
      !taux->host_dirty_from_gpu;
   const bool staging_fresh_write =
      staging_wo && npt_d3d11_texture_sub_is_fresh(t, Subresource);
   const bool staging_single_reuse =
      staging_wo && !staging_fresh_write &&
      Subresource < 64u &&
      taux->cpu_written_sub_mask == (1ull << Subresource) &&
      taux->last_written_sub == Subresource;
   const bool dynamic_discard_ready =
      !is_staging && sub_in_bounds && !is_mapped &&
      taux && taux->usage == D3D11_USAGE_DYNAMIC &&
      MapType == D3D11_MAP_WRITE_DISCARD && MapFlags == 0;
   const bool dynamic_no_overwrite_ready =
      !is_staging && sub_in_bounds && !is_mapped &&
      (cached_rp != 0) && (cached_sub == Subresource) &&
      MapType == D3D11_MAP_WRITE_NO_OVERWRITE;

   uint32_t mip_w = 0, mip_h = 0, mip_d = 0;
   npt_d3d11_texture_get_mip_dimensions_full(t, Subresource, &mip_w, &mip_h, &mip_d);
   struct npt_device *dev = npt_com_self_device(self);
   const DXGI_FORMAT fmt = npt_d3d11_texture_get_format(t);
   const uint32_t rows = npt_dxgi_format_subresource_rows(fmt, mip_h);
   const uint32_t tex_dim = taux ? (uint32_t)taux->dimension : 0u;
   const uint32_t tex_layout = taux ? (uint32_t)taux->texture_layout : 0u;

   uint32_t learned_rp = 0, learned_dp = 0;
   if (staging_fresh_write || staging_single_reuse || dynamic_discard_ready ||
       dynamic_no_overwrite_ready) {
      if (cached_rp != 0 && cached_sub == Subresource) {
         learned_rp = cached_rp;
         learned_dp = cached_dp;
      } else if (staging_fresh_write || staging_single_reuse || dynamic_discard_ready) {
         if ((dev && tex_dim &&
              npt_device_lookup_staging_pitch(dev, tex_dim, (uint32_t)fmt, tex_layout,
                                              mip_w, mip_h, mip_d,
                                              &learned_rp, &learned_dp)) ||
             npt_texture_try_deterministic_pitch(fmt, tex_dim, tex_layout,
                                                 mip_w, mip_h,
                                                 &learned_rp, &learned_dp)) {
            npt_d3d11_texture_set_cached_pitches(t, Subresource,
                                                 learned_rp, learned_dp);
         }
      }
   }

   if ((staging_fresh_write || staging_single_reuse) && learned_rp) {
      const uint32_t byte_size =
         npt_d3d11_texture_get_subresource_byte_size(t, Subresource, learned_rp);
      const bool slice_tight =
         (mip_d <= 1u) || !learned_dp ||
         ((uint64_t)learned_dp == (uint64_t)learned_rp * rows);
      if (slice_tight && byte_size && byte_size <= per_slot) {
         const uint32_t prev_slot = npt_d3d11_texture_get_current_slot(t);
         npt_d3d11_texture_rotate_slot(t);
         const uint32_t slot = npt_d3d11_texture_get_current_slot(t);
         void *dst_ptr = npt_d3d11_texture_slot_ptr(t, slot);
         if (staging_single_reuse && slot != prev_slot) {
            const void *src_ptr = npt_d3d11_texture_slot_ptr(t, prev_slot);
            if (src_ptr && dst_ptr)
               memcpy(dst_ptr, src_ptr, byte_size);
         }
         pMappedResource->pData = dst_ptr;
         pMappedResource->RowPitch = learned_rp;
         pMappedResource->DepthPitch = learned_dp;
         npt_d3d11_texture_set_mapped_state(t, Subresource, learned_rp, learned_dp,
                                            byte_size, NPT_MAP_ACCESS_WRITE);
         return NPT_S_OK;
      }
   }

   if ((dynamic_discard_ready || dynamic_no_overwrite_ready) && learned_rp) {
      const uint32_t byte_size =
         npt_d3d11_texture_get_subresource_byte_size(t, Subresource, learned_rp);
      if (byte_size && byte_size <= per_slot) {
         if (MapType == D3D11_MAP_WRITE_DISCARD)
            npt_d3d11_texture_rotate_slot(t);
         const uint32_t slot = npt_d3d11_texture_get_current_slot(t);
         pMappedResource->pData = npt_d3d11_texture_slot_ptr(t, slot);
         pMappedResource->RowPitch = learned_rp;
         pMappedResource->DepthPitch = learned_dp;
         npt_d3d11_texture_set_mapped_state(t, Subresource, learned_rp, learned_dp,
                                            byte_size,
                                            npt_d3d11_map_to_access_flags(MapType));
         return NPT_S_OK;
      }
      /* Cached pitch implies a byte_size that overruns one slot
       * (defensive: shouldn't happen for 2D); fall through to sync. */
   }

   /* Sync MAP_RESOURCE on slot 0; host MAP dispatcher reads from
    * offset 0.  Cache the returned pitches for the next fast-path. */
   uint64_t context_id  = ((struct npt_com_base *)self)->base.id;
   uint64_t resource_id = ((struct npt_com_base *)t)->base.id;
   npt_d3d11_texture_set_current_slot(t, 0);

   uint32_t access_flags = npt_d3d11_map_to_access_flags(MapType);
   if (staging_fresh_write)
      access_flags |= NPT_MAP_ACCESS_SKIP_READBACK;

   uint32_t row_pitch = 0, depth_pitch = 0;
   HRESULT hr = npt_dispatch_resource_map(
      npt_com_self_ring(self), context_id, resource_id, Subresource,
      access_flags, MapFlags,
      npt_d3d11_texture_get_map_shmem_res_id(t),
      /*byte_size=*/per_slot,
      rows, mip_d,
      /*shmem_offset=*/npt_d3d11_texture_slot_offset(t, 0),
      &row_pitch, &depth_pitch);
   if (NPT_FAILED(hr))
      return hr;

   /* Bound Unmap memcpy at host_row_pitch * rows * d.  Refuse if the
    * host's RowPitch implies a region larger than per_slot, or one
    * that cannot be sized at all -- silent overrun is worse than a
    * clean failure. */
   const uint32_t byte_size =
      npt_d3d11_texture_get_subresource_byte_size(t, Subresource, row_pitch);
   if (!byte_size || byte_size > per_slot) {
      npt_log("ctx_Map_texture: row_pitch=%u implies %u-byte mapped "
              "region, exceeds per-slot %u (shmem %u) -- refusing",
              row_pitch, byte_size, per_slot, shmem_total);
      memset(pMappedResource, 0, sizeof(*pMappedResource));
      return NPT_E_FAIL;
   }

   if ((is_staging || (taux && taux->usage == D3D11_USAGE_DYNAMIC)) &&
       sub_in_bounds && dev && tex_dim)
      npt_device_record_staging_pitch(dev, tex_dim, (uint32_t)fmt, tex_layout,
                                      mip_w, mip_h, mip_d,
                                      row_pitch, depth_pitch);
   /* RowPitch is stable per (resource, subresource); pitch drift
    * would trip the byte_size > per_slot guard above. */
   npt_d3d11_texture_set_cached_pitches(t, Subresource, row_pitch, depth_pitch);

   pMappedResource->pData = npt_d3d11_texture_shmem_ptr(t);
   pMappedResource->RowPitch = row_pitch;
   pMappedResource->DepthPitch = depth_pitch;
   /* access_flags=0 => Unmap reuses sync-MAP map_state. */
   npt_d3d11_texture_set_mapped_state(t, Subresource, row_pitch, depth_pitch,
                                      byte_size, /*access_flags=*/0);
   return NPT_S_OK;
}

static void
ctx_Unmap_buffer(void *self, struct npt_d3d11_buffer *b, UINT Subresource)
{
   struct npt_d3d11_buffer_aux *baux = npt_d3d11_buffer_get_aux(b);
   if (baux && baux->direct_shm_ptr) {
      npt_d3d11_buffer_set_is_mapped(b, false);
      return;
   }
   struct npt_ring *ring = npt_com_self_ring(self);
   if (baux && baux->inline_mapped) {
      baux->inline_mapped = false;
      npt_d3d11_buffer_set_is_mapped(b, false);
      npt_d3d11_buffer_set_last_map_access_flags(b, 0);
      const uint64_t ctx_id = ((struct npt_com_base *)self)->base.id;
      struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
      if (c && npt_defer_ctx_is_immediate(self, c)) {
         npt_inline_pend_list_add(baux, ring, ctx_id);
      } else {
         (void)npt_dispatch_resource_inline_write(
            ring,
            ctx_id,
            ((struct npt_com_base *)b)->base.id,
            Subresource, baux->inline_buf, baux->byte_width,
            NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD);
      }
      baux->inline_last_write = true;
      baux->cpu_written = true;
      return;
   }

   const uint32_t slot = npt_d3d11_buffer_get_current_slot(b);
   const uint32_t access_flags =
      npt_d3d11_buffer_get_last_map_access_flags(b);

   if (access_flags && npt_defer_buffer(self, b)) {
      npt_defer_tracker_on_unmap(&baux->defer_sync, (access_flags & NPT_MAP_ACCESS_DISCARD) != 0);
      npt_defer_pend_list_add(baux);
      npt_d3d11_buffer_set_is_mapped(b, false);
      npt_d3d11_buffer_set_last_map_access_flags(b, 0);
      return;
   }

   uint32_t seqno = 0;
   npt_dispatch_resource_unmap_seqno(ring,
      ((struct npt_com_base *)self)->base.id,
      ((struct npt_com_base *)b)->base.id,
      Subresource,
      npt_d3d11_buffer_get_slot_shmem_res_id(b, slot),
      npt_d3d11_buffer_get_byte_width(b),
      npt_d3d11_buffer_slot_offset(b, slot),
      access_flags,
      &seqno);

   /* Sync Maps land on slot 0 and don't need rename-ring tracking. */
   if (access_flags)
      npt_d3d11_buffer_mark_slot_submitted(b, slot, seqno, ring);

   if ((access_flags & NPT_MAP_ACCESS_WRITE) || !access_flags) {
      struct npt_d3d11_buffer_aux *baux = npt_d3d11_buffer_get_aux(b);
      if (baux)
         baux->cpu_written = true;
   }
   npt_d3d11_buffer_set_is_mapped(b, false);
   npt_d3d11_buffer_set_last_map_access_flags(b, 0);
}

static void
ctx_Unmap_texture(void *self, struct npt_d3d11_texture *t)
{
   struct npt_ring *ring = npt_com_self_ring(self);
   const uint32_t access_flags = npt_d3d11_texture_get_last_map_access_flags(t);
   const uint32_t slot = npt_d3d11_texture_get_current_slot(t);

   uint32_t seqno = 0;
   if (access_flags) {
      const uint32_t sub = npt_d3d11_texture_get_last_map_subresource(t);
      const uint32_t rp = npt_d3d11_texture_get_last_map_row_pitch(t);
      const uint32_t dp = npt_d3d11_texture_get_last_map_depth_pitch(t);
      uint32_t mip_h = 0, mip_d = 0;
      npt_d3d11_texture_get_mip_dimensions(t, sub, &mip_h, &mip_d);
      const uint32_t rows = npt_dxgi_format_subresource_rows(
         npt_d3d11_texture_get_format(t), mip_h);
      if (rp && rows) {
         const uint64_t pitch_meta = (uint64_t)rp | ((uint64_t)dp << 32);
         const uint64_t dim_meta = (uint64_t)rows | ((uint64_t)mip_d << 32);
         npt_dispatch_resource_unmap_range_seqno(ring,
            ((struct npt_com_base *)self)->base.id,
            ((struct npt_com_base *)t)->base.id,
            sub,
            npt_d3d11_texture_get_slot_shmem_res_id(t, slot),
            npt_d3d11_texture_get_last_map_byte_size(t),
            /*shmem_offset=*/npt_d3d11_texture_slot_offset(t, slot),
            access_flags | NPT_MAP_ACCESS_TEXTURE_PITCH,
            pitch_meta, dim_meta, &seqno);
      } else {
         npt_dispatch_resource_unmap_seqno(ring,
            ((struct npt_com_base *)self)->base.id,
            ((struct npt_com_base *)t)->base.id,
            sub,
            npt_d3d11_texture_get_slot_shmem_res_id(t, slot),
            npt_d3d11_texture_get_last_map_byte_size(t),
            /*shmem_offset=*/npt_d3d11_texture_slot_offset(t, slot),
            access_flags,
            &seqno);
      }
      npt_d3d11_texture_mark_slot_submitted(t, slot, seqno, ring);
   } else {
      npt_dispatch_resource_unmap(ring,
         ((struct npt_com_base *)self)->base.id,
         ((struct npt_com_base *)t)->base.id,
         npt_d3d11_texture_get_last_map_subresource(t),
         npt_d3d11_texture_get_slot_shmem_res_id(t, slot),
         npt_d3d11_texture_get_last_map_byte_size(t),
         /*shmem_offset=*/npt_d3d11_texture_slot_offset(t, slot),
         /*access_flags=*/0);
   }

   if ((access_flags & NPT_MAP_ACCESS_WRITE) || !access_flags)
      npt_d3d11_texture_mark_sub_written(
         t, npt_d3d11_texture_get_last_map_subresource(t));
   npt_d3d11_texture_clear_mapped_state(t);
}

/*
 * Obelisk: a copy whose source texture is still mapped. Rocket League (Scaleform glyph cache) maps a staging texture
 * with D3D11_MAP_WRITE, writes glyphs, copies it to the glyph texture and maps it again, without an Unmap in between.
 * On Windows the copy reads the staging memory the game just wrote. Here the written bytes only live in the guest
 * map slot until an Unmap ships them, so the copy read stale host contents and glyphs went missing. Ship the slot to
 * the host before the copy, and keep the game's mapping valid: later writes go out with the next flush or Unmap
 * (the rename-replay path: host Map + memcpy + Unmap).
 */
static void
ctx_flush_mapped_source(void *self, ID3D11Resource *src)
{
   /* NPT_FLUSH_MAPPED_COPY=0 turns this off (A/B tests). The main menu freeze first blamed on it (runs
    * 20261003T014348 to 022545) was a lost unlock in nptunix.so, fixed in LKD (mm/watch.c retry bound). */
   static int enabled = -1;
   if (enabled < 0) {
      const char *e = getenv("NPT_FLUSH_MAPPED_COPY");
      enabled = !(e && e[0] == '0');
   }
   if (!enabled)
      return;
   struct npt_d3d11_buffer *raw_b = npt_d3d11_buffer_cast(src);
   if (raw_b) {
      struct npt_d3d11_buffer_aux *baux = npt_d3d11_buffer_get_aux(raw_b);
      if (baux && baux->inline_mapped && baux->inline_buf) {
         (void)npt_dispatch_resource_inline_write(
            npt_com_self_ring(self),
            ((struct npt_com_base *)self)->base.id,
            ((struct npt_com_base *)raw_b)->base.id,
            0u, baux->inline_buf, baux->byte_width,
            NPT_MAP_ACCESS_WRITE | NPT_MAP_ACCESS_DISCARD);
      } else {
         npt_inline_flush_buffer(self, raw_b);
      }
   }
   struct npt_d3d11_buffer *b = npt_defer_pending(raw_b);
   if (b) {
      struct npt_defer_batch batch;
      batch.self = self;
      batch.count = 0;
      batch.immediate = true;
      npt_defer_ship_all(&batch, b);
   }
   struct npt_d3d11_texture *t = npt_d3d11_texture_cast(src);
   if (!t || !npt_d3d11_texture_get_is_mapped(t))
      return;
   const uint32_t sub = npt_d3d11_texture_get_last_map_subresource(t);
   const uint32_t bytes = npt_d3d11_texture_get_last_map_byte_size(t);
   const uint32_t flags = npt_d3d11_texture_get_last_map_access_flags(t);
   const uint32_t pitch = npt_d3d11_texture_get_last_map_row_pitch(t)
      ? npt_d3d11_texture_get_last_map_row_pitch(t)
      : npt_d3d11_texture_get_cached_row_pitch(t);
   const uint32_t dpitch = npt_d3d11_texture_get_last_map_depth_pitch(t)
      ? npt_d3d11_texture_get_last_map_depth_pitch(t)
      : npt_d3d11_texture_get_cached_depth_pitch(t);
   static unsigned n;
   if (n++ < 5)
      npt_log("copy from mapped texture %p (sub %u, %u bytes, flags 0x%x): flushing the map slot first", src, sub,
              bytes, flags);
   ctx_Unmap_texture(self, t);
   npt_d3d11_texture_set_mapped_state(t, sub, pitch, dpitch, bytes, flags ? flags : NPT_MAP_ACCESS_WRITE);
}

static void
ctx_maybe_flush_readback(void *self, ID3D11Resource *dst, ID3D11Resource *src)
{
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (c && !npt_defer_ctx_is_immediate(self, c))
      return;

   struct npt_d3d11_texture *src_tex = npt_d3d11_texture_cast(src);
   if (src_tex) {
      const struct npt_d3d11_texture_aux *saux = npt_d3d11_texture_get_aux_const(src_tex);
      if (saux && saux->usage == D3D11_USAGE_STAGING)
         return;
   }
   struct npt_d3d11_buffer *src_buf = npt_d3d11_buffer_cast(src);
   if (src_buf) {
      const struct npt_d3d11_buffer_aux *sbaux = npt_d3d11_buffer_get_aux(src_buf);
      if (sbaux && sbaux->has_desc && sbaux->desc.Usage == D3D11_USAGE_STAGING)
         return;
   }

   bool need_flush = false;
   struct npt_d3d11_texture *dst_tex = npt_d3d11_texture_cast(dst);
   if (dst_tex) {
      struct npt_d3d11_texture_aux *daux = npt_d3d11_texture_get_aux(dst_tex);
      if (daux && daux->usage == D3D11_USAGE_STAGING &&
          (daux->cpu_access_flags & D3D11_CPU_ACCESS_READ) &&
          !daux->readback_flush_pending) {
         daux->readback_flush_pending = true;
         need_flush = true;
      }
   } else {
      struct npt_d3d11_buffer *dst_buf = npt_d3d11_buffer_cast(dst);
      if (dst_buf) {
         struct npt_d3d11_buffer_aux *dbaux = npt_d3d11_buffer_get_aux(dst_buf);
         if (dbaux && dbaux->has_desc &&
             dbaux->desc.Usage == D3D11_USAGE_STAGING &&
             (dbaux->desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ) &&
             !dbaux->readback_flush_pending) {
            dbaux->readback_flush_pending = true;
            need_flush = true;
         }
      }
   }
   if (need_flush)
      npt_id3d11devicecontext_default_Flush(self);
}

static void NPT_STDMETHODCALLTYPE
ctx_CopySubresourceRegion_override(void *self, ID3D11Resource *pDstResource, UINT DstSubresource, UINT DstX,
                                   UINT DstY, UINT DstZ, ID3D11Resource *pSrcResource, UINT SrcSubresource,
                                   const D3D11_BOX *pSrcBox)
{
   if (npt_trace_staging_enabled() &&
       (npt_trace_staging_interesting(pSrcResource) || npt_trace_staging_interesting(pDstResource)) &&
       npt_trace_staging_take()) {
      char a[64], b[64];
      npt_log("stg: ctx %p CSR dst %s sub %u at %u,%u <- src %s sub %u box %s %u,%u-%u,%u", self,
              npt_trace_res(pDstResource, a, sizeof a), DstSubresource, DstX, DstY, npt_trace_res(pSrcResource, b, sizeof b),
              SrcSubresource, pSrcBox ? "yes" : "no", pSrcBox ? pSrcBox->left : 0, pSrcBox ? pSrcBox->top : 0,
              pSrcBox ? pSrcBox->right : 0, pSrcBox ? pSrcBox->bottom : 0);
   }
   ctx_flush_mapped_source(self, pSrcResource);
   ctx_flush_mapped_source(self, pDstResource);
   npt_defer_invalidate_dst_buffer(self, pDstResource);
   { struct npt_d3d11_texture *dst_tex = npt_d3d11_texture_cast(pDstResource);
     if (dst_tex) npt_d3d11_texture_mark_host_dirty(dst_tex); }
   npt_id3d11devicecontext_default_CopySubresourceRegion(self, pDstResource, DstSubresource, DstX, DstY, DstZ,
                                                         pSrcResource, SrcSubresource, pSrcBox);
   ctx_maybe_flush_readback(self, pDstResource, pSrcResource);
}

static void NPT_STDMETHODCALLTYPE
ctx_CopySubresourceRegion1_override(void *self, ID3D11Resource *pDstResource, UINT DstSubresource, UINT DstX,
                                    UINT DstY, UINT DstZ, ID3D11Resource *pSrcResource, UINT SrcSubresource,
                                    const D3D11_BOX *pSrcBox, UINT CopyFlags)
{
   ctx_flush_mapped_source(self, pSrcResource);
   ctx_flush_mapped_source(self, pDstResource);
   npt_defer_invalidate_dst_buffer(self, pDstResource);
   { struct npt_d3d11_texture *dst_tex = npt_d3d11_texture_cast(pDstResource);
     if (dst_tex) npt_d3d11_texture_mark_host_dirty(dst_tex); }
   npt_id3d11devicecontext1_default_CopySubresourceRegion1(self, pDstResource, DstSubresource, DstX, DstY, DstZ,
                                                           pSrcResource, SrcSubresource, pSrcBox, CopyFlags);
   ctx_maybe_flush_readback(self, pDstResource, pSrcResource);
}

static void NPT_STDMETHODCALLTYPE
ctx_CopyResource_override(void *self, ID3D11Resource *pDstResource, ID3D11Resource *pSrcResource)
{
   if (npt_trace_staging_enabled() &&
       (npt_trace_staging_interesting(pSrcResource) || npt_trace_staging_interesting(pDstResource)) &&
       npt_trace_staging_take()) {
      char a[64], b[64];
      npt_log("stg: ctx %p CR dst %s <- src %s", self, npt_trace_res(pDstResource, a, sizeof a),
              npt_trace_res(pSrcResource, b, sizeof b));
   }
   ctx_flush_mapped_source(self, pSrcResource);
   ctx_flush_mapped_source(self, pDstResource);
   npt_defer_invalidate_dst_buffer(self, pDstResource);
   { struct npt_d3d11_texture *dst_tex = npt_d3d11_texture_cast(pDstResource);
     if (dst_tex) npt_d3d11_texture_mark_host_dirty(dst_tex); }
   npt_id3d11devicecontext_default_CopyResource(self, pDstResource, pSrcResource);
   ctx_maybe_flush_readback(self, pDstResource, pSrcResource);
}

static void NPT_STDMETHODCALLTYPE
ctx_ResolveSubresource_override(void *self, ID3D11Resource *pDstResource, UINT DstSubresource,
                                ID3D11Resource *pSrcResource, UINT SrcSubresource, DXGI_FORMAT Format)
{
   struct npt_d3d11_texture *dst_tex = npt_d3d11_texture_cast(pDstResource);
   if (dst_tex)
      npt_d3d11_texture_mark_host_dirty(dst_tex);
   npt_id3d11devicecontext_default_ResolveSubresource(self, pDstResource, DstSubresource,
                                                      pSrcResource, SrcSubresource, Format);
}

static void NPT_STDMETHODCALLTYPE
ctx_IASetInputLayout_override(void *self, ID3D11InputLayout *pInputLayout)
{
   const bool multi_imm =
      unlikely(atomic_load_explicit(&npt_imm_ctx_count, memory_order_acquire) > 1u);
   struct npt_d3d11_context_aux *sc = !multi_imm ? npt_shadow_ensure_owner(self) : NULL;
   const uint64_t il_id = pInputLayout ? npt_com_self_id(pInputLayout) : 0ull;
   if (sc && sc->shadow.ia_il_id == il_id)
      return;

   struct npt_d3d11_context_aux *c = npt_defer_enabled() ? npt_defer_ctx_get(self) : NULL;
   if (c && npt_defer_ctx_is_immediate(self, c)) {
      bool il_known = false;
      bool has_inst = true;
      uint32_t inst_slots = ~0u;
      uint32_t vert_slots = ~0u;
      if (!pInputLayout) {
         il_known = true;
         has_inst = false;
         inst_slots = 0;
         vert_slots = 0;
      } else {
         struct npt_d3d11_input_layout_aux *la =
            npt_com_family_aux(pInputLayout, npt_input_layout_aux_destroy);
         if (la && la->known) {
            il_known = true;
            has_inst = la->has_instanced_elements;
            inst_slots = la->instanced_slots;
            vert_slots = la->per_vertex_slots;
         }
      }
      if (multi_imm)
         npt_ctx_state_take();
      npt_ia_lock(c);
      if (multi_imm)
         npt_defer_ia_note_writer(&npt_defer_ia_tracker, c->dev, c->d3d11_dev_id,
                                  c, &c->ia_bindings_unknown);
      c->il_known = il_known;
      c->has_instanced_elements = has_inst;
      c->instanced_slots = inst_slots;
      c->per_vertex_slots = vert_slots;
      npt_ia_unlock(c);
      if (multi_imm)
         npt_ctx_state_give();
   }
   if (sc)
      sc->shadow.ia_il_id = il_id;
   npt_id3d11devicecontext_default_IASetInputLayout(self, pInputLayout);
}

static void NPT_STDMETHODCALLTYPE
ctx_IASetVertexBuffers_override(void *self, UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppVertexBuffers,
                                const UINT *pStrides, const UINT *pOffsets)
{
   const bool multi_imm =
      unlikely(atomic_load_explicit(&npt_imm_ctx_count, memory_order_acquire) > 1u);
   struct npt_d3d11_context_aux *sc = !multi_imm ? npt_shadow_ensure_owner(self) : NULL;
   UINT emit_start = StartSlot;
   UINT emit_num = NumBuffers;
   UINT first = 0;
   if (sc) {
      if (NumBuffers == 0)
         return;
      if (StartSlot < NPT_DEFER_VB_SLOTS &&
          (uint64_t)StartSlot + NumBuffers <= NPT_DEFER_VB_SLOTS) {
         first = NumBuffers;
         UINT last = 0;
         for (UINT i = 0; i < NumBuffers; i++) {
            const uint64_t id = (ppVertexBuffers && ppVertexBuffers[i])
               ? npt_com_self_id(ppVertexBuffers[i]) : 0ull;
            const UINT st = pStrides ? pStrides[i] : 0u;
            const UINT off = pOffsets ? pOffsets[i] : 0u;
            const UINT slot = StartSlot + i;
            if (sc->shadow.ia_vb_id[slot] != id ||
                sc->shadow.ia_vb_stride[slot] != st ||
                sc->shadow.ia_vb_off[slot] != off) {
               if (first == NumBuffers)
                  first = i;
               last = i + 1u;
               sc->shadow.ia_vb_id[slot] = id;
               sc->shadow.ia_vb_stride[slot] = st;
               sc->shadow.ia_vb_off[slot] = off;
            }
         }
         if (first == NumBuffers)
            return;
         emit_start = StartSlot + first;
         emit_num = last - first;
      } else if (StartSlot < NPT_DEFER_VB_SLOTS) {
         const UINT clr = NPT_DEFER_VB_SLOTS - StartSlot;
         memset(&sc->shadow.ia_vb_id[StartSlot], 0xff,
                (size_t)clr * sizeof(sc->shadow.ia_vb_id[0]));
      }
   }

   struct npt_d3d11_context_aux *c = npt_defer_enabled() ? npt_defer_ctx_get(self) : NULL;
   if (c && npt_defer_ctx_is_immediate(self, c)) {
      struct npt_d3d11_buffer *bufs[NPT_DEFER_VB_SLOTS];
      UINT strides[NPT_DEFER_VB_SLOTS];
      UINT offsets[NPT_DEFER_VB_SLOTS];
      UINT n = 0;
      if (emit_start < NPT_DEFER_VB_SLOTS) {
         UINT avail = NPT_DEFER_VB_SLOTS - emit_start;
         n = emit_num < avail ? emit_num : avail;
         for (UINT i = 0; i < n; i++) {
            const UINT src_i = first + i;
            bufs[i] = ppVertexBuffers ? npt_d3d11_buffer_cast(ppVertexBuffers[src_i]) : NULL;
            if (bufs[i]) {
               struct npt_d3d11_buffer_aux *baux = npt_d3d11_buffer_get_aux(bufs[i]);
               if (baux && !atomic_load_explicit(&baux->ia_bound_ever, memory_order_relaxed))
                  atomic_store_explicit(&baux->ia_bound_ever, true, memory_order_release);
            }
            strides[i] = pStrides ? pStrides[src_i] : 0;
            offsets[i] = pOffsets ? pOffsets[src_i] : 0;
         }
      }
      if (multi_imm)
         npt_ctx_state_take();
      npt_ia_lock(c);
      if (multi_imm)
         npt_defer_ia_note_writer(&npt_defer_ia_tracker, c->dev, c->d3d11_dev_id,
                                  c, &c->ia_bindings_unknown);
      for (UINT i = 0; i < n; i++) {
         npt_defer_bind_vertex(c, emit_start + i, bufs[i]);
         c->vb_stride[emit_start + i] = strides[i];
         c->vb_offset[emit_start + i] = offsets[i];
      }
      npt_ia_unlock(c);
      if (multi_imm)
         npt_ctx_state_give();
   }
   npt_id3d11devicecontext_default_IASetVertexBuffers(
      self, emit_start, emit_num,
      ppVertexBuffers ? ppVertexBuffers + first : NULL,
      pStrides ? pStrides + first : NULL,
      pOffsets ? pOffsets + first : NULL);
}

static void NPT_STDMETHODCALLTYPE
ctx_IASetIndexBuffer_override(void *self, ID3D11Buffer *pIndexBuffer, DXGI_FORMAT Format, UINT Offset)
{
   const bool multi_imm =
      unlikely(atomic_load_explicit(&npt_imm_ctx_count, memory_order_acquire) > 1u);
   struct npt_d3d11_context_aux *sc = !multi_imm ? npt_shadow_ensure_owner(self) : NULL;
   const uint64_t ib_id = pIndexBuffer ? npt_com_self_id(pIndexBuffer) : 0ull;
   if (sc && sc->shadow.ia_ib_id == ib_id &&
       sc->shadow.ia_ib_fmt == Format && sc->shadow.ia_ib_off == Offset)
      return;

   struct npt_d3d11_context_aux *c = npt_defer_enabled() ? npt_defer_ctx_get(self) : NULL;
   if (c && npt_defer_ctx_is_immediate(self, c)) {
      struct npt_d3d11_buffer *ib = npt_d3d11_buffer_cast(pIndexBuffer);
      if (ib) {
         struct npt_d3d11_buffer_aux *baux = npt_d3d11_buffer_get_aux(ib);
         if (baux && !atomic_load_explicit(&baux->ia_bound_ever, memory_order_relaxed))
            atomic_store_explicit(&baux->ia_bound_ever, true, memory_order_release);
      }
      if (multi_imm)
         npt_ctx_state_take();
      npt_ia_lock(c);
      if (multi_imm)
         npt_defer_ia_note_writer(&npt_defer_ia_tracker, c->dev, c->d3d11_dev_id,
                                  c, &c->ia_bindings_unknown);
      c->ib = ib;
      c->ib_format = Format;
      c->ib_offset = Offset;
      npt_ia_unlock(c);
      if (multi_imm)
         npt_ctx_state_give();
   }
   if (sc) {
      sc->shadow.ia_ib_id = ib_id;
      sc->shadow.ia_ib_fmt = Format;
      sc->shadow.ia_ib_off = Offset;
   }
   npt_id3d11devicecontext_default_IASetIndexBuffer(self, pIndexBuffer, Format, Offset);
}

static void NPT_STDMETHODCALLTYPE
ctx_ClearState_override(void *self)
{
   npt_defer_reset_bindings(self, true, false);
   npt_ctx_record_cleared(self);
   {
      struct npt_d3d11_context_aux *sc = npt_defer_ctx_get(self);
      if (sc && npt_defer_ctx_is_immediate(self, sc))
         npt_shadow_invalidate_all(sc);
   }
   npt_id3d11devicecontext_default_ClearState(self);
}

static void NPT_STDMETHODCALLTYPE
ctx_Draw_override(void *self, UINT VertexCount, UINT StartVertexLocation)
{
   npt_defer_before_draw(self, false, VertexCount, StartVertexLocation, 0, 1, 0, true);
   npt_id3d11devicecontext_default_Draw(self, VertexCount, StartVertexLocation);
}

static void NPT_STDMETHODCALLTYPE
ctx_DrawIndexed_override(void *self, UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation)
{
   npt_defer_before_draw(self, true, IndexCount, StartIndexLocation, BaseVertexLocation, 1, 0, true);
   npt_id3d11devicecontext_default_DrawIndexed(self, IndexCount, StartIndexLocation, BaseVertexLocation);
}

static void NPT_STDMETHODCALLTYPE
ctx_DrawInstanced_override(void *self, UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation,
                           UINT StartInstanceLocation)
{
   npt_defer_before_draw(self, false, VertexCountPerInstance, StartVertexLocation, 0,
                         InstanceCount, StartInstanceLocation, true);
   npt_id3d11devicecontext_default_DrawInstanced(self, VertexCountPerInstance, InstanceCount, StartVertexLocation,
                                                 StartInstanceLocation);
}

static void NPT_STDMETHODCALLTYPE
ctx_DrawIndexedInstanced_override(void *self, UINT IndexCountPerInstance, UINT InstanceCount,
                                  UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation)
{
   npt_defer_before_draw(self, true, IndexCountPerInstance, StartIndexLocation, BaseVertexLocation,
                         InstanceCount, StartInstanceLocation, true);
   npt_id3d11devicecontext_default_DrawIndexedInstanced(self, IndexCountPerInstance, InstanceCount,
                                                        StartIndexLocation, BaseVertexLocation,
                                                        StartInstanceLocation);
}

static void NPT_STDMETHODCALLTYPE
ctx_DrawAuto_override(void *self)
{
   npt_defer_before_draw(self, false, 0, 0, 0, 1, 0, false);
   npt_id3d11devicecontext_default_DrawAuto(self);
}

static void NPT_STDMETHODCALLTYPE
ctx_DrawIndexedInstancedIndirect_override(void *self, ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs)
{
   npt_defer_before_draw(self, true, 0, 0, 0, 1, 0, false);
   npt_id3d11devicecontext_default_DrawIndexedInstancedIndirect(self, pBufferForArgs, AlignedByteOffsetForArgs);
}

static void NPT_STDMETHODCALLTYPE
ctx_DrawInstancedIndirect_override(void *self, ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs)
{
   npt_defer_before_draw(self, false, 0, 0, 0, 1, 0, false);
   npt_id3d11devicecontext_default_DrawInstancedIndirect(self, pBufferForArgs, AlignedByteOffsetForArgs);
}

/* Resources without a wrapper fall through to E_NOTIMPL / no-op. */
static HRESULT NPT_STDMETHODCALLTYPE
ctx_Map_override(void *self, ID3D11Resource *pResource, UINT Subresource,
                 D3D11_MAP MapType, UINT MapFlags,
                 D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
   if (!pResource || !pMappedResource)
      return NPT_E_INVALIDARG;

   struct npt_d3d11_buffer *b = npt_d3d11_buffer_cast(pResource);
   if (b)
      return ctx_Map_buffer(self, b, Subresource, MapType, MapFlags,
                            pMappedResource);

   struct npt_d3d11_texture *t = npt_d3d11_texture_cast(pResource);
   if (t) {
      const bool trace = npt_trace_staging_enabled();
      const int was_mapped = trace ? npt_d3d11_texture_get_is_mapped(t) : 0;
      HRESULT hr = ctx_Map_texture(self, t, Subresource, MapType, MapFlags, pMappedResource);
      if (trace && npt_trace_staging_interesting(pResource) && npt_trace_staging_take())
         npt_log("stg: ctx %p Map tex %p(u%u) sub %u type %u flags 0x%x was_mapped %d -> 0x%x data %p pitch %u", self,
                 pResource, npt_d3d11_texture_get_usage(t), Subresource, (unsigned)MapType, MapFlags, was_mapped,
                 (unsigned)hr, pMappedResource->pData, pMappedResource->RowPitch);
      return hr;
   }

   return NPT_E_NOTIMPL;
}

static void NPT_STDMETHODCALLTYPE
ctx_Unmap_override(void *self, ID3D11Resource *pResource, UINT Subresource)
{
   if (!pResource) return;

   struct npt_d3d11_buffer *b = npt_d3d11_buffer_cast(pResource);
   if (b) {
      if (npt_d3d11_buffer_get_is_mapped(b))
         ctx_Unmap_buffer(self, b, Subresource);
      return;
   }

   struct npt_d3d11_texture *t = npt_d3d11_texture_cast(pResource);
   if (t && npt_trace_staging_enabled() && npt_trace_staging_take())
      npt_log("stg: ctx %p Unmap tex %p(u%u m%d) sub %u", self, pResource, npt_d3d11_texture_get_usage(t),
              npt_d3d11_texture_get_is_mapped(t), Subresource);
   if (t && npt_d3d11_texture_get_is_mapped(t))
      ctx_Unmap_texture(self, t);
}

/*
 * The generator skips UpdateSubresource (pSrcData is unsized);
 * route through RESOURCE_UPDATE.  Box sizing per resource:
 *   buffer:    pDstBox ? (right-left) : ByteWidth
 *   tex1d:     pDstBox ? (right-left)*bpp : width*bpp
 *   tex2d:     SrcRowPitch * rows_of_memory(height_box)
 *   tex3d:     SrcDepthPitch * depth_box
 */
static void NPT_STDMETHODCALLTYPE
ctx_UpdateSubresource_override(void *self, ID3D11Resource *pDstResource,
                               UINT DstSubresource, const D3D11_BOX *pDstBox,
                               const void *pSrcData, UINT SrcRowPitch,
                               UINT SrcDepthPitch)
{
   if (!pDstResource || !pSrcData)
      return;
   if (npt_trace_staging_enabled()) {
      struct npt_d3d11_texture *tt = npt_d3d11_texture_cast(pDstResource);
      const struct npt_d3d11_texture_aux *ax = tt ? npt_d3d11_texture_get_aux_const(tt) : NULL;
      if (ax && (pDstBox || ax->bytes_per_pixel == 1) && npt_trace_staging_take()) {
         /* rows x row bytes actually covered, and how many of those source bytes are non-zero */
         const uint32_t w = pDstBox ? pDstBox->right - pDstBox->left : ax->width;
         const uint32_t h = pDstBox ? pDstBox->bottom - pDstBox->top : ax->height;
         uint64_t nz = 0;
         for (uint32_t y = 0; y < h && y < 4096; y++)
            for (uint32_t x = 0; x < w * ax->bytes_per_pixel && x < 16384; x++)
               nz += ((const uint8_t *)pSrcData)[(size_t)y * SrcRowPitch + x] != 0;
         npt_log("stg: ctx %p UpdateSubresource dst tex %p %ux%u fmt %u u%u sub %u box %s %u,%u-%u,%u pitch %u src %p "
                 "nonzero %llu", self, pDstResource, ax->width, ax->height, (unsigned)ax->format, ax->usage,
                 DstSubresource, pDstBox ? "yes" : "no", pDstBox ? pDstBox->left : 0, pDstBox ? pDstBox->top : 0,
                 pDstBox ? pDstBox->right : 0, pDstBox ? pDstBox->bottom : 0, SrcRowPitch, pSrcData,
                 (unsigned long long)nz);
      }
   }

   /* MSDN: an empty box -- top >= bottom, left >= right, or
    * front >= back -- is a no-op.  Return before the unsigned box
    * extents below wrap. */
   if (pDstBox && (pDstBox->left >= pDstBox->right ||
                   pDstBox->top >= pDstBox->bottom ||
                   pDstBox->front >= pDstBox->back))
      return;

   struct npt_device *dev = npt_com_self_device(self);
   if (!dev)
      return;

   uint64_t resource_id = ((struct npt_com_base *)pDstResource)->base.id;
   uint64_t byte_size = 0;   /* ring reservation; what the host may consume */
   uint64_t copy_size = 0;   /* what D3D guarantees readable at pSrcData */

   npt_defer_invalidate_dst_buffer(self, pDstResource);
   struct npt_d3d11_buffer *b = npt_d3d11_buffer_cast(pDstResource);
   if (b) {
      byte_size = pDstBox ? (pDstBox->right - pDstBox->left)
                          : npt_d3d11_buffer_get_byte_width(b);
      copy_size = byte_size;
   } else {
      struct npt_d3d11_texture *t = npt_d3d11_texture_cast(pDstResource);
      if (t) {
         npt_d3d11_texture_mark_host_dirty(t);
         if (pDstBox) {
            /* Dimension from aux: depth>1 => 3D, height>1 => 2D, else 1D. */
            uint32_t tex_h = 0, tex_d = 0;
            npt_d3d11_texture_get_mip_dimensions(t, DstSubresource,
                                                 &tex_h, &tex_d);
            const uint32_t box_w = pDstBox->right  - pDstBox->left;
            const uint32_t box_h = pDstBox->bottom - pDstBox->top;
            const uint32_t box_d = pDstBox->back   - pDstBox->front;
            /* Box bounds are texels; SrcRowPitch spans a row of memory,
             * which under block compression is four texel rows.  The
             * reservation charges the full pitch for every row, but the
             * copy stops at the D3D-guaranteed source extent,
             *   (rows-1)*RowPitch + RowSizeInBytes
             * per slice (dwm's section bitmaps end exactly at a page
             * edge -> AV in the ring copy past that extent). */
            const DXGI_FORMAT fmt = npt_d3d11_texture_get_format(t);
            uint32_t rows = npt_dxgi_format_block_rows(fmt, box_h);
            bool planar = false;
            if (pDstBox->top == 0 && box_h == tex_h) {
               /* A full-height box covers the chroma plane(s) that the
                * planar formats store after the luma rows; a partial
                * box has no documented planar footprint and stays
                * luma-only. */
               const uint32_t sub_rows =
                  npt_dxgi_format_subresource_rows(fmt, box_h);
               planar = sub_rows != rows;
               rows = sub_rows;
            }
            const uint32_t last_row = npt_dxgi_format_row_bytes(fmt, box_w);
            /* MSDN sizes planar transfers by the full pitch of every
             * row, chroma included; no final-row discount there. */
            const bool tight = last_row && !planar;
            if (tex_d > 1) {
               const uint64_t strides =
                  (uint64_t)SrcDepthPitch * (box_d - 1u);
               byte_size = strides + (uint64_t)SrcRowPitch * rows;
               copy_size = tight
                  ? strides + (uint64_t)SrcRowPitch * (rows - 1u) + last_row
                  : byte_size;
            } else if (tex_h > 1) {
               byte_size = (uint64_t)SrcRowPitch * rows;
               copy_size = tight
                  ? (uint64_t)SrcRowPitch * (rows - 1u) + last_row
                  : byte_size;
            } else {
               /* 1D: SrcRowPitch is meaningless; one tight row. */
               byte_size = last_row;
               copy_size = last_row;
            }
            if (copy_size > byte_size)
               copy_size = byte_size;
         } else {
            uint32_t copy32 = 0;
            byte_size = npt_d3d11_texture_get_subresource_update_sizes(
               t, DstSubresource, SrcRowPitch, SrcDepthPitch, &copy32);
            copy_size = copy32;
         }
      }
   }

   if (!byte_size || !copy_size) {
      npt_log("ctx_UpdateSubresource: unsupported resource type "
              "(resource=%p sub=%u row=%u depth=%u) -- dropping update",
              pDstResource, DstSubresource, SrcRowPitch, SrcDepthPitch);
      return;
   }

   /* npt_dispatch_resource_update logs and drops an update over
    * NPT_MAX_RESOURCE_UPDATE_BYTES before it reaches the ring. */
   if (npt_dispatch_resource_update(npt_device_method_ring(dev), resource_id,
                                    DstSubresource, SrcRowPitch,
                                    SrcDepthPitch, pDstBox,
                                    pSrcData, byte_size, copy_size) &&
       b && !pDstBox && byte_size == npt_d3d11_buffer_get_byte_width(b)) {
      npt_d3d11_buffer_build_static_ib(b, pSrcData, (uint32_t)byte_size);
   }
}

/*
 * Query feedback: each query has a 128-B shmem slot.  Begin clears
 * the flag and bumps a version; the host's poll writes [result,
 * version, flag=1] when GetData is ready; guest GetData reads
 * locally.
 */

static struct npt_query_feedback_slot *
ctx_query_slot(struct npt_d3d11_query_aux *aux)
{
   if (!aux || !aux->base.fb_shmem)
      return NULL;
   return (struct npt_query_feedback_slot *)
      ((uint8_t *)aux->base.fb_shmem->mmap_ptr + aux->base.fb_offset);
}

/* A query whose result has not reached its slot this long after End asks
 * the host instead: an End on a deferred context, which the host does not
 * poll, or a registration the host refused. */
#define NPT_QUERY_LOCAL_WAIT_NS (50ull * 1000 * 1000)

static void NPT_STDMETHODCALLTYPE
ctx_End_override(void *self, ID3D11Asynchronous *pAsync)
{
   struct npt_d3d11_query_aux *aux = npt_d3d11_query_aux_cast(pAsync);
   if (aux && aux->base.registered) {
      /* Bump version + clear flag BEFORE the wire End so a racing
       * guest GetData sees flag=0 or a version mismatch (S_FALSE).
       * "New version + old result" is impossible: host writes flag=1
       * only after the result with release ordering. */
      uint32_t v = atomic_fetch_add_explicit(&aux->local_version, 1,
                                             memory_order_relaxed) + 1;
      struct npt_query_feedback_slot *slot = ctx_query_slot(aux);
      if (slot) {
         atomic_store_explicit(&slot->state, ((uint64_t)v) << 32,
                               memory_order_release);
      }
      struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
      aux->end_ctx_id = ((struct npt_com_base *)self)->base.id;
      aux->end_flush_seq =
         c ? atomic_load_explicit(&c->flush_seq, memory_order_acquire) : 0;
      aux->end_ns = npt_profile_now_ns();
   }
   npt_id3d11devicecontext_default_End(self, pAsync);
}

/* Obelisk: GetData reads the result the host poll left in the query's
 * slot, instead of a wire round trip that waits for the host to drain
 * the ring each time (Rocket League polls queries every frame). */
static HRESULT NPT_STDMETHODCALLTYPE
ctx_GetData_override(void *self, ID3D11Asynchronous *pAsync, void *pData,
                     UINT DataSize, UINT GetDataFlags)
{
   struct npt_d3d11_query_aux *aux = npt_d3d11_query_aux_cast(pAsync);
   struct npt_query_feedback_slot *slot = ctx_query_slot(aux);
   if (!slot || !aux->base.registered)
      /* Counter, OOM at Create, or QI-routed wrapper. */
      return npt_id3d11devicecontext_default_GetData(self, pAsync, pData,
                                                     DataSize, GetDataFlags);

   const uint64_t s = atomic_load_explicit(&slot->state,
                                           memory_order_acquire);
   const uint32_t flag = (uint32_t)(s & 0xFFFFFFFFu);
   const uint32_t version = (uint32_t)(s >> 32);
   const uint32_t expected =
      atomic_load_explicit(&aux->local_version, memory_order_relaxed);

   if (flag == NPT_QUERY_FEEDBACK_FLAG_READY && version == expected) {
      if (pData && DataSize) {
         const UINT copy = DataSize <= aux->query_data_size ?
                           DataSize : aux->query_data_size;
         memcpy(pData, slot->result, copy);
      }
      npt_defer_on_gpu_sync();
      return NPT_S_OK;
   }

   /* A game spinning on GetData would read the clock (a system call) at
    * every poll: one in 16 is enough to notice the wait. */
   if ((++aux->empty_polls & 15) == 0 &&
       npt_profile_now_ns() - aux->end_ns > NPT_QUERY_LOCAL_WAIT_NS) {
      HRESULT hr = npt_id3d11devicecontext_default_GetData(self, pAsync, pData,
                                                           DataSize, GetDataFlags);
      if (hr == NPT_S_OK)
         npt_defer_on_gpu_sync();
      return hr;
   }

   /* Without DONOTFLUSH, D3D11 flushes so the query can complete: once
    * per cycle is enough, the poll publishes the result.  Debounce
    * back-to-back flushes across queries on the same context. */
   if (!(GetDataFlags & 0x1u /* D3D11_ASYNC_GETDATA_DONOTFLUSH */) &&
       aux->flushed_version != expected) {
      struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
      const uint64_t ctx_id = ((struct npt_com_base *)self)->base.id;
      if (c && aux->end_ctx_id == ctx_id &&
          atomic_load_explicit(&c->flush_seq, memory_order_acquire) > aux->end_flush_seq) {
         aux->flushed_version = expected;
      } else {
         const uint64_t prev =
            c ? atomic_load_explicit(&c->last_flush_ns, memory_order_relaxed) : 0;
         const uint64_t now = npt_profile_now_ns();
         if (!c || !prev || !(now > prev && now - prev < 500000ull /* 500 us */)) {
            aux->flushed_version = expected;
            if (c)
               atomic_store_explicit(&c->last_flush_ns, now, memory_order_relaxed);
            npt_id3d11devicecontext_default_Flush(self);
            if (c)
               atomic_fetch_add_explicit(&c->flush_seq, 1, memory_order_release);
         }
      }
   }
   return NPT_S_FALSE;
}

/* CopyFlags hints (DISCARD, NO_OVERWRITE) are advisory in the host
 * D3D library and lost on the wire either way. */
static void NPT_STDMETHODCALLTYPE
ctx_CopyStructureCount_override(void *self, ID3D11Buffer *pDstBuffer,
                                UINT DstAlignedByteOffset,
                                ID3D11UnorderedAccessView *pSrcView)
{
   npt_defer_invalidate_dst_buffer(self, (ID3D11Resource *)pDstBuffer);
   npt_id3d11devicecontext_default_CopyStructureCount(self, pDstBuffer,
                                                      DstAlignedByteOffset,
                                                      pSrcView);
}

static void NPT_STDMETHODCALLTYPE
ctx_Flush_override(void *self)
{
   npt_inline_flush_all_pending(self);
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   npt_id3d11devicecontext_default_Flush(self);
   if (c)
      atomic_fetch_add_explicit(&c->flush_seq, 1, memory_order_release);
}

static void NPT_STDMETHODCALLTYPE
ctx3_Flush1_override(void *self, D3D11_CONTEXT_TYPE ContextType, HANDLE hEvent)
{
   npt_inline_flush_all_pending(self);
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (hEvent)
      npt_defer_on_gpu_sync();
   npt_id3d11devicecontext3_default_Flush1(self, ContextType, hEvent);
   if (c)
      atomic_fetch_add_explicit(&c->flush_seq, 1, memory_order_release);
}

static void NPT_STDMETHODCALLTYPE
ctx_UpdateSubresource1_override(void *self, ID3D11Resource *pDstResource,
                                UINT DstSubresource, const D3D11_BOX *pDstBox,
                                const void *pSrcData, UINT SrcRowPitch,
                                UINT SrcDepthPitch, UINT CopyFlags)
{
   (void)CopyFlags;
   ctx_UpdateSubresource_override(self, pDstResource, DstSubresource,
                                  pDstBox, pSrcData, SrcRowPitch,
                                  SrcDepthPitch);
}

/* The protocol reserves output ids before a state query runs, and its
 * reply carries no null mask.  A reserved id therefore does not establish
 * that the host returned a view.  Query the actual host object before
 * exposing it to an application; QI reports E_NOINTERFACE for an id which
 * the host did not register, without making the decoder fatal. */
static void
ctx_confirm_host_view(void **view, const GUID *iid)
{
   if (!view || !*view)
      return;
   void *confirmed = NULL;
   HRESULT hr = npt_com_query_interface_host(*view, iid, &confirmed);
   if (NPT_SUCCEEDED(hr) && confirmed) {
      npt_com_default_release(confirmed);
   } else {
      npt_com_default_release(*view);
      *view = NULL;
   }
}

static void NPT_STDMETHODCALLTYPE
ctx_OMGetRenderTargets_override(void *self, UINT NumViews,
                               ID3D11RenderTargetView **views,
                               ID3D11DepthStencilView **depth)
{
   if (npt_ctx_answer_om(self, NumViews, views, depth))
      return;
   npt_id3d11devicecontext_default_OMGetRenderTargets(self, NumViews,
                                                   views, depth);
   if (views) {
      for (UINT i = 0; i < NumViews; i++)
         ctx_confirm_host_view((void **)&views[i],
                               &NPT_IID_ID3D11RenderTargetView);
   }
   ctx_confirm_host_view((void **)depth, &NPT_IID_ID3D11DepthStencilView);
}

/* ==========================================================================
 * State shadow dedup / trimming & Compute Dispatch
 * ========================================================================== */

static inline bool
npt_shadow_check_shader(void *self, uint32_t stage, void *shader,
                        UINT num_class_instances,
                        ID3D11ClassInstance **ppClassInstances)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (!sc)
      return true;
   if (num_class_instances || ppClassInstances) {
      sc->shadow.shader_id[stage] = NPT_SHADOW_INVALID_ID;
      return true;
   }
   const uint64_t id = shader ? npt_com_self_id(shader) : 0ull;
   if (sc->shadow.shader_id[stage] == id)
      return false;
   sc->shadow.shader_id[stage] = id;
   return true;
}

static inline bool
npt_shadow_trim_ptr_range(uint64_t *shadow_ids, uint32_t max_slots,
                          UINT *start_slot, UINT *num, void *const *objs,
                          UINT *out_first, bool *out_any_nonnull)
{
   const UINT s = *start_slot;
   const UINT n = *num;
   if (out_first)
      *out_first = 0;
   if (out_any_nonnull)
      *out_any_nonnull = false;
   if (!n)
      return false;
   if (s >= max_slots)
      return true;
   if ((uint64_t)s + n > max_slots) {
      memset(&shadow_ids[s], 0xff,
             (size_t)(max_slots - s) * sizeof(shadow_ids[0]));
      if (out_any_nonnull)
         *out_any_nonnull = true;
      return true;
   }
   if (!objs) {
      memset(&shadow_ids[s], 0xff, (size_t)n * sizeof(shadow_ids[0]));
      return true;
   }
   UINT first = n;
   UINT last = 0;
   bool any_nonnull = false;
   for (UINT i = 0; i < n; i++) {
      const uint64_t id = objs[i] ? npt_com_self_id(objs[i]) : 0ull;
      if (shadow_ids[s + i] != id) {
         if (first == n)
            first = i;
         last = i + 1u;
         shadow_ids[s + i] = id;
         if (id != 0ull)
            any_nonnull = true;
      }
   }
   if (first == n)
      return false;
   *start_slot = s + first;
   *num = last - first;
   if (out_first)
      *out_first = first;
   if (out_any_nonnull)
      *out_any_nonnull = any_nonnull;
   return true;
}

static inline void
npt_defer_record_cbs(void *self, uint32_t stage, UINT start_slot, UINT num,
                     ID3D11Buffer *const *bufs,
                     const UINT *first_consts, const UINT *num_consts)
{
   if (!num || start_slot >= NPT_SHADOW_CB_SLOTS)
      return;
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (!c || !npt_defer_enabled() || !npt_defer_ctx_is_immediate(self, c))
      return;
   const UINT end = start_slot + num <= NPT_SHADOW_CB_SLOTS
      ? start_slot + num : NPT_SHADOW_CB_SLOTS;
   struct npt_d3d11_buffer *resolved[NPT_SHADOW_CB_SLOTS];
   bool any_defer = false;
   for (UINT s = start_slot; s < end; s++) {
      ID3D11Buffer *raw = bufs ? bufs[s - start_slot] : NULL;
      struct npt_d3d11_buffer *b = raw ? npt_d3d11_buffer_cast(raw) : NULL;
      if (b) {
         struct npt_d3d11_buffer_aux *baux = npt_d3d11_buffer_get_aux(b);
         if (baux && baux->defer == 0) {
            resolved[s] = NULL;
            continue;
         }
         any_defer = true;
         if (baux && !atomic_load_explicit(&baux->ia_bound_ever, memory_order_relaxed))
            atomic_store_explicit(&baux->ia_bound_ever, true, memory_order_release);
      }
      resolved[s] = b;
   }
   if (!any_defer && !c->cb_bound[stage])
      return;
   const bool multi_imm =
      unlikely(atomic_load_explicit(&npt_imm_ctx_count, memory_order_acquire) > 1u);
   if (multi_imm)
      npt_ctx_state_take();
   npt_ia_lock(c);
   if (multi_imm)
      npt_defer_ia_note_writer(&npt_defer_ia_tracker, c->dev, c->d3d11_dev_id,
                               c, &c->ia_bindings_unknown);
   for (UINT s = start_slot; s < end; s++) {
      const UINT idx = s - start_slot;
      struct npt_d3d11_buffer *b = resolved[s];
      c->cb[stage][s] = b;
      if (b) {
         c->cb_bound[stage] |= (uint16_t)(1u << s);
         if (first_consts && num_consts && num_consts[idx] > 0) {
            const uint64_t lo = (uint64_t)first_consts[idx] * 16ull;
            const uint64_t hi = lo + (uint64_t)num_consts[idx] * 16ull;
            if (lo < UINT32_MAX && hi > lo) {
               c->cb_lo[stage][s] = (uint32_t)lo;
               c->cb_hi[stage][s] = hi > UINT32_MAX ? UINT32_MAX : (uint32_t)hi;
            } else {
               c->cb_lo[stage][s] = 0;
               c->cb_hi[stage][s] = 0;
            }
         } else {
            c->cb_lo[stage][s] = 0;
            c->cb_hi[stage][s] = 0;
         }
      } else {
         c->cb_bound[stage] &= (uint16_t)~(1u << s);
      }
   }
   npt_ia_unlock(c);
   if (multi_imm)
      npt_ctx_state_give();
}

static inline bool
npt_shadow_trim_cb_range(struct npt_d3d11_context_aux *sc, uint32_t stage,
                         UINT *start_slot, UINT *num,
                         ID3D11Buffer *const *bufs,
                         const UINT *first_consts, const UINT *num_consts,
                         UINT *out_first)
{
   const UINT s = *start_slot;
   const UINT n = *num;
   *out_first = 0;
   if (!n)
      return false;
   if (s >= NPT_SHADOW_CB_SLOTS)
      return true;
   if ((uint64_t)s + n > NPT_SHADOW_CB_SLOTS || !bufs) {
      const UINT avail = NPT_SHADOW_CB_SLOTS - s;
      const UINT cnt = n < avail ? n : avail;
      memset(&sc->shadow.cb_id[stage][s], 0xff,
             (size_t)cnt * sizeof(sc->shadow.cb_id[0][0]));
      return true;
   }
   UINT first = n;
   UINT last = 0;
   for (UINT i = 0; i < n; i++) {
      const uint64_t id = bufs[i] ? npt_com_self_id(bufs[i]) : 0ull;
      const UINT f = (id && first_consts) ? first_consts[i] : 0u;
      const UINT tag = (id && (first_consts || num_consts))
         ? ((num_consts ? num_consts[i] : 0u) | 0x80000000u)
         : 0u;
      if (sc->shadow.cb_id[stage][s + i] != id ||
          sc->shadow.cb_first[stage][s + i] != f ||
          sc->shadow.cb_num_tag[stage][s + i] != tag) {
         if (first == n)
            first = i;
         last = i + 1u;
         sc->shadow.cb_id[stage][s + i] = id;
         sc->shadow.cb_first[stage][s + i] = f;
         sc->shadow.cb_num_tag[stage][s + i] = tag;
      }
   }
   if (first == n)
      return false;
   *start_slot = s + first;
   *num = last - first;
   *out_first = first;
   return true;
}

static void NPT_STDMETHODCALLTYPE
ctx_VSSetShader_override(void *self, ID3D11VertexShader *pShader,
                         ID3D11ClassInstance **ppCI, UINT NumCI)
{
   if (npt_shadow_check_shader(self, NPT_SHADOW_STAGE_VS, pShader, NumCI, ppCI))
      npt_id3d11devicecontext_default_VSSetShader(self, pShader, ppCI, NumCI);
}

static void NPT_STDMETHODCALLTYPE
ctx_PSSetShader_override(void *self, ID3D11PixelShader *pShader,
                         ID3D11ClassInstance **ppCI, UINT NumCI)
{
   if (npt_shadow_check_shader(self, NPT_SHADOW_STAGE_PS, pShader, NumCI, ppCI))
      npt_id3d11devicecontext_default_PSSetShader(self, pShader, ppCI, NumCI);
}

static void NPT_STDMETHODCALLTYPE
ctx_GSSetShader_override(void *self, ID3D11GeometryShader *pShader,
                         ID3D11ClassInstance **ppCI, UINT NumCI)
{
   if (npt_shadow_check_shader(self, NPT_SHADOW_STAGE_GS, pShader, NumCI, ppCI))
      npt_id3d11devicecontext_default_GSSetShader(self, pShader, ppCI, NumCI);
}

static void NPT_STDMETHODCALLTYPE
ctx_HSSetShader_override(void *self, ID3D11HullShader *pShader,
                         ID3D11ClassInstance **ppCI, UINT NumCI)
{
   if (npt_shadow_check_shader(self, NPT_SHADOW_STAGE_HS, pShader, NumCI, ppCI))
      npt_id3d11devicecontext_default_HSSetShader(self, pShader, ppCI, NumCI);
}

static void NPT_STDMETHODCALLTYPE
ctx_DSSetShader_override(void *self, ID3D11DomainShader *pShader,
                         ID3D11ClassInstance **ppCI, UINT NumCI)
{
   if (npt_shadow_check_shader(self, NPT_SHADOW_STAGE_DS, pShader, NumCI, ppCI))
      npt_id3d11devicecontext_default_DSSetShader(self, pShader, ppCI, NumCI);
}

static void NPT_STDMETHODCALLTYPE
ctx_CSSetShader_override(void *self, ID3D11ComputeShader *pShader,
                         ID3D11ClassInstance **ppCI, UINT NumCI)
{
   if (npt_shadow_check_shader(self, NPT_SHADOW_STAGE_CS, pShader, NumCI, ppCI))
      npt_id3d11devicecontext_default_CSSetShader(self, pShader, ppCI, NumCI);
}

#define NPT_DEF_STAGE_SET_CB(Prefix, StageEnum) \
static void NPT_STDMETHODCALLTYPE \
ctx_##Prefix##SetConstantBuffers_override(void *self, UINT StartSlot, UINT NumBuffers, \
                                          ID3D11Buffer **ppConstantBuffers) \
{ \
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self); \
   UINT first = 0; \
   if (sc && !npt_shadow_trim_cb_range(sc, StageEnum, &StartSlot, &NumBuffers, \
                                       ppConstantBuffers, NULL, NULL, &first)) \
      return; \
   ID3D11Buffer **trimmed = ppConstantBuffers ? ppConstantBuffers + first : NULL; \
   npt_defer_record_cbs(self, StageEnum, StartSlot, NumBuffers, trimmed, NULL, NULL); \
   npt_id3d11devicecontext_default_##Prefix##SetConstantBuffers( \
      self, StartSlot, NumBuffers, trimmed); \
} \
static void NPT_STDMETHODCALLTYPE \
ctx1_##Prefix##SetConstantBuffers1_override(void *self, UINT StartSlot, UINT NumBuffers, \
                                            ID3D11Buffer **ppConstantBuffers, \
                                            const UINT *pFirstConstant, \
                                            const UINT *pNumConstants) \
{ \
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self); \
   UINT first = 0; \
   if (sc && !npt_shadow_trim_cb_range(sc, StageEnum, &StartSlot, &NumBuffers, \
                                       ppConstantBuffers, pFirstConstant, pNumConstants, \
                                       &first)) \
      return; \
   ID3D11Buffer **trimmed = ppConstantBuffers ? ppConstantBuffers + first : NULL; \
   const UINT *trimmed_first = pFirstConstant ? pFirstConstant + first : NULL; \
   const UINT *trimmed_num = pNumConstants ? pNumConstants + first : NULL; \
   npt_defer_record_cbs(self, StageEnum, StartSlot, NumBuffers, trimmed, \
                        trimmed_first, trimmed_num); \
   npt_id3d11devicecontext1_default_##Prefix##SetConstantBuffers1( \
      self, StartSlot, NumBuffers, trimmed, trimmed_first, trimmed_num); \
}

NPT_DEF_STAGE_SET_CB(VS, NPT_SHADOW_STAGE_VS)
NPT_DEF_STAGE_SET_CB(PS, NPT_SHADOW_STAGE_PS)
NPT_DEF_STAGE_SET_CB(GS, NPT_SHADOW_STAGE_GS)
NPT_DEF_STAGE_SET_CB(HS, NPT_SHADOW_STAGE_HS)
NPT_DEF_STAGE_SET_CB(DS, NPT_SHADOW_STAGE_DS)
NPT_DEF_STAGE_SET_CB(CS, NPT_SHADOW_STAGE_CS)

#define NPT_DEF_STAGE_SET_SRV(Prefix, StageEnum) \
static void NPT_STDMETHODCALLTYPE \
ctx_##Prefix##SetShaderResources_override(void *self, UINT StartSlot, UINT NumViews, \
                                          ID3D11ShaderResourceView **ppSRVs) \
{ \
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self); \
   UINT first = 0; \
   bool any_nonnull = true; \
   if (sc) { \
      if (!npt_shadow_trim_ptr_range(sc->shadow.srv_id[StageEnum], \
                                     NPT_SHADOW_SRV_SLOTS, \
                                     &StartSlot, &NumViews, \
                                     (void *const *)ppSRVs, \
                                     &first, &any_nonnull)) \
         return; \
      if (any_nonnull) \
         sc->shadow.om_rtv_valid = false; \
   } \
   npt_id3d11devicecontext_default_##Prefix##SetShaderResources( \
      self, StartSlot, NumViews, ppSRVs ? ppSRVs + first : NULL); \
}

NPT_DEF_STAGE_SET_SRV(VS, NPT_SHADOW_STAGE_VS)
NPT_DEF_STAGE_SET_SRV(PS, NPT_SHADOW_STAGE_PS)
NPT_DEF_STAGE_SET_SRV(GS, NPT_SHADOW_STAGE_GS)
NPT_DEF_STAGE_SET_SRV(HS, NPT_SHADOW_STAGE_HS)
NPT_DEF_STAGE_SET_SRV(DS, NPT_SHADOW_STAGE_DS)
NPT_DEF_STAGE_SET_SRV(CS, NPT_SHADOW_STAGE_CS)

#define NPT_DEF_STAGE_SET_SAMPLER(Prefix, StageEnum) \
static void NPT_STDMETHODCALLTYPE \
ctx_##Prefix##SetSamplers_override(void *self, UINT StartSlot, UINT NumSamplers, \
                                   ID3D11SamplerState **ppSamplers) \
{ \
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self); \
   UINT first = 0; \
   if (sc && !npt_shadow_trim_ptr_range(sc->shadow.sampler_id[StageEnum], \
                                        NPT_SHADOW_SAMPLER_SLOTS, \
                                        &StartSlot, &NumSamplers, \
                                        (void *const *)ppSamplers, \
                                        &first, NULL)) \
      return; \
   npt_id3d11devicecontext_default_##Prefix##SetSamplers( \
      self, StartSlot, NumSamplers, ppSamplers ? ppSamplers + first : NULL); \
}

NPT_DEF_STAGE_SET_SAMPLER(VS, NPT_SHADOW_STAGE_VS)
NPT_DEF_STAGE_SET_SAMPLER(PS, NPT_SHADOW_STAGE_PS)
NPT_DEF_STAGE_SET_SAMPLER(GS, NPT_SHADOW_STAGE_GS)
NPT_DEF_STAGE_SET_SAMPLER(HS, NPT_SHADOW_STAGE_HS)
NPT_DEF_STAGE_SET_SAMPLER(DS, NPT_SHADOW_STAGE_DS)
NPT_DEF_STAGE_SET_SAMPLER(CS, NPT_SHADOW_STAGE_CS)

static void NPT_STDMETHODCALLTYPE
ctx_CSSetUnorderedAccessViews_override(void *self, UINT StartSlot, UINT NumUAVs,
                                       ID3D11UnorderedAccessView **ppUAVs,
                                       const UINT *pUAVInitialCounts)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc) {
      sc->shadow.om_rtv_valid = false;
      npt_shadow_invalidate_srvs(sc);
      npt_shadow_invalidate_ia_buffers(sc);
   }
   npt_id3d11devicecontext_default_CSSetUnorderedAccessViews(
      self, StartSlot, NumUAVs, ppUAVs, pUAVInitialCounts);
}

static void NPT_STDMETHODCALLTYPE
ctx_SOSetTargets_override(void *self, UINT NumBuffers,
                          ID3D11Buffer **ppSOTargets, const UINT *pOffsets)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc) {
      npt_shadow_invalidate_srvs(sc);
      npt_shadow_invalidate_ia_buffers(sc);
   }
   npt_id3d11devicecontext_default_SOSetTargets(
      self, NumBuffers, ppSOTargets, pOffsets);
}

static void NPT_STDMETHODCALLTYPE
ctx_IASetPrimitiveTopology_override(void *self, D3D11_PRIMITIVE_TOPOLOGY Topology)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc) {
      if (sc->shadow.ia_topo_valid && sc->shadow.ia_topo == Topology)
         return;
      sc->shadow.ia_topo_valid = true;
      sc->shadow.ia_topo = Topology;
   }
   npt_id3d11devicecontext_default_IASetPrimitiveTopology(self, Topology);
}

static void NPT_STDMETHODCALLTYPE
ctx_RSSetState_override(void *self, ID3D11RasterizerState *pRasterizerState)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc) {
      const uint64_t id = pRasterizerState ? npt_com_self_id(pRasterizerState) : 0ull;
      if (sc->shadow.rs_state_id == id)
         return;
      sc->shadow.rs_state_id = id;
   }
   npt_id3d11devicecontext_default_RSSetState(self, pRasterizerState);
}

static void NPT_STDMETHODCALLTYPE
ctx_RSSetScissorRects_override(void *self, UINT NumRects, const D3D11_RECT *pRects)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc && NumRects <= NPT_SHADOW_SCISSORS && (NumRects == 0 || pRects)) {
      if (sc->shadow.rs_sc_valid && sc->shadow.rs_sc_count == NumRects &&
          (NumRects == 0 ||
           memcmp(sc->shadow.rs_sc, pRects, NumRects * sizeof(*pRects)) == 0))
         return;
      sc->shadow.rs_sc_valid = true;
      sc->shadow.rs_sc_count = NumRects;
      if (NumRects)
         memcpy(sc->shadow.rs_sc, pRects, NumRects * sizeof(*pRects));
   } else if (sc) {
      sc->shadow.rs_sc_valid = false;
   }
   npt_id3d11devicecontext_default_RSSetScissorRects(self, NumRects, pRects);
}

static D3D11_DEVICE_CONTEXT_TYPE NPT_STDMETHODCALLTYPE
ctx_GetType_override(void *self)
{
   struct npt_d3d11_context_aux *c = npt_defer_ctx_get(self);
   if (!c)
      return npt_id3d11devicecontext_default_GetType(self);
   return npt_defer_ctx_is_immediate(self, c)
      ? D3D11_DEVICE_CONTEXT_IMMEDIATE
      : D3D11_DEVICE_CONTEXT_DEFERRED;
}

static void NPT_STDMETHODCALLTYPE
ctx_IAGetPrimitiveTopology_override(void *self, D3D11_PRIMITIVE_TOPOLOGY *pTopology)
{
   if (!pTopology)
      return;
   const bool multi_imm =
      unlikely(atomic_load_explicit(&npt_imm_ctx_count, memory_order_acquire) > 1u);
   if (!multi_imm) {
      struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
      if (sc && sc->shadow.ia_topo_valid) {
         *pTopology = sc->shadow.ia_topo;
         return;
      }
      npt_id3d11devicecontext_default_IAGetPrimitiveTopology(self, pTopology);
      if (sc) {
         sc->shadow.ia_topo = *pTopology;
         sc->shadow.ia_topo_valid = true;
      }
      return;
   }
   npt_id3d11devicecontext_default_IAGetPrimitiveTopology(self, pTopology);
}

static void NPT_STDMETHODCALLTYPE
ctx_RSGetScissorRects_override(void *self, UINT *pNumRects, D3D11_RECT *pRects)
{
   if (!pNumRects)
      return;
   const bool multi_imm =
      unlikely(atomic_load_explicit(&npt_imm_ctx_count, memory_order_acquire) > 1u);
   if (!multi_imm) {
      struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
      if (sc && sc->shadow.rs_sc_valid) {
         const UINT available = sc->shadow.rs_sc_count;
         const UINT requested = *pNumRects;
         if (pRects) {
            for (UINT i = 0; i < requested; i++) {
               if (i < available)
                  pRects[i] = sc->shadow.rs_sc[i];
               else
                  memset(&pRects[i], 0, sizeof(pRects[i]));
            }
            *pNumRects = available < requested ? available : requested;
         } else {
            *pNumRects = available;
         }
         return;
      }
   }
   npt_id3d11devicecontext_default_RSGetScissorRects(self, pNumRects, pRects);
}

static void NPT_STDMETHODCALLTYPE
ctx_OMSetBlendState_override(void *self, ID3D11BlendState *pBlendState,
                             const FLOAT *BlendFactor, UINT SampleMask)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc) {
      static const float def_bf[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
      const float *bf = BlendFactor ? BlendFactor : def_bf;
      const uint64_t id = pBlendState ? npt_com_self_id(pBlendState) : 0ull;
      if (sc->shadow.om_blend_valid && sc->shadow.om_blend_id == id &&
          sc->shadow.om_sample_mask == SampleMask &&
          memcmp(sc->shadow.om_blend_factor, bf, sizeof(def_bf)) == 0)
         return;
      sc->shadow.om_blend_valid = true;
      sc->shadow.om_blend_id = id;
      sc->shadow.om_sample_mask = SampleMask;
      memcpy(sc->shadow.om_blend_factor, bf, sizeof(def_bf));
   }
   npt_id3d11devicecontext_default_OMSetBlendState(self, pBlendState, BlendFactor, SampleMask);
}

static void NPT_STDMETHODCALLTYPE
ctx_OMSetDepthStencilState_override(void *self, ID3D11DepthStencilState *pDSS,
                                    UINT StencilRef)
{
   struct npt_d3d11_context_aux *sc = npt_shadow_ensure_owner(self);
   if (sc) {
      const uint64_t id = pDSS ? npt_com_self_id(pDSS) : 0ull;
      if (sc->shadow.om_dss_valid && sc->shadow.om_dss_id == id &&
          sc->shadow.om_stencil_ref == StencilRef)
         return;
      sc->shadow.om_dss_valid = true;
      sc->shadow.om_dss_id = id;
      sc->shadow.om_stencil_ref = StencilRef;
   }
   npt_id3d11devicecontext_default_OMSetDepthStencilState(self, pDSS, StencilRef);
}

static void NPT_STDMETHODCALLTYPE
ctx_Dispatch_override(void *self, UINT X, UINT Y, UINT Z)
{
   npt_defer_before_dispatch(self);
   npt_id3d11devicecontext_default_Dispatch(self, X, Y, Z);
}

static void NPT_STDMETHODCALLTYPE
ctx_DispatchIndirect_override(void *self, ID3D11Buffer *pBufferForArgs,
                              UINT AlignedByteOffsetForArgs)
{
   npt_defer_before_dispatch(self);
   npt_id3d11devicecontext_default_DispatchIndirect(self, pBufferForArgs,
                                                    AlignedByteOffsetForArgs);
}

/*
 * Obelisk: ID3DUserDefinedAnnotation answered in the guest.  BeginEvent,
 * EndEvent and GetStatus return a value, so each was a host round trip
 * waiting for the ring to drain; Dead by Daylight (UE5) brackets its
 * passes with them, and its RHI thread spent about a third of its time
 * there.  They answer as with no profiler attached, as the backends do
 * (DXMT: -1, -1, FALSE), and the markers, which only a capture tool
 * reads, no longer cross.
 */
static INT NPT_STDMETHODCALLTYPE
annotation_BeginEvent_override(void *self, const WCHAR *Name)
{
   (void)self; (void)Name;
   return -1;
}

static INT NPT_STDMETHODCALLTYPE
annotation_EndEvent_override(void *self)
{
   (void)self;
   return -1;
}

static void NPT_STDMETHODCALLTYPE
annotation_SetMarker_override(void *self, const WCHAR *Name)
{
   (void)self; (void)Name;
}

static BOOL NPT_STDMETHODCALLTYPE
annotation_GetStatus_override(void *self)
{
   (void)self;
   return FALSE;
}

void
npt_overrides_d3d11_context_init(void)
{
   NPT_REGISTER_OVERRIDE(id3duserdefinedannotation, BeginEvent, annotation_BeginEvent_override);
   NPT_REGISTER_OVERRIDE(id3duserdefinedannotation, EndEvent, annotation_EndEvent_override);
   NPT_REGISTER_OVERRIDE(id3duserdefinedannotation, SetMarker, annotation_SetMarker_override);
   NPT_REGISTER_OVERRIDE(id3duserdefinedannotation, GetStatus, annotation_GetStatus_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(Map,   ctx_Map_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(Unmap, ctx_Unmap_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(CopySubresourceRegion, ctx_CopySubresourceRegion_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(CopySubresourceRegion1, ctx_CopySubresourceRegion1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(CopyResource, ctx_CopyResource_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(ResolveSubresource, ctx_ResolveSubresource_override);
   npt_d3d11_buffer_destroy_hook = npt_defer_buffer_destroyed;
   NPT_REGISTER_OVERRIDE(id3d11device,  CreateInputLayout, dev_CreateInputLayout_override);
   NPT_REGISTER_OVERRIDE(id3d11device1, CreateInputLayout, dev_CreateInputLayout_override);
   NPT_REGISTER_OVERRIDE(id3d11device2, CreateInputLayout, dev_CreateInputLayout_override);
   NPT_REGISTER_OVERRIDE(id3d11device3, CreateInputLayout, dev_CreateInputLayout_override);
   NPT_REGISTER_OVERRIDE(id3d11device4, CreateInputLayout, dev_CreateInputLayout_override);
   NPT_REGISTER_OVERRIDE(id3d11device5, CreateInputLayout, dev_CreateInputLayout_override);
   npt_com_register_family(input_layout_tiers, sizeof(struct npt_d3d11_input_layout_aux),
                           npt_input_layout_aux_init);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(IASetInputLayout, ctx_IASetInputLayout_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(IASetVertexBuffers, ctx_IASetVertexBuffers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(IASetIndexBuffer, ctx_IASetIndexBuffer_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(ClearState, ctx_ClearState_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(Draw, ctx_Draw_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DrawIndexed, ctx_DrawIndexed_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DrawInstanced, ctx_DrawInstanced_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DrawIndexedInstanced, ctx_DrawIndexedInstanced_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DrawAuto, ctx_DrawAuto_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DrawIndexedInstancedIndirect, ctx_DrawIndexedInstancedIndirect_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DrawInstancedIndirect, ctx_DrawInstancedIndirect_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT (UpdateSubresource,
                                               ctx_UpdateSubresource_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(UpdateSubresource1,
                                               ctx_UpdateSubresource1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT (CopyStructureCount,
                                               ctx_CopyStructureCount_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT (Flush,
                                               ctx_Flush_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT3(Flush1,
                                               ctx3_Flush1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(End,     ctx_End_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(GetData, ctx_GetData_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(OMGetRenderTargets,
                                             ctx_OMGetRenderTargets_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(OMSetRenderTargets, ctx_OMSetRenderTargets_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(OMSetRenderTargetsAndUnorderedAccessViews,
                                             ctx_OMSetRenderTargetsAndUnorderedAccessViews_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(RSSetViewports, ctx_RSSetViewports_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(RSGetViewports, ctx_RSGetViewports_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(IASetPrimitiveTopology, ctx_IASetPrimitiveTopology_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(IAGetPrimitiveTopology, ctx_IAGetPrimitiveTopology_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(GetType, ctx_GetType_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(RSSetState, ctx_RSSetState_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(RSSetScissorRects, ctx_RSSetScissorRects_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(RSGetScissorRects, ctx_RSGetScissorRects_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(OMSetBlendState, ctx_OMSetBlendState_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(OMSetDepthStencilState, ctx_OMSetDepthStencilState_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(CSSetUnorderedAccessViews, ctx_CSSetUnorderedAccessViews_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(SOSetTargets, ctx_SOSetTargets_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(Dispatch, ctx_Dispatch_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DispatchIndirect, ctx_DispatchIndirect_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(VSSetShader, ctx_VSSetShader_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(PSSetShader, ctx_PSSetShader_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(GSSetShader, ctx_GSSetShader_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(HSSetShader, ctx_HSSetShader_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DSSetShader, ctx_DSSetShader_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(CSSetShader, ctx_CSSetShader_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(VSSetConstantBuffers, ctx_VSSetConstantBuffers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(PSSetConstantBuffers, ctx_PSSetConstantBuffers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(GSSetConstantBuffers, ctx_GSSetConstantBuffers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(HSSetConstantBuffers, ctx_HSSetConstantBuffers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DSSetConstantBuffers, ctx_DSSetConstantBuffers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(CSSetConstantBuffers, ctx_CSSetConstantBuffers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(VSSetConstantBuffers1, ctx1_VSSetConstantBuffers1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(PSSetConstantBuffers1, ctx1_PSSetConstantBuffers1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(GSSetConstantBuffers1, ctx1_GSSetConstantBuffers1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(HSSetConstantBuffers1, ctx1_HSSetConstantBuffers1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(DSSetConstantBuffers1, ctx1_DSSetConstantBuffers1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(CSSetConstantBuffers1, ctx1_CSSetConstantBuffers1_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(VSSetShaderResources, ctx_VSSetShaderResources_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(PSSetShaderResources, ctx_PSSetShaderResources_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(GSSetShaderResources, ctx_GSSetShaderResources_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(HSSetShaderResources, ctx_HSSetShaderResources_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DSSetShaderResources, ctx_DSSetShaderResources_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(CSSetShaderResources, ctx_CSSetShaderResources_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(VSSetSamplers, ctx_VSSetSamplers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(PSSetSamplers, ctx_PSSetSamplers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(GSSetSamplers, ctx_GSSetSamplers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(HSSetSamplers, ctx_HSSetSamplers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(DSSetSamplers, ctx_DSSetSamplers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(CSSetSamplers, ctx_CSSetSamplers_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT1(SwapDeviceContextState, ctx1_SwapDeviceContextState_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(ExecuteCommandList, ctx_ExecuteCommandList_override);
   NPT_REGISTER_OVERRIDE_D3D11_DEVICE_CONTEXT(FinishCommandList, ctx_FinishCommandList_override);

   npt_com_register_family(context_tiers, sizeof(struct npt_d3d11_context_aux), npt_ctx_aux_init);
}
