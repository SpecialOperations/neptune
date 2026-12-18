/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Host-side async texture unmap pitch reconciliation and bounds-checked
 * staging copy helper.
 */

#ifndef NPT_TEXTURE_COPY_H
#define NPT_TEXTURE_COPY_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static inline uint64_t
npt_copy_texture_pitch_unmap(void *dst,
                             uint32_t mapped_row_pitch,
                             uint32_t mapped_depth_pitch,
                             const uint8_t *slot_src,
                             uint64_t bound,
                             uint32_t guest_rp,
                             uint32_t guest_dp,
                             uint32_t rows,
                             uint32_t depth,
                             bool is_1d_or_2d)
{
   if (!dst || !slot_src || !bound || !mapped_row_pitch)
      return 0;

   const uint32_t d_cnt = (is_1d_or_2d || !depth) ? 1u : depth;
   const uint64_t src_dp =
      guest_dp ? (uint64_t)guest_dp : (uint64_t)guest_rp * rows;
   const uint64_t dst_dp =
      mapped_depth_pitch ? (uint64_t)mapped_depth_pitch
                         : (uint64_t)mapped_row_pitch * rows;
   const bool has_dst_slice_bound = mapped_depth_pitch >= mapped_row_pitch;
   const uint64_t dst_total_bound =
      has_dst_slice_bound ? (uint64_t)mapped_depth_pitch * d_cnt : UINT64_MAX;

   if (guest_rp && rows &&
       (mapped_row_pitch != guest_rp ||
        (d_cnt > 1u && src_dp != dst_dp))) {
      const uint32_t copy_row =
         guest_rp < mapped_row_pitch ? guest_rp : mapped_row_pitch;
      uint64_t copied = 0;
      for (uint32_t z = 0; z < d_cnt; z++) {
         if (z &&
             (src_dp > bound / z ||
              (has_dst_slice_bound && dst_dp > dst_total_bound / z) ||
              (!has_dst_slice_bound && dst_dp > UINT64_MAX / z))) {
            break;
         }
         const uint64_t src_slice = (uint64_t)z * src_dp;
         const uint64_t dst_slice = (uint64_t)z * dst_dp;
         if (src_slice >= bound || dst_slice >= dst_total_bound)
            break;
         for (uint32_t y = 0; y < rows; y++) {
            const uint64_t src_row_off = (uint64_t)y * guest_rp;
            if (src_row_off >= bound - src_slice ||
                copy_row > bound - src_slice - src_row_off)
               break;
            const uint64_t dst_row_off = (uint64_t)y * mapped_row_pitch;
            if (has_dst_slice_bound &&
                (dst_row_off >= mapped_depth_pitch ||
                 copy_row > mapped_depth_pitch - dst_row_off))
               break;
            if (dst_row_off >= dst_total_bound - dst_slice ||
                copy_row > dst_total_bound - dst_slice - dst_row_off)
               break;
            memcpy((uint8_t *)dst + dst_slice + dst_row_off,
                   slot_src + src_slice + src_row_off, copy_row);
            copied += copy_row;
         }
      }
      return copied;
   }

   if (has_dst_slice_bound && bound > dst_total_bound)
      bound = dst_total_bound;
   memcpy(dst, slot_src, (size_t)bound);
   return bound;
}

#endif /* NPT_TEXTURE_COPY_H */
