/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Pure deferred VB/IB interval tracking, instancing elision, and span
 * coalescing helpers. Kept free of Win32/Wine/Mesa types so host unit
 * tests can compile and verify it directly.
 */

#ifndef NPT_DEFER_SYNC_H
#define NPT_DEFER_SYNC_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define NPT_DEFER_MAX_SPANS      64u
#define NPT_DEFER_COALESCE_GAP   4096u
#define NPT_DEFER_BATCH_SIZE     8u
#define NPT_DEFER_MAX_IA_DEVICES 32u

struct npt_defer_ia_slot {
   const void *dev;
   uint64_t d3d11_dev_id;
   void *writer;
   bool aliased;
};

struct npt_defer_ia_tracker {
   struct npt_defer_ia_slot slots[NPT_DEFER_MAX_IA_DEVICES];
   uint32_t count;
   bool overflow;
};

static inline struct npt_defer_ia_slot *
npt_defer_ia_find(struct npt_defer_ia_tracker *t,
                  const void *dev, uint64_t d3d11_dev_id)
{
   for (uint32_t i = 0; i < t->count; i++) {
      if (t->slots[i].dev == dev && t->slots[i].d3d11_dev_id == d3d11_dev_id)
         return &t->slots[i];
   }
   return NULL;
}

static inline struct npt_defer_ia_slot *
npt_defer_ia_alloc(struct npt_defer_ia_tracker *t,
                   const void *dev, uint64_t d3d11_dev_id,
                   void *writer, bool aliased)
{
   if (t->count >= NPT_DEFER_MAX_IA_DEVICES) {
      t->overflow = true;
      return NULL;
   }
   struct npt_defer_ia_slot *s = &t->slots[t->count++];
   s->dev = dev;
   s->d3d11_dev_id = d3d11_dev_id;
   s->writer = writer;
   s->aliased = aliased;
   return s;
}

static inline void
npt_defer_ia_note_writer(struct npt_defer_ia_tracker *t,
                         const void *dev, uint64_t d3d11_dev_id,
                         void *ctx, bool *ctx_unknown)
{
   if (t->overflow || !dev) {
      *ctx_unknown = true;
      return;
   }
   if (d3d11_dev_id == 0) {
      for (uint32_t i = 0; i < t->count; i++) {
         if (t->slots[i].dev == dev) {
            t->slots[i].aliased = true;
            t->slots[i].writer = NULL;
         }
      }
      struct npt_defer_ia_slot *w = npt_defer_ia_find(t, dev, 0);
      if (w) {
         w->writer = ctx;
         w->aliased = true;
      } else {
         (void)npt_defer_ia_alloc(t, dev, 0, ctx, true);
      }
      *ctx_unknown = true;
      return;
   }
   if (npt_defer_ia_find(t, dev, 0)) {
      *ctx_unknown = true;
      return;
   }
   struct npt_defer_ia_slot *s = npt_defer_ia_find(t, dev, d3d11_dev_id);
   if (!s) {
      if (!npt_defer_ia_alloc(t, dev, d3d11_dev_id, ctx, false))
         *ctx_unknown = true;
      return;
   }
   if (s->aliased || (s->writer && s->writer != ctx)) {
      s->aliased = true;
      *ctx_unknown = true;
   }
   s->writer = ctx;
}

static inline void
npt_defer_ia_check_draw(const struct npt_defer_ia_tracker *t,
                        const void *dev, uint64_t d3d11_dev_id,
                        const void *ctx, bool *ctx_unknown)
{
   if (*ctx_unknown)
      return;
   if (t->overflow || !dev || d3d11_dev_id == 0) {
      *ctx_unknown = true;
      return;
   }
   for (uint32_t i = 0; i < t->count; i++) {
      if (t->slots[i].dev != dev)
         continue;
      if (t->slots[i].d3d11_dev_id == 0) {
         *ctx_unknown = true;
         return;
      }
      if (t->slots[i].d3d11_dev_id == d3d11_dev_id &&
          (t->slots[i].aliased ||
           (t->slots[i].writer && t->slots[i].writer != ctx))) {
         *ctx_unknown = true;
         return;
      }
   }
}

