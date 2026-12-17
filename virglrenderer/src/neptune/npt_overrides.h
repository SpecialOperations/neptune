/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_OVERRIDES_H
#define NPT_OVERRIDES_H

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"

/* Non-const because struct npt_dispatch_context expects non-const
 * pointers.  Initialised once at startup, read-only thereafter. */
extern struct npt_dispatch_toplevel_overrides npt_toplevel_overrides;

/* Shared-HANDLE policy + same-process cross-device D3D11 sharing (macOS). */
extern struct npt_dispatch_idxgiresource_overrides npt_idxgiresource_overrides;
extern struct npt_dispatch_idxgiresource1_overrides npt_idxgiresource1_overrides;
extern struct npt_dispatch_idxgikeyedmutex_overrides npt_idxgikeyedmutex_overrides;
extern struct npt_dispatch_id3d11device_overrides npt_id3d11device_overrides;
extern struct npt_dispatch_id3d11device1_overrides npt_id3d11device1_overrides;
extern struct npt_dispatch_id3d11device3_overrides npt_id3d11device3_overrides;
extern struct npt_dispatch_id3d11device5_overrides npt_id3d11device5_overrides;
extern struct npt_dispatch_id3d11fence_overrides npt_id3d11fence_overrides;

struct npt_context;
void npt_shared_handles_fini(struct npt_context *ctx);
void npt_shared_handles_on_release_object(struct npt_context *ctx, void *host_obj);
void npt_shared_handles_gc(struct npt_context *ctx, uint64_t now_ns);
void npt_protect_d3d11_device(void *device);

/* ID3D12Device: the shared-HANDLE rejections plus the FEATURE_LEVELS blob
 * repack (npt_overrides_d3d12_device.c). */
extern struct npt_dispatch_id3d12device_overrides npt_id3d12device_overrides;

/* Hooks Begin/End on the immediate context to maintain the per-query
 * pending list. */
extern struct npt_dispatch_id3d11devicecontext_overrides
   npt_query_dc_overrides;

/* Fence-Signal hook lives on DC4 because D3D11 has no
 * ID3D11Fence::Signal. */
extern struct npt_dispatch_id3d11devicecontext4_overrides
   npt_fence_dc4_overrides;

/* D3D12 fence-feedback Signal hooks (npt_overrides_d3d12_fence.c). */
extern struct npt_dispatch_id3d12commandqueue_overrides
   npt_id3d12commandqueue_overrides;
extern struct npt_dispatch_id3d12fence_overrides
   npt_id3d12fence_overrides;

#endif /* NPT_OVERRIDES_H */
