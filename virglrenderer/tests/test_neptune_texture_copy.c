/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "neptune/npt_texture_copy.h"

#define CANARY_BYTES 128u
#define CANARY_BYTE  0xA5u
#define PAD_BYTE     0x5Au

struct guarded_buf {
   uint8_t *raw;
   uint8_t *payload;
   size_t payload_size;
};

static void
guarded_buf_init(struct guarded_buf *b, size_t payload_size, uint8_t fill)
{
   b->payload_size = payload_size;
   b->raw = malloc(payload_size + 2u * CANARY_BYTES);
   assert(b->raw != NULL);
   memset(b->raw, CANARY_BYTE, payload_size + 2u * CANARY_BYTES);
   b->payload = b->raw + CANARY_BYTES;
   memset(b->payload, fill, payload_size);
}

static void
guarded_buf_check_canaries(const struct guarded_buf *b)
{
   for (size_t i = 0; i < CANARY_BYTES; i++) {
      assert(b->raw[i] == CANARY_BYTE);
      assert(b->payload[b->payload_size + i] == CANARY_BYTE);
   }
}

static void
guarded_buf_free(struct guarded_buf *b)
{
   guarded_buf_check_canaries(b);
   free(b->raw);
}

static void
test_2d_exact_and_zero_dp(void)
{
   uint8_t src[256];
   for (size_t i = 0; i < sizeof(src); i++)
      src[i] = (uint8_t)(i + 1u);

   struct guarded_buf dst;
   guarded_buf_init(&dst, 256, PAD_BYTE);
   uint64_t copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 256u, src, 256u, 64u, 0u, 4u, 1u, true);
   assert(copied == 256u);
   assert(memcmp(dst.payload, src, 256u) == 0);
   guarded_buf_free(&dst);

   /* mapped_depth_pitch == 0 on 2D must not clamp fast path to 0. */
   guarded_buf_init(&dst, 256, PAD_BYTE);
   copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 0u, src, 256u, 64u, 0u, 4u, 1u, true);
   assert(copied == 256u);
   assert(memcmp(dst.payload, src, 256u) == 0);
   guarded_buf_free(&dst);
}

static void
test_2d_oversized_rows_clamped(void)
{
   uint8_t src[512];
   for (size_t i = 0; i < sizeof(src); i++)
      src[i] = (uint8_t)(i & 0xffu);

   /* Fast-path clamp to mapped_depth_pitch. */
   struct guarded_buf dst;
   guarded_buf_init(&dst, 128, PAD_BYTE);
   uint64_t copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 128u, src, 512u, 64u, 0u, 8u, 1u, true);
   assert(copied == 128u);
   assert(memcmp(dst.payload, src, 128u) == 0);
   guarded_buf_free(&dst);

   /* RowPitch mismatch loop stops before exceeding mapped_depth_pitch. */
   guarded_buf_init(&dst, 128, PAD_BYTE);
   copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 128u, src, 512u, 32u, 0u, 8u, 1u, true);
   assert(copied == 64u);
   assert(memcmp(dst.payload, src, 32u) == 0);
   assert(memcmp(dst.payload + 64, src + 32, 32u) == 0);
   guarded_buf_free(&dst);

   /* Hostile depth > 1 on 2D must clamp to 1 slice. */
   guarded_buf_init(&dst, 128, PAD_BYTE);
   copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 128u, src, 512u, 64u, 0u, 2u, 4u, true);
   assert(copied == 128u);
   assert(memcmp(dst.payload, src, 128u) == 0);
   guarded_buf_free(&dst);
}