static inline void
npt_defer_ia_reset(struct npt_defer_ia_tracker *t,
                   const void *dev, uint64_t d3d11_dev_id,
                   void *ctx, bool unknown, bool *ctx_unknown)
{
   if (t->overflow || !dev) {
      *ctx_unknown = true;
      return;
   }
   if (d3d11_dev_id == 0) {
      for (uint32_t i = 0; i < t->count; i++) {
         if (t->slots[i].dev == dev) {
            t->slots[i].aliased = true;
            t->slots[i].writer = NULL;
         }
      }
      struct npt_defer_ia_slot *w = npt_defer_ia_find(t, dev, 0);
      if (w) {
         w->writer = unknown ? NULL : ctx;
         w->aliased = true;
      } else {
         (void)npt_defer_ia_alloc(t, dev, 0, unknown ? NULL : ctx, true);
      }
      *ctx_unknown = true;
      return;
   }
   if (npt_defer_ia_find(t, dev, 0)) {
      *ctx_unknown = true;
      return;
   }
   struct npt_defer_ia_slot *s = npt_defer_ia_find(t, dev, d3d11_dev_id);
   if (unknown) {
      *ctx_unknown = true;
      if (s) {
         s->writer = NULL;
         s->aliased = true;
      } else {
         (void)npt_defer_ia_alloc(t, dev, d3d11_dev_id, NULL, true);
      }
   } else {
      if (s) {
         *ctx_unknown = false;
         s->writer = ctx;
         s->aliased = false;
      } else {
         s = npt_defer_ia_alloc(t, dev, d3d11_dev_id, ctx, false);
         *ctx_unknown = (s == NULL);
      }
   }
}

static inline void
npt_defer_ia_on_ctx_destroy(struct npt_defer_ia_tracker *t,
                            const void *dev, uint64_t d3d11_dev_id,
                            const void *ctx)
{
   if (!dev)
      return;
   struct npt_defer_ia_slot *s = npt_defer_ia_find(t, dev, d3d11_dev_id);
   if (s && s->writer == ctx) {
      s->writer = NULL;
      s->aliased = true;
   }
}

static inline void
npt_defer_ia_on_device_destroy(struct npt_defer_ia_tracker *t,
                               const void *dev, uint64_t d3d11_dev_id)
{
   if (!dev || d3d11_dev_id == 0)
      return;
   for (uint32_t i = 0; i < t->count; i++) {
      if (t->slots[i].dev == dev && t->slots[i].d3d11_dev_id == d3d11_dev_id) {
         t->slots[i] = t->slots[--t->count];
         break;
      }
   }
}

static inline bool
npt_defer_try_addref_pub(_Atomic uint32_t *pub_ref)
{
   uint32_t pr = atomic_load_explicit(pub_ref, memory_order_acquire);
   while (pr > 0 && !atomic_compare_exchange_weak_explicit(
             pub_ref, &pr, pr + 1,
             memory_order_acq_rel, memory_order_acquire)) {}
   return pr > 0;
}

struct npt_defer_span {
   uint32_t lo;
   uint32_t hi;
};

struct npt_defer_tracker {
   /* Sorted, disjoint intervals of bytes actually drawn and shipped;
    * preserved across D3D11_MAP_WRITE_NO_OVERWRITE until WRITE_DISCARD. */
   struct npt_defer_span exact[NPT_DEFER_MAX_SPANS];
   /* Sorted, disjoint intervals uploaded in the current Unmap epoch
    * (includes <= 4 KiB bridged holes). Reset to exact[] on NO_OVERWRITE
    * so an app legally writing into a bridged hole is never skipped. */
   struct npt_defer_span epoch[NPT_DEFER_MAX_SPANS];
   uint8_t exact_count;
   uint8_t epoch_count;
   bool pend_dirty;
   bool pend_discard;
   uint64_t exact_epoch;
};

struct npt_defer_batch_entry {
   void *buf;
   uint32_t slot;
   uint32_t lo;
   uint32_t hi;
   bool discard;
};

