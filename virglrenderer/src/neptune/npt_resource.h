/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Per-command helpers for RESOURCE_{UPDATE, MAP, UNMAP}.  D3D11
 * resource manipulation lives here so npt_dispatch.c can stay a
 * decode/encode shell.
 */

#ifndef NPT_RESOURCE_H
#define NPT_RESOURCE_H

#include <stdbool.h>
#include <stdint.h>

#include "npt_com.h"
#include "npt_common.h"

struct npt_context;
struct npt_cs_decoder;
struct npt_resource;

/* RESOURCE_UPDATE.  `payload` points at the contiguous source bytes in
 * the decoder's stream; lifetime is the caller's responsibility. */
void
npt_resource_update(struct npt_context *ctx,
                    struct npt_cs_decoder *dec,
                    uint64_t resource_id, uint32_t subresource,
                    uint32_t row_pitch, uint32_t depth_pitch,
                    uint32_t byte_size,
                    bool has_box,
                    uint32_t box_left, uint32_t box_top, uint32_t box_front,
                    uint32_t box_right, uint32_t box_bottom, uint32_t box_back,
                    const void *payload);

/* RESOURCE_MAP.  read_range_{begin,end} are accepted for the D3D12
 * path (pReadRange) and ignored on D3D11.  shmem_res is the guest's
 * slot, pinned by the caller with npt_context_pin_shm_resource (NULL
 * when shmem_res_id names no mapped SHM resource). */
HRESULT
npt_resource_map(struct npt_context *ctx,
                 struct npt_cs_decoder *dec,
                 uint64_t context_id, uint64_t resource_id,
                 uint32_t subresource, uint32_t access_flags,
                 uint32_t api_map_flags,
                 struct npt_resource *shmem_res, uint32_t shmem_res_id,
                 uint64_t read_range_begin, uint64_t read_range_end,
                 uint64_t byte_size,
                 uint32_t mip_height, uint32_t mip_depth,
                 uint32_t shmem_offset,
                 uint32_t *out_row_pitch, uint32_t *out_depth_pitch,
                 uint32_t *out_mapped_size);

/* RESOURCE_UNMAP.  written_range_{begin,end} are accepted for the
 * D3D12 path (pWrittenRange) and ignored on D3D11.  shmem_res as for
 * RESOURCE_MAP. */
HRESULT
npt_resource_unmap(struct npt_context *ctx,
                   struct npt_cs_decoder *dec,
                   uint64_t context_id, uint64_t resource_id,
                   uint32_t subresource,
                   struct npt_resource *shmem_res, uint32_t shmem_res_id,
                   uint32_t shmem_offset, uint64_t byte_size,
                   uint32_t access_flags,
                   uint64_t written_range_begin,
                   uint64_t written_range_end);

struct npt_unmap_batch_item {
   struct npt_resource *shmem_res;
   uint32_t shmem_res_id;
   uint32_t shmem_offset;
   uint64_t byte_size;
   uint64_t written_range_begin;
   uint64_t written_range_end;
};

HRESULT
npt_resource_unmap_batch(struct npt_context *ctx,
                         struct npt_cs_decoder *dec,
                         uint64_t context_id, uint64_t resource_id,
                         uint32_t subresource, uint32_t access_flags,
                         const struct npt_unmap_batch_item *items,
                         uint32_t count);

HRESULT
npt_resource_inline_write(struct npt_context *ctx,
                          struct npt_cs_decoder *dec,
                          uint64_t context_id, uint64_t resource_id,
                          uint32_t subresource, uint32_t byte_size,
                          uint32_t access_flags, const void *data);

void npt_staging_pool_init(struct npt_context *ctx);
void npt_staging_pool_fini(struct npt_context *ctx);
void *npt_staging_pool_acquire(struct npt_context *ctx, void *device,
                               uint32_t width, uint32_t height,
                               uint32_t mip_levels, uint32_t array_size,
                               DXGI_FORMAT format, uint32_t cpu_access_flags);
bool npt_staging_pool_try_recycle(struct npt_context *ctx,
                                  uint64_t guest_id, void *tex,
                                  npt_object_type actual_type);
void npt_staging_pool_flush_device(struct npt_context *ctx, void *device);
void npt_staging_pool_gc(struct npt_context *ctx, uint64_t now_ns);

#endif /* NPT_RESOURCE_H */
