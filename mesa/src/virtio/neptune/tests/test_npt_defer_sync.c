/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdio.h>

#include "../npt_defer_sync.h"

static void
test_interval_preservation_and_discard(void)
{
   struct npt_defer_tracker t;
   memset(&t, 0, sizeof(t));

   const uint32_t width = 65536u;
   uint32_t req_lo = 0, req_hi = 0, ship_lo = 0, ship_hi = 0;
   bool discard = false, skipped = false;

   /* Initial WRITE_DISCARD + Unmap + Draw [0, 1024). */
   npt_defer_tracker_on_map(&t, true);
   npt_defer_tracker_on_unmap(&t, true);
   assert(npt_defer_tracker_plan_ship(&t, width, 0, 1024,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(discard == true);
   assert(ship_lo == 0 && ship_hi == 1024);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi);

   /* WRITE_NO_OVERWRITE + Unmap + re-draw [0, 1024): MUST be skipped! */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(!npt_defer_tracker_plan_ship(&t, width, 0, 1024,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);

   /* Draw newly appended range [10000, 11024): ships only [10000, 11024). */
   assert(npt_defer_tracker_plan_ship(&t, width, 10000, 11024,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(discard == false);
   assert(ship_lo == 10000 && ship_hi == 11024);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi);

   /* Another NO_OVERWRITE: both [0, 1024) and [10000, 11024) stay skipped! */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(!npt_defer_tracker_plan_ship(&t, width, 0, 1024,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);
   assert(!npt_defer_tracker_plan_ship(&t, width, 10000, 11024,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);

   /* DISCARD followed by NO_OVERWRITE before first draw must retain pend_discard. */
   npt_defer_tracker_on_map(&t, true);
   npt_defer_tracker_on_unmap(&t, true);
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(npt_defer_tracker_plan_ship(&t, width, 0, 512,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(discard == true);
   assert(ship_lo == 0 && ship_hi == 512);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi);

   /* WRITE_DISCARD resets exact[] and epoch[]. */
   npt_defer_tracker_on_map(&t, true);
   npt_defer_tracker_on_unmap(&t, true);
   assert(npt_defer_tracker_plan_ship(&t, width, 10000, 11024,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(discard == true);
   assert(ship_lo == 10000 && ship_hi == 11024);
}

static void
test_bridged_gap_soundness_across_no_overwrite(void)
{
   struct npt_defer_tracker t;
   memset(&t, 0, sizeof(t));

   const uint32_t width = 65536u;
   uint32_t req_lo = 0, req_hi = 0, ship_lo = 0, ship_hi = 0;
   bool discard = false, skipped = false;

   /* Epoch 1: draw [0, 1000) and [3000, 4000) -> gap is 2000 <= 4096,
    * so [3000, 4000) bridges left to [1000, 4000). */
   npt_defer_tracker_on_map(&t, true);
   npt_defer_tracker_on_unmap(&t, true);
   assert(npt_defer_tracker_plan_ship(&t, width, 0, 1000,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(ship_lo == 0 && ship_hi == 1000);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi);

   assert(npt_defer_tracker_plan_ship(&t, width, 3000, 4000,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(ship_lo == 1000 && ship_hi == 4000);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi);

   /* Same epoch draw of [1500, 2000) inside the bridged gap is skipped AND
    * promotes [1500, 2000) into exact[]. */
   assert(!npt_defer_tracker_plan_ship(&t, width, 1500, 2000,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);

   /* New NO_OVERWRITE writes into the un-drawn hole [2200, 2800):
    * epoch resets to exact[] ([0,1000), [1500,2000), [3000,4000)),
    * so [2200, 2800) MUST NOT be skipped! */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(npt_defer_tracker_plan_ship(&t, width, 2200, 2800,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(skipped == false);
   assert(ship_lo == 2000 && ship_hi == 3000);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi);

   /* [1500, 2000) was promoted to exact[], so it is still skipped. */
   assert(!npt_defer_tracker_plan_ship(&t, width, 1500, 2000,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);
}

static void
test_instancing_elision(void)
{
   /* No instanced elements: never ship instance-0 [off, off+stride). */
   assert(!npt_defer_slot_needs_instance0(true, false, 0u, 0, 100, 36));
   assert(!npt_defer_slot_needs_instance0(true, false, 0u, 0, 0, 0));

   /* Slot 1 has PER_INSTANCE_DATA, slot 0 has only PER_VERTEX_DATA. */
   const uint32_t slots = 1u << 1;
   assert(!npt_defer_slot_needs_instance0(true, true, slots, 0, 100, 36));
   assert(npt_defer_slot_needs_instance0(true, true, slots, 1, 100, 36));
   assert(!npt_defer_slot_needs_instance0(true, true, slots, 1, 0, 36));
   assert(npt_defer_slot_needs_instance0(true, true, slots, 1, 0, 0));

   /* Unknown input layout falls back conservatively. */
   assert(npt_defer_slot_needs_instance0(false, true, ~0u, 0, 100, 36));
   assert(!npt_defer_slot_needs_instance0(false, true, ~0u, 0, 0, 36));

   /* DrawInstanced with many instances is still bounded when no instanced elements. */
   assert(npt_defer_draw_is_bounded(true, false, 128, 4));
   assert(!npt_defer_draw_is_bounded(true, true, 128, 0));
   assert(!npt_defer_draw_is_bounded(true, true, 1, 1));
   assert(npt_defer_draw_is_bounded(true, true, 1, 0));
   assert(!npt_defer_draw_is_bounded(false, false, 2, 0));
}

static void
test_span_coalescing(void)
{
   /* 1. Batch coalescing <= 4 KiB merges 2->1, > 4 KiB keeps 2. */
   struct npt_defer_batch_entry entries[NPT_DEFER_BATCH_SIZE];
   unsigned count = 0;
   void *buf_a = (void *)0x1000;
   uint32_t m_lo = 0, m_hi = 0;
   int64_t delta = 0;

   entries[count++] = (struct npt_defer_batch_entry){ buf_a, 0, 0, 100, true };
   assert(npt_defer_batch_coalesce(entries, &count, buf_a, 0, 2100, 2200, false,
                                   &m_lo, &m_hi, &delta));
   assert(count == 1);
   assert(m_lo == 0 && m_hi == 2200);
   assert(entries[0].discard == true);
   assert(delta == 2100);

   /* Distant range (> 4096 gap) does not coalesce. */
   assert(!npt_defer_batch_coalesce(entries, &count, buf_a, 0, 8000, 8100, false,
                                    &m_lo, &m_hi, &delta));
   entries[count++] = (struct npt_defer_batch_entry){ buf_a, 0, 8000, 8100, false };
   assert(count == 2);

   /* 3rd range bridging [0, 2200) and [8000, 8100) collapses both into 1! */
   assert(npt_defer_batch_coalesce(entries, &count, buf_a, 0, 5000, 5200, false,
                                   &m_lo, &m_hi, &delta));
   assert(count == 1);
   assert(m_lo == 0 && m_hi == 8100);
   assert(entries[0].discard == true);
   assert(delta == 8100 - (2200 + 100));

   /* 2. Epoch prefix/suffix trimming + > NPT_DEFER_MAX_SPANS eviction safety. */
   struct npt_defer_tracker t;
   memset(&t, 0, sizeof(t));
   const uint32_t width = 1024u * 1024u;
   uint32_t req_lo, req_hi, ship_lo, ship_hi;
   bool discard, skipped;

   npt_defer_tracker_on_map(&t, true);
   npt_defer_tracker_on_unmap(&t, true);
   for (uint32_t i = 0; i < 24; i++) {
      uint32_t lo = i * 16384u;
      uint32_t hi = lo + 256u;
      assert(npt_defer_tracker_plan_ship(&t, width, lo, hi,
                                         &req_lo, &req_hi, &ship_lo, &ship_hi,
                                         &discard, &skipped));
      npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi);
      assert(t.exact_count <= NPT_DEFER_MAX_SPANS);
      assert(t.epoch_count <= NPT_DEFER_MAX_SPANS);
   }

   /* Partial overlap trims already-synced prefix. */
   uint32_t last_lo = 23u * 16384u;
   assert(npt_defer_tracker_plan_ship(&t, width, last_lo + 128u, last_lo + 512u,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(ship_lo == last_lo + 256u);
   assert(ship_hi == last_lo + 512u);
}

int
main(void)
{
   test_interval_preservation_and_discard();
   test_bridged_gap_soundness_across_no_overwrite();
   test_instancing_elision();
   test_span_coalescing();
   printf("test_npt_defer_sync: PASS\n");
   return 0;
}