static inline bool
npt_defer_spans_contains(const struct npt_defer_span *spans, uint8_t count,
                         uint32_t lo, uint32_t hi)
{
   for (uint8_t i = 0; i < count; i++) {
      if (spans[i].lo > lo)
         break;
      if (spans[i].hi >= hi)
         return true;
   }
   return false;
}

static inline void
npt_defer_spans_insert(struct npt_defer_span *spans, uint8_t *count,
                       uint32_t lo, uint32_t hi)
{
   if (lo >= hi)
      return;

   uint8_t n = *count;
   uint8_t first = n;
   uint8_t last = 0;
   for (uint8_t i = 0; i < n; i++) {
      if (spans[i].hi < lo)
         continue;
      if (spans[i].lo > hi)
         break;
      if (first == n)
         first = i;
      last = i;
      if (spans[i].lo < lo)
         lo = spans[i].lo;
      if (spans[i].hi > hi)
         hi = spans[i].hi;
   }

   if (first < n) {
      spans[first].lo = lo;
      spans[first].hi = hi;
      uint8_t removed = last - first;
      if (removed) {
         for (uint8_t i = first + 1; (uint8_t)(i + removed) < n; i++)
            spans[i] = spans[i + removed];
         *count = n - removed;
      }
      return;
   }

   if (n == NPT_DEFER_MAX_SPANS) {
      uint8_t evict = 0;
      uint32_t min_len = spans[0].hi - spans[0].lo;
      for (uint8_t i = 1; i < n; i++) {
         uint32_t len = spans[i].hi - spans[i].lo;
         if (len < min_len) {
            min_len = len;
            evict = i;
         }
      }
      for (uint8_t i = evict; (uint8_t)(i + 1) < n; i++)
         spans[i] = spans[i + 1];
      n--;
   }

   uint8_t pos = n;
   while (pos > 0 && spans[pos - 1].lo > lo) {
      spans[pos] = spans[pos - 1];
      pos--;
   }
   spans[pos].lo = lo;
   spans[pos].hi = hi;
   *count = n + 1;
}

static inline void
npt_defer_tracker_sync_epoch(struct npt_defer_tracker *t, uint64_t current_epoch)
{
   if (t->exact_epoch != current_epoch) {
      t->exact_count = 0;
      t->exact_epoch = current_epoch;
   }
}

static inline void
npt_defer_tracker_on_map(struct npt_defer_tracker *t, bool is_discard)
{
   if (is_discard) {
      t->exact_count = 0;
      t->epoch_count = 0;
      t->pend_dirty = false;
      t->pend_discard = false;
      return;
   }

   /* WRITE_NO_OVERWRITE: previously written bytes remain immutable, so
    * keep exact[] intact. Reset epoch[] to exact[] so any <= 4 KiB gap
    * speculatively bridged earlier is not treated as synced if written now. */
   if (t->exact_count)
      memcpy(t->epoch, t->exact, t->exact_count * sizeof(t->exact[0]));
   t->epoch_count = t->exact_count;
}

static inline void
npt_defer_tracker_on_unmap(struct npt_defer_tracker *t, bool is_discard)
{
   t->pend_dirty = true;
   if (is_discard)
      t->pend_discard = true;
}

static inline void
npt_defer_tracker_on_submit_failed(struct npt_defer_tracker *t,
                                   bool had_discard)
{
   t->pend_dirty = true;
   t->pend_discard |= had_discard;
   t->exact_count = 0;
   t->epoch_count = 0;
}

