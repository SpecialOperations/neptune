/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdio.h>

#include "../npt_texture_layout.h"

static void
test_calc_mip_levels(void)
{
   /* Explicit mip_levels > 0 is preserved untouched. */
   assert(npt_d3d11_texture_calc_mip_levels(2u, 256u, 256u, 1u, 1u, 4u) == 4u);

   /* MipLevels == 0: 1D ignores non-1 height/depth. */
   assert(npt_d3d11_texture_calc_mip_levels(1u, 16u, 1024u, 512u, 1u, 0u) == 5u);
   assert(npt_d3d11_texture_calc_mip_levels(1u, 1u, 64u, 64u, 1u, 0u) == 1u);

   /* MipLevels == 0: 2D uses max(width, height) and ignores depth. */
   assert(npt_d3d11_texture_calc_mip_levels(2u, 1024u, 512u, 4096u, 1u, 0u) == 11u);
   assert(npt_d3d11_texture_calc_mip_levels(2u, 5u, 3u, 1u, 1u, 0u) == 3u);
   assert(npt_d3d11_texture_calc_mip_levels(2u, 1u, 1u, 1u, 1u, 0u) == 1u);

   /* MipLevels == 0: 3D uses max(width, height, depth). */
   assert(npt_d3d11_texture_calc_mip_levels(3u, 4u, 8u, 32u, 1u, 0u) == 6u);
   assert(npt_d3d11_texture_calc_mip_levels(3u, 32u, 16u, 8u, 1u, 0u) == 6u);

   /* MSAA or zero width yields a single mip. */
   assert(npt_d3d11_texture_calc_mip_levels(2u, 256u, 256u, 1u, 4u, 0u) == 1u);
   assert(npt_d3d11_texture_calc_mip_levels(2u, 0u, 256u, 1u, 1u, 0u) == 1u);
}

static void
test_effective_and_mip_dim(void)
{
   assert(npt_d3d11_texture_effective_height(1u, 512u) == 1u);
   assert(npt_d3d11_texture_effective_height(2u, 0u) == 1u);
   assert(npt_d3d11_texture_effective_height(2u, 64u) == 64u);

   assert(npt_d3d11_texture_effective_depth(1u, 32u) == 1u);
   assert(npt_d3d11_texture_effective_depth(2u, 32u) == 1u);
   assert(npt_d3d11_texture_effective_depth(3u, 0u) == 1u);
   assert(npt_d3d11_texture_effective_depth(3u, 16u) == 16u);

   assert(npt_d3d11_texture_mip_dim(256u, 0u) == 256u);
   assert(npt_d3d11_texture_mip_dim(256u, 3u) == 32u);
   assert(npt_d3d11_texture_mip_dim(256u, 10u) == 1u);
   assert(npt_d3d11_texture_mip_dim(256u, 31u) == 1u);
   assert(npt_d3d11_texture_mip_dim(256u, 100u) == 1u);
}

static void
test_subresource_bounds(void)
{
   assert(npt_d3d11_texture_subresource_in_bounds(0u, 5u, 2u));
   assert(npt_d3d11_texture_subresource_in_bounds(9u, 5u, 2u));
   assert(!npt_d3d11_texture_subresource_in_bounds(10u, 5u, 2u));
   assert(!npt_d3d11_texture_subresource_in_bounds(1u, 1u, 1u));
   assert(!npt_d3d11_texture_subresource_in_bounds(0u, 0u, 1u));
   assert(!npt_d3d11_texture_subresource_in_bounds(0u, 4u, 0u));

   /* Ensure 64-bit product prevents 32-bit wraparound false negatives/positives. */
   assert(npt_d3d11_texture_subresource_in_bounds(100u, 65536u, 65536u));
}

int
main(void)
{
   test_calc_mip_levels();
   test_effective_and_mip_dim();
   test_subresource_bounds();
   printf("test_npt_texture_layout: PASS\n");
   return 0;
}
