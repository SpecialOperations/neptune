/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Pure helpers for D3D11 texture dimensions, full mip-chain sizing, and
 * subresource index bounds.
 */

#ifndef NPT_TEXTURE_LAYOUT_H
#define NPT_TEXTURE_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

static inline uint32_t
npt_d3d11_texture_effective_height(uint8_t dimension, uint32_t height)
{
   if (dimension == 1u)
      return 1u;
   return height ? height : 1u;
}

static inline uint32_t
npt_d3d11_texture_effective_depth(uint8_t dimension, uint32_t depth)
{
   if (dimension == 1u || dimension == 2u)
      return 1u;
   return depth ? depth : 1u;
}

static inline uint32_t
npt_d3d11_texture_calc_mip_levels(uint8_t dimension,
                                  uint32_t width, uint32_t height,
                                  uint32_t depth, uint32_t sample_count,
                                  uint32_t mip_levels)
{
   if (mip_levels != 0u)
      return mip_levels;
   if (sample_count > 1u || !width)
      return 1u;

   const uint32_t eff_h =
      npt_d3d11_texture_effective_height(dimension, height);
   const uint32_t eff_d =
      npt_d3d11_texture_effective_depth(dimension, depth);

   uint32_t max_dim = width;
   if (eff_h > max_dim)
      max_dim = eff_h;
   if (eff_d > max_dim)
      max_dim = eff_d;

   uint32_t levels = 1u;
   while (max_dim > 1u) {
      max_dim >>= 1u;
      levels++;
   }
   return levels;
}

static inline uint32_t
npt_d3d11_texture_mip_dim(uint32_t base, uint32_t mip)
{
   if (mip >= 31u)
      return 1u;
   return base > (1u << mip) ? (base >> mip) : 1u;
}

static inline bool
npt_d3d11_texture_subresource_in_bounds(uint32_t subresource,
                                        uint32_t mip_levels,
                                        uint32_t array_size)
{
   return (uint64_t)subresource < (uint64_t)mip_levels * (uint64_t)array_size;
}

#endif /* NPT_TEXTURE_LAYOUT_H */
