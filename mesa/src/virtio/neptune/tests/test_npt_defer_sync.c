/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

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
   assert(npt_defer_tracker_plan_ship(&t, width, 0, 1024, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(discard == true);
   assert(ship_lo == 0 && ship_hi == 1024);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);

   /* WRITE_NO_OVERWRITE + Unmap + re-draw [0, 1024): MUST be skipped! */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(!npt_defer_tracker_plan_ship(&t, width, 0, 1024, true,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);

   /* Draw newly appended range [10000, 11024): ships only [10000, 11024). */
   assert(npt_defer_tracker_plan_ship(&t, width, 10000, 11024, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(discard == false);
   assert(ship_lo == 10000 && ship_hi == 11024);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);

   /* Another NO_OVERWRITE: both [0, 1024) and [10000, 11024) stay skipped! */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(!npt_defer_tracker_plan_ship(&t, width, 0, 1024, true,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);
   assert(!npt_defer_tracker_plan_ship(&t, width, 10000, 11024, true,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);

   /* DISCARD followed by NO_OVERWRITE before first draw must retain pend_discard. */
   npt_defer_tracker_on_map(&t, true);
   npt_defer_tracker_on_unmap(&t, true);
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(npt_defer_tracker_plan_ship(&t, width, 0, 512, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(discard == true);
   assert(ship_lo == 0 && ship_hi == 512);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);

   /* WRITE_DISCARD resets exact[] and epoch[]. */
   npt_defer_tracker_on_map(&t, true);
   npt_defer_tracker_on_unmap(&t, true);
   assert(npt_defer_tracker_plan_ship(&t, width, 10000, 11024, true,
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
   assert(npt_defer_tracker_plan_ship(&t, width, 0, 1000, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(ship_lo == 0 && ship_hi == 1000);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);

   assert(npt_defer_tracker_plan_ship(&t, width, 3000, 4000, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(ship_lo == 1000 && ship_hi == 4000);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);

   /* Same epoch draw of [1500, 2000) inside the bridged gap is skipped AND
    * promotes [1500, 2000) into exact[]. */
   assert(!npt_defer_tracker_plan_ship(&t, width, 1500, 2000, true,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);

   /* New NO_OVERWRITE writes into the un-drawn hole [2200, 2800):
    * epoch resets to exact[] ([0,1000), [1500,2000), [3000,4000)),
    * so [2200, 2800) MUST NOT be skipped! */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(npt_defer_tracker_plan_ship(&t, width, 2200, 2800, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(skipped == false);
   assert(ship_lo == 2000 && ship_hi == 3000);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);

   /* [1500, 2000) was promoted to exact[], so it is still skipped. */
   assert(!npt_defer_tracker_plan_ship(&t, width, 1500, 2000, true,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped == true);
}

static void
test_ship_all_and_sparse_not_marked_exact(void)
{
   struct npt_defer_tracker t;
   memset(&t, 0, sizeof(t));

   const uint32_t width = 65536u;
   uint32_t req_lo = 0, req_hi = 0, ship_lo = 0, ship_hi = 0;
   bool discard = false, skipped = false;

   /* Fallback ship_all (record_exact = false) clears pend_dirty for this
    * epoch, but MUST NOT poison exact[] as permanently synced. */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(npt_defer_tracker_plan_ship(&t, width, 0, width, false,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(ship_lo == 0 && ship_hi == width);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, false);
   assert(!t.pend_dirty);
   assert(t.exact_count == 0);

   /* Next WRITE_NO_OVERWRITE writing [1024, 2048) MUST ship it! */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(npt_defer_tracker_plan_ship(&t, width, 1024, 2048, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(!skipped);
   assert(ship_lo == 1024 && ship_hi == 2048);
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);

   /* Indexed bounding box (record_exact = false) ships [10000, 12000) cleanly
    * within the same epoch, but does not promote skipped or shipped ranges to
    * exact[] across subsequent NO_OVERWRITE writes. */
   assert(npt_defer_tracker_plan_ship(&t, width, 10000, 12000, false,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, false);
   assert(!npt_defer_tracker_plan_ship(&t, width, 10500, 11000, false,
                                       &req_lo, &req_hi, &ship_lo, &ship_hi,
                                       &discard, &skipped));
   assert(skipped);

   /* App now overwrites [10500, 11000) under fence-protected NO_OVERWRITE. */
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(npt_defer_tracker_plan_ship(&t, width, 10500, 11000, false,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(!skipped);
   assert(ship_lo == 10500 && ship_hi == 11000);
}

static void
test_exact_epoch_invalidation_and_restarts(void)
{
   struct npt_defer_tracker t;
   memset(&t, 0, sizeof(t));
   t.exact_epoch = 1;

   const uint32_t width = 65536u;
   uint32_t req_lo = 0, req_hi = 0, ship_lo = 0, ship_hi = 0;
   bool discard = false, skipped = false;

   /* Epoch 1: Draw [0, 4096) with record_exact = true. */
   npt_defer_tracker_sync_epoch(&t, 1);
   npt_defer_tracker_on_map(&t, true);
   npt_defer_tracker_on_unmap(&t, true);
   assert(npt_defer_tracker_plan_ship(&t, width, 0, 4096, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);
   assert(t.exact_count == 1);

   /* Present / Flush / GetData(S_OK) bumps sync_epoch -> 2.
    * Ring-buffer reuse at [0, 4096) with WRITE_NO_OVERWRITE MUST invalidate
    * exact[] and re-upload [0, 4096)! */
   npt_defer_tracker_sync_epoch(&t, 2);
   npt_defer_tracker_on_map(&t, false);
   npt_defer_tracker_on_unmap(&t, false);
   assert(t.exact_count == 0);
   assert(npt_defer_tracker_plan_ship(&t, width, 0, 4096, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(!skipped);

   /* Primitive restart filtering: 16-bit 0xFFFF and 32-bit 0xFFFFFFFF. */
   uint16_t idx16_mixed[] = { 10u, 0xFFFFu, 25u, 12u, 0xFFFFu };
   uint32_t vmin = 0, vmax = 0;
   assert(npt_defer_scan_indices(idx16_mixed, 5, 2, &vmin, &vmax));
   assert(vmin == 10u && vmax == 25u);

   uint16_t idx16_only_restart[] = { 0xFFFFu, 0xFFFFu };
   assert(!npt_defer_scan_indices(idx16_only_restart, 2, 2, &vmin, &vmax));

   uint32_t idx32_mixed[] = { 0xFFFFFFFFu, 5u, 100u, 0xFFFFFFFFu };
   assert(npt_defer_scan_indices(idx32_mixed, 4, 4, &vmin, &vmax));
   assert(vmin == 5u && vmax == 100u);

   uint32_t idx32_only_restart[] = { 0xFFFFFFFFu };
   assert(!npt_defer_scan_indices(idx32_only_restart, 1, 4, &vmin, &vmax));

   /* Exercise full vectors and scalar tails. Zero is a valid index even
    * when every other element is a restart marker. */
   uint16_t words[65];
   uint32_t dwords[65];
   memset(words, 0xff, sizeof(words));
   memset(dwords, 0xff, sizeof(dwords));
   assert(!npt_defer_scan_indices(words, 65, 2, &vmin, &vmax));
   assert(!npt_defer_scan_indices(dwords, 65, 4, &vmin, &vmax));
   words[64] = dwords[64] = 0;
   assert(npt_defer_scan_indices(words, 65, 2, &vmin, &vmax));
   assert(vmin == 0 && vmax == 0);
   assert(npt_defer_scan_indices(dwords, 65, 4, &vmin, &vmax));
   assert(vmin == 0 && vmax == 0);
   words[19] = UINT16_MAX - 1;
   dwords[19] = UINT32_MAX - 1;
   assert(npt_defer_scan_indices(words, 65, 2, &vmin, &vmax));
   assert(vmin == 0 && vmax == UINT16_MAX - 1);
   assert(npt_defer_scan_indices(dwords, 65, 4, &vmin, &vmax));
   assert(vmin == 0 && vmax == UINT32_MAX - 1);
}

static void
test_instancing_elision(void)
{
   /* No instanced elements: never ship instance-0 [off, off+stride). */
   assert(!npt_defer_slot_needs_instance0(true, false, 0u, true, 0, 100, 36));
   assert(!npt_defer_slot_needs_instance0(true, false, 0u, false, 0, 0, 0));

   /* Per-vertex slot filtering: slot 0 is per-vertex, slot 1 is per-instance. */
   const uint32_t pv_slots = 1u << 0;
   const uint32_t inst_slots = 1u << 1;
   assert(npt_defer_slot_needs_vertices(true, pv_slots, 0));
   assert(!npt_defer_slot_needs_vertices(true, pv_slots, 1));
   assert(npt_defer_slot_needs_vertices(false, 0u, 1));

   /* Per-instance slot skipped vertex range, so instance 0 MUST still ship
    * even when first == 0 and count == 36! */
   assert(!npt_defer_slot_needs_instance0(true, true, inst_slots, true, 0, 100, 36));
   assert(npt_defer_slot_needs_instance0(true, true, inst_slots, false, 1, 0, 36));
   assert(npt_defer_slot_needs_instance0(true, true, inst_slots, true, 1, 100, 36));
   assert(!npt_defer_slot_needs_instance0(true, true, inst_slots, true, 1, 0, 36));
   assert(npt_defer_slot_needs_instance0(true, true, inst_slots, false, 1, 0, 0));

   /* Unknown input layout falls back conservatively. */
   assert(npt_defer_slot_needs_instance0(false, true, ~0u, true, 0, 100, 36));
   assert(!npt_defer_slot_needs_instance0(false, true, ~0u, true, 0, 0, 36));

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
      assert(npt_defer_tracker_plan_ship(&t, width, lo, hi, true,
                                         &req_lo, &req_hi, &ship_lo, &ship_hi,
                                         &discard, &skipped));
      npt_defer_tracker_commit_ship(&t, width, req_lo, req_hi, ship_lo, ship_hi, true);
      assert(t.exact_count <= NPT_DEFER_MAX_SPANS);
      assert(t.epoch_count <= NPT_DEFER_MAX_SPANS);
   }

   /* Partial overlap trims already-synced prefix. */
   uint32_t last_lo = 23u * 16384u;
   assert(npt_defer_tracker_plan_ship(&t, width, last_lo + 128u, last_lo + 512u, true,
                                      &req_lo, &req_hi, &ship_lo, &ship_hi,
                                      &discard, &skipped));
   assert(ship_lo == last_lo + 256u);
   assert(ship_hi == last_lo + 512u);

   /* 3. Verify 64-span capacity holds all 48 disjoint spans without eviction. */
   struct npt_defer_tracker t64;
   memset(&t64, 0, sizeof(t64));
   npt_defer_tracker_on_map(&t64, true);
   npt_defer_tracker_on_unmap(&t64, true);
   for (uint32_t i = 0; i < 48u; i++) {
      uint32_t lo = i * 16384u;
      uint32_t hi = lo + 128u;
      assert(npt_defer_tracker_plan_ship(&t64, width * 2u, lo, hi, true,
                                         &req_lo, &req_hi, &ship_lo, &ship_hi,
                                         &discard, &skipped));
      npt_defer_tracker_commit_ship(&t64, width * 2u, req_lo, req_hi, ship_lo, ship_hi, true);
   }
   assert(t64.exact_count == 48u);
   npt_defer_tracker_on_map(&t64, false);
   npt_defer_tracker_on_unmap(&t64, false);
   for (uint32_t i = 0; i < 48u; i++) {
      uint32_t lo = i * 16384u;
      uint32_t hi = lo + 128u;
      assert(!npt_defer_tracker_plan_ship(&t64, width * 2u, lo, hi, true,
                                          &req_lo, &req_hi, &ship_lo, &ship_hi,
                                          &discard, &skipped));
      assert(skipped == true);
   }
}

struct mock_defer_buf {
   _Atomic uint32_t pub_ref;
   bool in_list;
   uint32_t *payload;
};

struct mock_cas_ctx {
   atomic_flag lock;
   struct mock_defer_buf *slots[2000];
   unsigned count;
   bool producer_done;
};

static void
mock_lock(atomic_flag *f)
{
   while (atomic_flag_test_and_set_explicit(f, memory_order_acquire))
      ;
}

static void
mock_unlock(atomic_flag *f)
{
   atomic_flag_clear_explicit(f, memory_order_release);
}

static void *
cas_consumer_thread(void *arg)
{
   struct mock_cas_ctx *ctx = arg;
   for (;;) {
      struct mock_defer_buf *b = NULL;
      bool done = false;
      mock_lock(&ctx->lock);
      for (unsigned i = 0; i < ctx->count; i++) {
         struct mock_defer_buf *cand = ctx->slots[i];
         if (cand && cand->in_list && npt_defer_try_addref_pub(&cand->pub_ref)) {
            cand->in_list = false;
            ctx->slots[i] = NULL;
            b = cand;
            break;
         }
      }
      done = !b && ctx->producer_done;
      mock_unlock(&ctx->lock);
      if (done)
         break;
      if (!b)
         continue;
      assert(*b->payload == 0xdeadbeefu);
      *b->payload = 0xcafebabeu;
      uint32_t prev = atomic_fetch_sub_explicit(&b->pub_ref, 1, memory_order_acq_rel);
      if (prev == 1) {
         free(b->payload);
         free(b);
      }
   }
   return NULL;
}

static void
test_cas_pub_ref_acquire(void)
{
   _Atomic uint32_t ref0 = 0;
   assert(!npt_defer_try_addref_pub(&ref0));
   assert(atomic_load(&ref0) == 0);

   _Atomic uint32_t ref1 = 1;
   assert(npt_defer_try_addref_pub(&ref1));
   assert(atomic_load(&ref1) == 2);

   _Atomic uint32_t ref5 = 5;
   assert(npt_defer_try_addref_pub(&ref5));
   assert(atomic_load(&ref5) == 6);

   struct mock_cas_ctx ctx;
   memset(&ctx, 0, sizeof(ctx));
   atomic_flag_clear(&ctx.lock);

   pthread_t th;
   assert(pthread_create(&th, NULL, cas_consumer_thread, &ctx) == 0);

   for (unsigned i = 0; i < 2000; i++) {
      struct mock_defer_buf *b = malloc(sizeof(*b));
      assert(b != NULL);
      atomic_init(&b->pub_ref, 1);
      b->in_list = true;
      b->payload = malloc(sizeof(uint32_t));
      assert(b->payload != NULL);
      *b->payload = 0xdeadbeefu;

      mock_lock(&ctx.lock);
      ctx.slots[ctx.count++] = b;
      mock_unlock(&ctx.lock);

      if ((i & 7u) == 0)
         sched_yield();

      uint32_t prev = atomic_fetch_sub_explicit(&b->pub_ref, 1, memory_order_acq_rel);
      if (prev == 1) {
         mock_lock(&ctx.lock);
         if (b->in_list) {
            b->in_list = false;
            ctx.slots[i] = NULL;
         }
         mock_unlock(&ctx.lock);
         free(b->payload);
         free(b);
      }
   }

   mock_lock(&ctx.lock);
   ctx.producer_done = true;
   mock_unlock(&ctx.lock);
   pthread_join(th, NULL);
}

static void
test_multi_device_ia_writer_isolation(void)
{
   struct npt_defer_ia_tracker tr;
   memset(&tr, 0, sizeof(tr));

   const void *dev_a = (const void *)0x1000;
   const void *dev_b = (const void *)0x2000;
   void *c1 = (void *)0xa001;
   void *c2 = (void *)0xa002;
   void *c3 = (void *)0xa003;
   void *c1_alias = (void *)0xa011;
   void *cb = (void *)0xb001;

   bool u1 = false, u2 = false, u3 = false, u1_alias = false, ub = false;

   /* 1. VRChat-style 3 D3D11 devices sharing one singleton npt_device. */
   npt_defer_ia_note_writer(&tr, dev_a, 101, c1, &u1);
   npt_defer_ia_note_writer(&tr, dev_a, 102, c2, &u2);
   npt_defer_ia_note_writer(&tr, dev_a, 103, c3, &u3);
   npt_defer_ia_check_draw(&tr, dev_a, 101, c1, &u1);
   npt_defer_ia_check_draw(&tr, dev_a, 102, c2, &u2);
   npt_defer_ia_check_draw(&tr, dev_a, 103, c3, &u3);
   assert(!u1 && !u2 && !u3);

   /* 2. Distinct npt_device with the same d3d11_dev_id is also isolated. */
   npt_defer_ia_note_writer(&tr, dev_b, 101, cb, &ub);
   npt_defer_ia_check_draw(&tr, dev_b, 101, cb, &ub);
   npt_defer_ia_check_draw(&tr, dev_a, 101, c1, &u1);
   assert(!ub && !u1);

   /* 3. Two contexts on the same (dev_a, 101) alias only that device. */
   npt_defer_ia_note_writer(&tr, dev_a, 101, c1_alias, &u1_alias);
   assert(u1_alias);
   npt_defer_ia_check_draw(&tr, dev_a, 101, c1, &u1);
   assert(u1);
   npt_defer_ia_check_draw(&tr, dev_a, 102, c2, &u2);
   npt_defer_ia_check_draw(&tr, dev_a, 103, c3, &u3);
   npt_defer_ia_check_draw(&tr, dev_b, 101, cb, &ub);
   assert(!u2 && !u3 && !ub);

   /* 4. ClearState restores tracking; SwapDeviceContextState marks unknown. */
   npt_defer_ia_reset(&tr, dev_a, 101, c1, false, &u1);
   assert(!u1);
   npt_defer_ia_check_draw(&tr, dev_a, 101, c1, &u1);
   assert(!u1);
   npt_defer_ia_reset(&tr, dev_a, 101, c1, true, &u1);
   assert(u1);

   /* 5. on_ctx_destroy clears writer & marks aliased; on_device_destroy frees slot. */
   npt_defer_ia_on_ctx_destroy(&tr, dev_a, 102, c2);
   bool u2_new = false;
   void *c2_new = (void *)0xa022;
   npt_defer_ia_check_draw(&tr, dev_a, 102, c2_new, &u2_new);
   assert(u2_new);
   npt_defer_ia_on_device_destroy(&tr, dev_a, 102);

   for (uint64_t k = 0; k < 100; k++) {
      bool uk = false;
      void *ck = (void *)(uintptr_t)(0xc000u + k);
      npt_defer_ia_note_writer(&tr, dev_a, 1000u + k, ck, &uk);
      assert(!uk);
      npt_defer_ia_on_ctx_destroy(&tr, dev_a, 1000u + k, ck);
      npt_defer_ia_on_device_destroy(&tr, dev_a, 1000u + k);
   }
   assert(!tr.overflow);

   /* 6. Wildcard d3d11_dev_id == 0 conservatively aliases only its own dev. */
   bool uw = false;
   void *cw = (void *)0xd001;
   npt_defer_ia_note_writer(&tr, dev_a, 0, cw, &uw);
   assert(uw);
   npt_defer_ia_check_draw(&tr, dev_a, 103, c3, &u3);
   assert(u3);
   npt_defer_ia_check_draw(&tr, dev_b, 101, cb, &ub);
   assert(!ub);
}

int
main(void)
{
   test_interval_preservation_and_discard();
   test_bridged_gap_soundness_across_no_overwrite();
   test_ship_all_and_sparse_not_marked_exact();
   test_exact_epoch_invalidation_and_restarts();
   test_instancing_elision();
   test_span_coalescing();
   test_cas_pub_ref_acquire();
   test_multi_device_ia_writer_isolation();
   printf("test_npt_defer_sync: PASS\n");
   return 0;
}