static void
test_3d_guest_dp_zero_slice_padding(void)
{
   /* Guest wrote tightly at guest_rp=64, rows=2, guest_dp=0 -> 128 bytes/slice.
    * Host has mapped.RowPitch=64, mapped.DepthPitch=256 (128 bytes padding/slice).
    */
   uint8_t src[256];
   for (size_t i = 0; i < sizeof(src); i++)
      src[i] = (uint8_t)(0x10u + i);

   struct guarded_buf dst;
   guarded_buf_init(&dst, 512, PAD_BYTE);
   uint64_t copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 256u, src, 256u, 64u, 0u, 2u, 2u, false);
   assert(copied == 256u);
   assert(memcmp(dst.payload + 0, src + 0, 128u) == 0);
   for (size_t i = 128; i < 256; i++)
      assert(dst.payload[i] == PAD_BYTE);
   assert(memcmp(dst.payload + 256, src + 128, 128u) == 0);
   for (size_t i = 384; i < 512; i++)
      assert(dst.payload[i] == PAD_BYTE);
   guarded_buf_free(&dst);
}

static void
test_3d_oversized_rows_and_pitch_mismatch(void)
{
   uint8_t src[1024];
   for (size_t i = 0; i < sizeof(src); i++)
      src[i] = (uint8_t)((i * 7u) & 0xffu);

   /* Oversized rows on 3D must break per-slice at mapped_depth_pitch. */
   struct guarded_buf dst;
   guarded_buf_init(&dst, 256, PAD_BYTE);
   uint64_t copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 128u, src, 1024u, 64u, 0u, 6u, 2u, false);
   assert(copied == 256u);
   assert(memcmp(dst.payload + 0, src + 0, 128u) == 0);
   assert(memcmp(dst.payload + 128, src + 384, 128u) == 0);
   guarded_buf_free(&dst);

   /* guest_rp < mapped_rp and guest_dp != dst_dp. */
   guarded_buf_init(&dst, 256, PAD_BYTE);
   copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 128u, src, 256u, 48u, 100u, 2u, 2u, false);
   assert(copied == 192u);
   assert(memcmp(dst.payload + 0, src + 0, 48u) == 0);
   assert(memcmp(dst.payload + 64, src + 48, 48u) == 0);
   assert(memcmp(dst.payload + 128, src + 100, 48u) == 0);
   assert(memcmp(dst.payload + 192, src + 148, 48u) == 0);
   guarded_buf_free(&dst);

   /* guest_rp > mapped_rp (truncates row copy to mapped_rp). */
   guarded_buf_init(&dst, 256, PAD_BYTE);
   copied = npt_copy_texture_pitch_unmap(
      dst.payload, 32u, 128u, src, 512u, 48u, 128u, 2u, 2u, false);
   assert(copied == 128u);
   assert(memcmp(dst.payload + 0, src + 0, 32u) == 0);
   assert(memcmp(dst.payload + 32, src + 48, 32u) == 0);
   assert(memcmp(dst.payload + 128, src + 128, 32u) == 0);
   assert(memcmp(dst.payload + 160, src + 176, 32u) == 0);
   guarded_buf_free(&dst);
}

static void
test_invalid_and_overflow_bounds(void)
{
   uint8_t src[64];
   memset(src, 0x33, sizeof(src));

   struct guarded_buf dst;
   guarded_buf_init(&dst, 64, PAD_BYTE);
   assert(npt_copy_texture_pitch_unmap(
             dst.payload, 0u, 64u, src, 64u, 64u, 0u, 1u, 1u, true) == 0u);
   for (size_t i = 0; i < 64u; i++)
      assert(dst.payload[i] == PAD_BYTE);
   guarded_buf_free(&dst);

   /* Huge rows/depth/guest_rp must not overflow or corrupt dst/canaries. */
   guarded_buf_init(&dst, 64, PAD_BYTE);
   uint64_t copied = npt_copy_texture_pitch_unmap(
      dst.payload, 64u, 64u, src, 64u, UINT32_MAX, 0u,
      UINT32_MAX, UINT32_MAX, false);
   assert(copied <= 64u);
   guarded_buf_free(&dst);
}

int
main(void)
{
   test_2d_exact_and_zero_dp();
   test_2d_oversized_rows_clamped();
   test_3d_guest_dp_zero_slice_padding();
   test_3d_oversized_rows_and_pitch_mismatch();
   test_invalid_and_overflow_bounds();
   printf("test_neptune_texture_copy: PASS\n");
   return 0;
}