static inline bool
npt_defer_tracker_plan_ship(struct npt_defer_tracker *t, uint32_t width,
                            uint64_t req_lo, uint64_t req_hi,
                            bool record_exact,
                            uint32_t *out_req_lo, uint32_t *out_req_hi,
                            uint32_t *out_ship_lo, uint32_t *out_ship_hi,
                            bool *out_discard, bool *out_skipped)
{
   *out_skipped = false;
   if (!t->pend_dirty || !width)
      return false;
   if (req_hi > width)
      req_hi = width;
   if (req_lo >= req_hi)
      return false;

   const uint32_t lo = (uint32_t)req_lo;
   const uint32_t hi = (uint32_t)req_hi;

   if (!t->pend_discard &&
       npt_defer_spans_contains(t->epoch, t->epoch_count, lo, hi)) {
      if (record_exact)
         npt_defer_spans_insert(t->exact, &t->exact_count, lo, hi);
      *out_skipped = true;
      return false;
   }

   uint32_t ship_lo = lo;
   uint32_t ship_hi = hi;

   if (!t->pend_discard) {
      for (uint8_t k = 0; k < t->epoch_count; k++) {
         if (t->epoch[k].lo <= ship_lo && t->epoch[k].hi > ship_lo)
            ship_lo = t->epoch[k].hi;
      }
      for (uint8_t k = t->epoch_count; k > 0; k--) {
         const struct npt_defer_span *s = &t->epoch[k - 1];
         if (s->lo < ship_hi && s->hi >= ship_hi)
            ship_hi = s->lo;
      }
      if (ship_lo >= ship_hi) {
         if (record_exact)
            npt_defer_spans_insert(t->exact, &t->exact_count, lo, hi);
         *out_skipped = true;
         return false;
      }

      /* Bridge <= NPT_DEFER_COALESCE_GAP holes only to the immediate left and
       * right epoch neighbors so we never jump across an intervening span. */
      uint8_t left = t->epoch_count;
      for (uint8_t k = 0; k < t->epoch_count; k++) {
         if (t->epoch[k].hi <= ship_lo)
            left = k;
         else
            break;
      }
      if (left < t->epoch_count &&
          ship_lo - t->epoch[left].hi <= NPT_DEFER_COALESCE_GAP) {
         ship_lo = t->epoch[left].hi;
      }

      for (uint8_t k = 0; k < t->epoch_count; k++) {
         if (t->epoch[k].lo >= ship_hi) {
            if (t->epoch[k].lo - ship_hi <= NPT_DEFER_COALESCE_GAP)
               ship_hi = t->epoch[k].lo;
            break;
         }
      }
   }

   *out_req_lo = lo;
   *out_req_hi = hi;
   *out_ship_lo = ship_lo;
   *out_ship_hi = ship_hi;
   *out_discard = t->pend_discard;
   return true;
}

static inline void
npt_defer_tracker_commit_ship(struct npt_defer_tracker *t, uint32_t width,
                              uint32_t req_lo, uint32_t req_hi,
                              uint32_t ship_lo, uint32_t ship_hi,
                              bool record_exact)
{
   t->pend_discard = false;
   if (record_exact)
      npt_defer_spans_insert(t->exact, &t->exact_count, req_lo, req_hi);
   npt_defer_spans_insert(t->epoch, &t->epoch_count, ship_lo, ship_hi);
   if (t->epoch_count == 1 && t->epoch[0].lo == 0 && t->epoch[0].hi == width)
      t->pend_dirty = false;
}

static inline bool
npt_defer_ranges_within_gap(uint32_t a_lo, uint32_t a_hi,
                            uint32_t b_lo, uint32_t b_hi, uint32_t gap)
{
   return (a_lo <= b_hi || a_lo - b_hi <= gap) &&
          (b_lo <= a_hi || b_lo - a_hi <= gap);
}

static inline bool
npt_defer_batch_coalesce(struct npt_defer_batch_entry *entries, unsigned *count,
                         void *buf, uint32_t slot, uint32_t lo, uint32_t hi,
                         bool discard, uint32_t *out_lo, uint32_t *out_hi,
                         int64_t *out_byte_delta)
{
   const unsigned n = *count;
   unsigned target = n;
   for (unsigned i = 0; i < n; i++) {
      if (entries[i].buf == buf && entries[i].slot == slot &&
          npt_defer_ranges_within_gap(entries[i].lo, entries[i].hi, lo, hi,
                                      NPT_DEFER_COALESCE_GAP)) {
         target = i;
         break;
      }
   }
   if (target == n)
      return false;

   uint64_t old_sum = (uint64_t)(entries[target].hi - entries[target].lo);
   if (lo < entries[target].lo)
      entries[target].lo = lo;
   if (hi > entries[target].hi)
      entries[target].hi = hi;
   entries[target].discard |= discard;

   /* Bridge any other queued entries for the same (buf, slot) now within gap. */
   bool merged_any;
   unsigned cur_n = n;
   do {
      merged_any = false;
      for (unsigned k = 0; k < cur_n; k++) {
         if (k == target)
            continue;
         if (entries[k].buf == buf && entries[k].slot == slot &&
             npt_defer_ranges_within_gap(entries[target].lo, entries[target].hi,
                                         entries[k].lo, entries[k].hi,
                                         NPT_DEFER_COALESCE_GAP)) {
            old_sum += (uint64_t)(entries[k].hi - entries[k].lo);
            if (entries[k].lo < entries[target].lo)
               entries[target].lo = entries[k].lo;
            if (entries[k].hi > entries[target].hi)
               entries[target].hi = entries[k].hi;
            entries[target].discard |= entries[k].discard;
            for (unsigned m = k; m + 1 < cur_n; m++)
               entries[m] = entries[m + 1];
            cur_n--;
            if (k < target)
               target--;
            merged_any = true;
            break;
         }
      }
   } while (merged_any);

   *count = cur_n;
   *out_lo = entries[target].lo;
   *out_hi = entries[target].hi;
   *out_byte_delta =
      (int64_t)(entries[target].hi - entries[target].lo) - (int64_t)old_sum;
   return true;
}

static inline bool
npt_defer_scan_indices(const void *p, uint32_t count, uint32_t isz,
                       uint32_t *vmin, uint32_t *vmax)
{
   if (!p || !count)
      return false;

   uint32_t mn = UINT32_MAX, mx = 0;
   bool found = false;
   if (isz == 2u) {
      const uint16_t *ix = (const uint16_t *)p;
      for (uint32_t k = 0; k < count; k++) {
         const uint16_t v = ix[k];
         if (v == 0xFFFFu)
            continue;
         found = true;
         if (v < mn) mn = v;
         if (v > mx) mx = v;
      }
   } else if (isz == 4u) {
      const uint32_t *ix = (const uint32_t *)p;
      for (uint32_t k = 0; k < count; k++) {
         const uint32_t v = ix[k];
         if (v == 0xFFFFFFFFu)
            continue;
         found = true;
         if (v < mn) mn = v;
         if (v > mx) mx = v;
      }
   } else {
      return false;
   }

   if (!found)
      return false;
   *vmin = mn;
   *vmax = mx;
   return true;
}

static inline bool
npt_defer_slot_needs_vertices(bool il_known, uint32_t per_vertex_slots,
                              unsigned slot)
{
   if (!il_known || slot >= 32u)
      return true;
   return (per_vertex_slots & (1u << slot)) != 0;
}

static inline bool
npt_defer_slot_needs_instance0(bool il_known, bool has_instanced_elements,
                               uint32_t instanced_slots,
                               bool slot_ships_vertices, unsigned slot,
                               uint64_t first, uint64_t count)
{
   if (slot < 32u && il_known &&
       (!has_instanced_elements || !(instanced_slots & (1u << slot))))
      return false;
   return !slot_ships_vertices || !count || first != 0;
}

static inline bool
npt_defer_indexed_is_dense(uint32_t vmin, uint32_t vmax, uint32_t index_count)
{
   if (vmax < vmin || !index_count)
      return false;
   const uint64_t span = (uint64_t)vmax - (uint64_t)vmin + 1ull;
   return span <= (uint64_t)index_count;
}

static inline bool
npt_defer_draw_is_bounded(bool il_known, bool has_instanced_elements,
                          uint32_t instance_count, uint32_t start_instance)
{
   return (instance_count <= 1u && start_instance == 0u) ||
          (il_known && !has_instanced_elements);
}

#endif /* NPT_DEFER_SYNC_H */
