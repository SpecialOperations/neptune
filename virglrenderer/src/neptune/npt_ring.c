/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "npt_ring.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifndef _WIN32
#include <sys/resource.h>

#if defined(__APPLE__)
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/qos.h>

#define NPT_OS_SYNC_NONE 0x00000000u
#define NPT_OS_CLOCK_MACH_ABSOLUTE_TIME 32u
#define NPT_RING_WAKE_SLEEPING (1u << 0)
#define NPT_RING_WAKE_NOTIFY   (1u << 1)
#define NPT_RING_WAKE_FEEDBACK (1u << 2)
#define NPT_RING_WAKE_SEQ_STEP (1u << 3)
typedef int (*PFN_os_sync_wait_on_address_with_timeout)(
   void *addr, uint64_t value, size_t size, uint32_t flags,
   uint32_t clockid, uint64_t timeout_ns);
typedef int (*PFN_os_sync_wake_by_address_any)(
   void *addr, size_t size, uint32_t flags);

static PFN_os_sync_wait_on_address_with_timeout pfn_os_sync_wait;
static PFN_os_sync_wake_by_address_any pfn_os_sync_wake;
static once_flag npt_os_sync_once = ONCE_FLAG_INIT;
static once_flag npt_ring_timebase_once = ONCE_FLAG_INIT;
static mach_timebase_info_data_t npt_ring_timebase;

static void
npt_os_sync_resolve(void)
{
   pfn_os_sync_wait =
      (PFN_os_sync_wait_on_address_with_timeout)(uintptr_t)
         dlsym(RTLD_DEFAULT, "os_sync_wait_on_address_with_timeout");
   pfn_os_sync_wake =
      (PFN_os_sync_wake_by_address_any)(uintptr_t)
         dlsym(RTLD_DEFAULT, "os_sync_wake_by_address_any");
}

static void
npt_ring_timebase_init(void)
{
   mach_timebase_info(&npt_ring_timebase);
   if (!npt_ring_timebase.numer || !npt_ring_timebase.denom) {
      npt_ring_timebase.numer = 1;
      npt_ring_timebase.denom = 1;
   }
}
#endif
#endif

static once_flag npt_zerocopy_once = ONCE_FLAG_INIT;
static bool npt_ring_trusted_zerocopy;
static once_flag npt_spin_budget_once = ONCE_FLAG_INIT;
static uint64_t npt_ring_max_spin_ns = 72000ull;

static void
npt_zerocopy_init(void)
{
   const char *e = getenv("NPT_TRUSTED_GUEST_ZEROCOPY");
   npt_ring_trusted_zerocopy = (e && e[0] == '1');
}

static void
npt_spin_budget_init(void)
{
   const char *e = getenv("NPT_RING_MAX_SPIN_NS");
   if (e && e[0] >= '0' && e[0] <= '9') {
      char *end = NULL;
      errno = 0;
      unsigned long long v = strtoull(e, &end, 10);
      if (errno == 0 && end != e && *end == '\0') {
         if (v > 1000000ull)
            v = 1000000ull;
         npt_ring_max_spin_ns = (uint64_t)v;
      }
   }
}

#include "npt_context.h"
#include "npt_cs.h"
#include "npt_feedback.h"  /* NPT_FEEDBACK_POLL_INTERVAL_NS */
#include "npt_library.h"   /* struct npt_d3d_library (workaround_flags) */
#include "npt_overrides.h"
#include "npt_profile.h"
#include "npt_resource.h"
#include "npt_dispatch.h"
#include "neptune-protocol/npt_protocol_host_dispatch.h"

static inline void *
get_resource_pointer(const struct npt_resource *res, size_t offset)
{
   assert(offset < res->size);
   return res->u.data + offset;
}

static void
npt_ring_init_extra(struct npt_ring *ring, const struct npt_ring_layout *layout)
{
   struct npt_ring_extra *extra = &ring->extra;

   extra->offset = layout->extra.begin;
   extra->region = npt_region_make_relative(&layout->extra);
}

static void
npt_ring_init_buffer(struct npt_ring *ring, const struct npt_ring_layout *layout)
{
   struct npt_ring_buffer *buf = &ring->buffer;

   buf->size = npt_region_size(&layout->buffer);
   assert(util_is_power_of_two_nonzero(buf->size));
   buf->mask = buf->size - 1;
   buf->cur = 0;
   buf->data = get_resource_pointer(layout->resource, layout->buffer.begin);
}

static bool
npt_ring_init_control(struct npt_ring *ring, const struct npt_ring_layout *layout)
{
   struct npt_ring_control *ctrl = &ring->control;

   ctrl->head = get_resource_pointer(layout->resource, layout->head.begin);
   ctrl->tail = get_resource_pointer(layout->resource, layout->tail.begin);
   ctrl->status = get_resource_pointer(layout->resource, layout->status.begin);
   ctrl->heartbeat = NULL;
   if (layout->buffer.begin >= NPT_RING_HEARTBEAT_OFFSET + sizeof(uint64_t) &&
       layout->status.end <= NPT_RING_HEARTBEAT_OFFSET &&
       NPT_RING_HEARTBEAT_OFFSET + sizeof(uint64_t) <= layout->resource->size) {
      ctrl->heartbeat = (volatile _Atomic uint64_t *)get_resource_pointer(
         layout->resource, NPT_RING_HEARTBEAT_OFFSET);
   }

   /* head, status, and heartbeat are host-owned: reject pre-populated values. */
   if (*ctrl->head || *ctrl->status || (ctrl->heartbeat && *ctrl->heartbeat)) {
      npt_log("ring: res %u head@%u=0x%08x status@%u=0x%08x tail@%u=0x%08x "
              "not zero at create (stale ring memory or aliased blob)",
              layout->resource->res_id, (unsigned)layout->head.begin,
              *ctrl->head, (unsigned)layout->status.begin, *ctrl->status,
              (unsigned)layout->tail.begin, *ctrl->tail);
      return false;
   }

   return true;
}

static void
npt_ring_store_head(struct npt_ring *ring, uint32_t ring_head)
{
   atomic_store_explicit(ring->control.head, ring_head, memory_order_release);
}

static inline void
npt_ring_flush_head(struct npt_ring *ring, uint32_t cur_ring_head)
{
   if (cur_ring_head == ring->published_head)
      return;
   npt_ring_store_head(ring, cur_ring_head);
   npt_context_on_ring_seqno_update(ring->context, ring->id, cur_ring_head);
   ring->published_head = cur_ring_head;
}

static uint32_t
npt_ring_load_tail(const struct npt_ring *ring)
{
   return atomic_load_explicit(ring->control.tail, memory_order_acquire);
}

static void
npt_ring_unset_status_bits(struct npt_ring *ring, uint32_t mask)
{
   atomic_fetch_and_explicit(ring->control.status, ~mask, memory_order_seq_cst);
}

static void
npt_ring_read_buffer(struct npt_ring *ring, void *data, uint32_t size)
{
   struct npt_ring_buffer *buf = &ring->buffer;

   const size_t offset = buf->cur & buf->mask;
   assert(size <= buf->size);
   if (offset + size <= buf->size) {
      memcpy(data, buf->data + offset, size);
   } else {
      const size_t s = buf->size - offset;
      memcpy(data, buf->data + offset, s);
      memcpy((uint8_t *)data + s, buf->data, size - s);
   }

   buf->cur += size;
}

/* dispatch.data stays pointing at the context so override functions
 * recover it the same way from either dispatch path. */
static void
npt_ring_init_dispatch(struct npt_ring *ring, struct npt_context *ctx)
{
   ring->context = ctx;
   ring->dispatch = ctx->dispatch;
   ring->dispatch.encoder = &ring->encoder;
   ring->dispatch.decoder = &ring->decoder;
}

struct npt_ring *
npt_ring_create(const struct npt_ring_layout *layout,
                struct npt_context *ctx,
                uint64_t idle_timeout)
{
   struct npt_ring *ring = calloc(1, sizeof(*ring));
   if (!ring)
      return NULL;

   ring->resource = layout->resource;

   if (!npt_ring_init_control(ring, layout))
      goto err_init_control;

   npt_ring_init_buffer(ring, layout);
   npt_ring_init_extra(ring, layout);

   ring->cmd = malloc(ring->buffer.size);
   if (!ring->cmd)
      goto err_cmd_malloc;

   if (npt_cs_decoder_init(&ring->decoder, &ctx->cs_fatal_error))
      goto err_cs_decoder_init;

   if (npt_cs_encoder_init(&ring->encoder, &ctx->cs_fatal_error))
      goto err_cs_encoder_init;

   npt_ring_init_dispatch(ring, ctx);

   ring->idle_timeout = idle_timeout;

   if (mtx_init(&ring->mutex, mtx_plain) != thrd_success)
      goto err_mtx_init;

   if (cnd_init(&ring->cond) != thrd_success)
      goto err_cond_init;

   ring->virtqueue_seqno = 0;

   /* Safe to call unconditionally; no-op when profiling is disabled. */
   npt_profile_register_ring(ring);

   return ring;

err_cond_init:
   mtx_destroy(&ring->mutex);
err_mtx_init:
   npt_cs_encoder_fini(&ring->encoder);
err_cs_encoder_init:
   npt_cs_decoder_fini(&ring->decoder);
err_cs_decoder_init:
   free(ring->cmd);
err_cmd_malloc:
err_init_control:
   free(ring);
   return NULL;
}

void
npt_ring_destroy(struct npt_ring *ring)
{
   list_del(&ring->head);

   assert(!ring->started);
   npt_profile_unregister_ring(ring);
   npt_cs_decoder_fini(&ring->decoder);
   npt_cs_encoder_fini(&ring->encoder);
   mtx_destroy(&ring->mutex);
   cnd_destroy(&ring->cond);
   free(ring->cmd);
   free(ring);
}

void
npt_ring_store_virtqueue_seqno(struct npt_ring *ring, uint64_t seqno)
{
   /* Monotonic.  Broadcast, not signal: the idle wait and every
    * wait_virtqueue_seqno waiter share this mutex/cond and test
    * different predicates, so a single wake could land on a waiter that
    * just sleeps again and swallow it. */
   mtx_lock(&ring->mutex);
   if (seqno > ring->virtqueue_seqno)
      ring->virtqueue_seqno = seqno;
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
}

bool
npt_ring_wait_virtqueue_seqno(struct npt_ring *ring, uint64_t seqno)
{
   bool ok = true;
   mtx_lock(&ring->mutex);
   while (ok && ring->started && !ring->context->cs_fatal_error &&
          ring->virtqueue_seqno < seqno)
      ok = cnd_wait(&ring->cond, &ring->mutex) == thrd_success;
   const bool stopped = !ring->started || ring->context->cs_fatal_error;
   mtx_unlock(&ring->mutex);

   return ok && !stopped;
}

static inline uint64_t
npt_ring_spin_clock_now(void)
{
#if defined(__APPLE__)
   return mach_absolute_time();
#else
   return npt_ring_now();
#endif
}

static inline uint64_t
npt_ring_spin_ns_to_ticks(uint64_t ns)
{
#if defined(__APPLE__)
   call_once(&npt_ring_timebase_once, npt_ring_timebase_init);
   if (npt_ring_timebase.numer == npt_ring_timebase.denom)
      return ns;
   return (uint64_t)(((__uint128_t)ns * npt_ring_timebase.denom) /
                     npt_ring_timebase.numer);
#else
   return ns;
#endif
}

static inline uint64_t
npt_ring_now(void)
{
#if defined(__APPLE__)
   return npt_profile_now_ns();
#else
   const uint64_t ns_per_sec = 1000000000llu;
   struct timespec now;
   if (clock_gettime(CLOCK_MONOTONIC, &now))
      return 0;
   return ns_per_sec * now.tv_sec + now.tv_nsec;
#endif
}

/* Feedback entries owe the idle-gap poll an advance.  A fence entry
 * clears itself once GetCompletedValue catches up to the signalled
 * target, so a nonzero count means a poll really is outstanding rather
 * than merely "a fence is registered". */
static bool
npt_ring_feedback_pending(const struct npt_context *ctx)
{
   return atomic_load_explicit((_Atomic uint32_t *)&ctx->feedback.pending_count,
                               memory_order_relaxed) != 0;
}

/* Bounded wait on ring->cond with a relative timeout.  Caller holds
 * ring->mutex.
 *
 * c11 cnd_timedwait takes an absolute CLOCK_REALTIME deadline, so a
 * backward wall-clock step lands the deadline that far in the future --
 * and while a feedback poll is owed, that timeout is the only thing that
 * will publish the value a guest thread is blocked on.  Both platform
 * primitives below take a relative timeout off a clock that cannot step.
 * The portable fallback is the c11 one and keeps that exposure. */
static void
npt_ring_cond_wait_ns(struct npt_ring *ring, uint64_t ns)
{
#if defined(_WIN32)
   SleepConditionVariableCS(&ring->cond, &ring->mutex,
                            (DWORD)(ns / 1000000ull));
#else
   const uint64_t ns_per_sec = 1000000000ull;
#if defined(__APPLE__)
   const struct timespec rel = {
      .tv_sec = (time_t)(ns / ns_per_sec),
      .tv_nsec = (long)(ns % ns_per_sec),
   };
   pthread_cond_timedwait_relative_np(&ring->cond, &ring->mutex, &rel);
#else
   struct timespec ts;
   timespec_get(&ts, TIME_UTC);
   ts.tv_sec += (time_t)(ns / ns_per_sec);
   ts.tv_nsec += (long)(ns % ns_per_sec);
   if (ts.tv_nsec >= (long)ns_per_sec) {
      ts.tv_sec += 1;
      ts.tv_nsec -= (long)ns_per_sec;
   }
   cnd_timedwait(&ring->cond, &ring->mutex, &ts);
#endif
#endif
}

static inline void
npt_ring_pause_cpu(void)
{
#if defined(__aarch64__) || defined(_M_ARM64)
   __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
   __builtin_ia32_pause();
#endif
}

static bool
npt_ring_submit_cmd(struct npt_ring *ring,
                    const uint8_t *buffer,
                    size_t size,
                    uint32_t ring_head)
{
   struct npt_cs_decoder *dec = &ring->decoder;
   if (npt_cs_decoder_get_fatal(dec)) {
      npt_log("ring_submit_cmd: early bail due to fatal decoder state");
      return false;
   }

   npt_cs_decoder_set_buffer_stream(dec, buffer, size);
   const bool prof_enabled = npt_profile_enabled();
   npt_profile_record_read(&ring->profile, (uint32_t)size);
   const uint32_t batch_tail = npt_ring_load_tail(ring);
   const bool wait_ring_active =
      atomic_load_explicit(&ring->context->wait_ring.id,
                           memory_order_acquire) == ring->id;

   while (npt_cs_decoder_has_command(dec)) {
      struct npt_command_header peek;
      npt_cs_decoder_peek(dec, sizeof(peek), &peek, sizeof(peek));
      if (npt_cs_decoder_get_fatal(dec)) {
         npt_cs_decoder_reset(dec);
         return false;
      }
      const uint32_t cmd_type = peek.cmd_type;
      const bool is_reply_cmd = (peek.cmd_flags & NPT_CMD_FLAG_REPLY) != 0;
      const bool is_wait_cmd =
         cmd_type == NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                             NPT_TRANSPORT_RING_WAIT_VQ_SEQNO) ||
         cmd_type == NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                             NPT_TRANSPORT_RING_WAIT_SEQNO) ||
         cmd_type == NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE,
                                             NPT_TRANSPORT_RESOURCE_MAP) ||
         cmd_type == NPT_CMD_TYPE(255u, NPT_IFACE_ID_IDXGIKeyedMutex,
                                  NPT_METHOD_IDXGIKeyedMutex_AcquireSync);
      const bool is_flush_cmd =
         cmd_type == NPT_CMD_TYPE(255u, NPT_IFACE_ID_ID3D11DeviceContext,
                                  NPT_METHOD_ID3D11DeviceContext_Flush) ||
         cmd_type == NPT_CMD_TYPE(255u, NPT_IFACE_ID_ID3D11DeviceContext,
                                  NPT_METHOD_ID3D11DeviceContext_FinishCommandList) ||
         cmd_type == NPT_CMD_TYPE(255u, NPT_IFACE_ID_ID3D11DeviceContext3,
                                  NPT_METHOD_ID3D11DeviceContext3_Flush1);

      if (is_reply_cmd || is_wait_cmd || is_flush_cmd)
         npt_ring_flush_head(ring, ring_head + (uint32_t)(dec->cur - buffer));

      const uint64_t t0 = prof_enabled ? npt_profile_now_ns() : 0;

      ring->encoder.wrote_reply = false;
      if (!npt_context_dispatch_one_command(ring->context, &ring->dispatch,
                                            dec, &ring->encoder)) {
         npt_log("ring_submit_cmd: dispatch failed");
         npt_cs_decoder_reset(dec);
         return false;
      }

      if (prof_enabled) {
         const uint64_t dispatch_ns = npt_profile_now_ns() - t0;
         npt_profile_record_dispatch(&ring->profile, cmd_type, dispatch_ns);
         npt_profile_maybe_dump(&ring->profile);
      }

      /* Batch head stores to avoid per-command release+seqno traffic unless
       * a reply was written, a sync/flush barrier crossed, >= 8 KiB progressed,
       * free ring space drops below 25%, or another ring waits on our seqno. */
      const uint32_t cur_ring_head = ring_head + (uint32_t)(dec->cur - buffer);
      const uint32_t pending_bytes = batch_tail - ring->published_head;
      if (ring->encoder.wrote_reply || is_reply_cmd || is_flush_cmd ||
          (uint32_t)(cur_ring_head - ring->published_head) >= 8192u ||
          pending_bytes >= (ring->buffer.size * 3u) / 4u ||
          wait_ring_active) {
         npt_ring_flush_head(ring, cur_ring_head);
      }

      /* A sustained batch keeps the ring busy for seconds at a time, so
       * publishing feedback only once the ring drains would freeze the
       * guest-visible fence values and stall every guest wait keyed on them.
       * This runs on the dispatch thread, keeping the host D3D11 context
       * single-threaded; the poll rate-limits itself and early-outs when
       * nothing is pending. */
      npt_feedback_poll(ring->context, &ring->feedback_poll_skip);
   }

   npt_ring_flush_head(ring, ring_head + (uint32_t)size);
   npt_cs_decoder_reset(dec);
   return true;
}

static int
npt_ring_thread(void *arg)
{
   struct npt_ring *ring = arg;
   struct npt_context *ctx = ring->context;
   char thread_name[16];

   snprintf(thread_name, ARRAY_SIZE(thread_name), "npt-ring-%d", ctx->ctx_id);
   u_thread_setname(thread_name);

#if defined(__APPLE__)
   /* Darwin has no per-thread nice: setpriority(PRIO_PROCESS, 0, ...)
    * is process-wide here (the "0 means calling thread" behaviour the
    * guest value is meant for is a Linux extension), so honouring the
    * guest's nice would renice the WHOLE render server -- every ring of
    * every context in it -- on behalf of one guest thread.  Set the QoS
    * class instead: it is per-thread and it, not nice, is what decides
    * scheduling band and timer coalescing on macOS.
    *
    * USER_INTERACTIVE because this thread is on the frame's critical
    * path (guest recording blocks on ring space while it drains, and
    * command-buffer commits are only as timely as this loop).  Setting
    * it explicitly also stops the render server from inheriting a
    * background QoS from whatever launched QEMU. */
   {
      const int qos_rc =
         pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
      static _Atomic bool qos_logged;
      if (!atomic_exchange(&qos_logged, true)) {
         qos_class_t got = QOS_CLASS_UNSPECIFIED;
         pthread_get_qos_class_np(pthread_self(), &got, NULL);
         npt_log("ring thread QoS: set rc=%d, effective class=0x%x "
                 "(USER_INTERACTIVE=0x%x)", qos_rc, (unsigned)got,
                 (unsigned)QOS_CLASS_USER_INTERACTIVE);
      }
   }
#elif !defined(_WIN32)
   if (ring->prio_valid) {
      errno = 0;
      if (setpriority(PRIO_PROCESS, 0, ring->prio) == -1 && errno) {
#ifdef DEBUG
         /* Non-fatal; needs CAP_SYS_NICE for a negative nice value. */
         npt_log("ring thread setpriority(%d) failed: %d",
                 ring->prio, errno);
#endif
      }
   }
#endif

   call_once(&npt_zerocopy_once, npt_zerocopy_init);
   call_once(&npt_spin_budget_once, npt_spin_budget_init);

   /* Cap adaptive empty-ring spin to <= 72 us (overridable via NPT_RING_MAX_SPIN_NS). */
   const uint64_t max_spin_ns =
      ring->idle_timeout < npt_ring_max_spin_ns ? ring->idle_timeout : npt_ring_max_spin_ns;
   const uint64_t spin_budget_ticks = npt_ring_spin_ns_to_ticks(max_spin_ns);
   const uint64_t safety_sleep_ns = 10ull * 1000ull * 1000ull;
   uint64_t spin_start_ticks = 0;
   uint64_t last_gc_ns = 0;
   uint32_t spin_iter = 0;
   bool spin_armed = false;
   bool in_idle = false;
   int ret = 0;

   while (atomic_load_explicit(&ring->started, memory_order_acquire)) {
      /* Check cmd_size BEFORE any clock call or idle transition. */
      const uint32_t cmd_size = npt_ring_load_tail(ring) - ring->buffer.cur;
      if (likely(cmd_size != 0)) {
         if (cmd_size > ring->buffer.size) {
            npt_log("%s: cmd_size(%u) > ring->buffer.size(%u)", __func__, cmd_size,
                    ring->buffer.size);
            ret = -EINVAL;
            break;
         }

         const uint32_t ring_head = ring->buffer.cur;
         const uint32_t offset = ring_head & ring->buffer.mask;
         const uint8_t *cmd_buf;
         if (npt_ring_trusted_zerocopy && offset + cmd_size <= ring->buffer.size) {
            cmd_buf = ring->buffer.data + offset;
            ring->buffer.cur += cmd_size;
         } else {
            npt_ring_read_buffer(ring, ring->cmd, cmd_size);
            cmd_buf = ring->cmd;
         }

         if (!npt_ring_submit_cmd(ring, cmd_buf, cmd_size, ring_head)) {
            ret = -EINVAL;
            break;
         }

         spin_iter = 0;
         spin_armed = false;
         in_idle = false;
         continue;
      }

      if (in_idle || (spin_iter & 31u) == 0u) {
         /* Buffer empty.  Catch a driver bug where the guest waits on a
          * seqno this ring can't reach (lockless fast guard on ctx). */
         uint32_t wait_ring_seqno = 0;
         if (npt_context_get_wait_ring_seqno(ctx, ring->id,
                                             &wait_ring_seqno)) {
            const uint32_t ring_tail = npt_ring_load_tail(ring);
            if (unlikely(!npt_seqno_ge(ring_tail, wait_ring_seqno))) {
               npt_log("%s: ring seqno(%u) unable to reach wait seqno(%u)",
                       __func__, ring_tail, wait_ring_seqno);
               ret = -EINVAL;
               break;
            }
         }

         /* Drain pending feedback while idle (no-op unless pending_count > 0). */
         npt_feedback_poll_interval(ctx, NPT_FEEDBACK_POLL_IDLE_INTERVAL_NS);
      }

      if (!in_idle && spin_budget_ticks > 0) {
         if ((spin_iter & 31u) == 0u) {
            const uint64_t now_ticks = npt_ring_spin_clock_now();
            if (!spin_armed) {
               spin_start_ticks = now_ticks;
               spin_armed = true;
            } else if (now_ticks - spin_start_ticks >= spin_budget_ticks) {
               in_idle = true;
            }
         }
         if (!in_idle) {
            const uint64_t relax_t0 =
               npt_profile_enabled() ? npt_profile_now_ns() : 0;
            npt_ring_pause_cpu();
            spin_iter++;
            if (npt_profile_enabled())
               npt_profile_record_relax(&ring->profile,
                                        npt_profile_now_ns() - relax_t0);
            continue;
         }
      }

      /* Idle wait regime.  Rate-limit pool GC to every >= 100 ms. */
      const uint64_t gc_now = npt_ring_now();
      if (gc_now - last_gc_ns >= 100000000ull) {
         last_gc_ns = gc_now;
         npt_staging_pool_gc(ctx, gc_now);
         npt_shared_handles_gc(ctx, gc_now);
      }

      const uint64_t idle_t0 =
         npt_profile_enabled() ? npt_profile_now_ns() : 0;
      bool notified = false;
      bool waited = false;
      bool slept_private = false;

#if defined(__APPLE__)
      if (atomic_load_explicit(&ring->private_wake, memory_order_acquire) &&
          pfn_os_sync_wait) {
         slept_private = true;
         const bool poll_owed = npt_ring_feedback_pending(ctx);

         uint32_t cur_state =
            atomic_load_explicit(&ring->wake_state, memory_order_relaxed);
         uint32_t expected_state;
         do {
            expected_state =
               (cur_state & ~(NPT_RING_WAKE_NOTIFY | NPT_RING_WAKE_FEEDBACK)) |
               NPT_RING_WAKE_SLEEPING;
         } while (!atomic_compare_exchange_weak_explicit(
            &ring->wake_state, &cur_state, expected_state,
            memory_order_seq_cst, memory_order_relaxed));

         npt_ring_set_status_bits(ring, NPT_RING_STATUS_IDLE_BIT);

         const bool has_cmd = npt_ring_load_tail(ring) != ring->buffer.cur;
         const bool stopped =
            !atomic_load_explicit(&ring->started, memory_order_acquire);
         notified = (cur_state & NPT_RING_WAKE_NOTIFY) != 0u;

         if (!has_cmd && !stopped && !notified &&
             !(cur_state & NPT_RING_WAKE_FEEDBACK)) {
            waited = true;
            const uint64_t timeout_ns =
               poll_owed ? NPT_FEEDBACK_IDLE_WAIT_NS : safety_sleep_ns;
            int wrc = pfn_os_sync_wait(&ring->wake_state, expected_state,
                                       sizeof(uint32_t), NPT_OS_SYNC_NONE,
                                       NPT_OS_CLOCK_MACH_ABSOLUTE_TIME,
                                       timeout_ns);
            if (wrc < 0 && errno != ETIMEDOUT && errno != EINTR && errno != EFAULT) {
               atomic_store_explicit(&ring->private_wake, false,
                                     memory_order_release);
               slept_private = false;
            }
         }

         const uint32_t wake_after = atomic_fetch_and_explicit(
            &ring->wake_state, ~NPT_RING_WAKE_SLEEPING, memory_order_acq_rel);
         npt_ring_unset_status_bits(ring, NPT_RING_STATUS_IDLE_BIT);
         if ((wake_after & NPT_RING_WAKE_NOTIFY) ||
             npt_ring_load_tail(ring) != ring->buffer.cur)
            notified = true;
         if (waited && npt_profile_enabled())
            npt_profile_record_idle_wait(&ring->profile,
                                         npt_profile_now_ns() - idle_t0);
         if (!atomic_load_explicit(&ring->started, memory_order_acquire))
            break;
      }
#endif
      if (!slept_private) {
         mtx_lock(&ring->mutex);
         ring->pending_notify = false;
         const bool poll_owed =
            ring->feedback_notify || npt_ring_feedback_pending(ctx);
         ring->feedback_notify = false;

         npt_ring_set_status_bits(ring, NPT_RING_STATUS_IDLE_BIT);
         const bool wait = ring->buffer.cur == npt_ring_load_tail(ring);
         if (wait && ring->started) {
            waited = true;
            npt_ring_cond_wait_ns(
               ring, poll_owed ? NPT_FEEDBACK_IDLE_WAIT_NS : safety_sleep_ns);
         }
         npt_ring_unset_status_bits(ring, NPT_RING_STATUS_IDLE_BIT);
         notified = ring->pending_notify;
         mtx_unlock(&ring->mutex);

         if (waited && npt_profile_enabled())
            npt_profile_record_idle_wait(&ring->profile,
                                         npt_profile_now_ns() - idle_t0);
         if (!ring->started)
            break;
      }

      if (notified) {
         spin_iter = 0;
         spin_armed = false;
         in_idle = false;
      }
   }

   if (ret < 0) {
      npt_ring_set_status_bits(ring, NPT_RING_STATUS_FATAL_BIT);
      npt_context_on_ring_fatal(ring->context);
   }

   return ret;
}

#if defined(__APPLE__)
static void
npt_ring_private_wake_host(struct npt_ring *ring, uint32_t wake_bits)
{
   uint32_t cur = atomic_load_explicit(&ring->wake_state, memory_order_relaxed);
   uint32_t next;
   do {
      next = (cur | wake_bits) + NPT_RING_WAKE_SEQ_STEP;
   } while (!atomic_compare_exchange_weak_explicit(
      &ring->wake_state, &cur, next,
      memory_order_seq_cst, memory_order_relaxed));

   if ((cur & NPT_RING_WAKE_SLEEPING) && pfn_os_sync_wake)
      pfn_os_sync_wake(&ring->wake_state, sizeof(uint32_t), NPT_OS_SYNC_NONE);
}
#endif

void
npt_ring_start(struct npt_ring *ring)
{
   int ret;

   assert(!ring->started);
#if defined(__APPLE__)
   call_once(&npt_os_sync_once, npt_os_sync_resolve);
   call_once(&npt_ring_timebase_once, npt_ring_timebase_init);
   if (pfn_os_sync_wait && pfn_os_sync_wake && !getenv("NPT_DISABLE_PRIVATE_WAKE"))
      atomic_store_explicit(&ring->private_wake, true, memory_order_release);
#endif
   atomic_store_explicit(&ring->started, true, memory_order_release);
   ret = thrd_create(&ring->thread, npt_ring_thread, ring);
   if (ret != thrd_success)
      atomic_store_explicit(&ring->started, false, memory_order_release);
}

bool
npt_ring_stop(struct npt_ring *ring)
{
   mtx_lock(&ring->mutex);
   /* Nothing to join: ring->thread is only valid once npt_ring_start
    * has run, and joining the zero value would fault. */
   if (!ring->started) {
      mtx_unlock(&ring->mutex);
      return true;
   }
   if (thrd_equal(ring->thread, thrd_current())) {
      mtx_unlock(&ring->mutex);
      return false;
   }
   atomic_store_explicit(&ring->started, false, memory_order_release);
   /* Broadcast: any wait_virtqueue_seqno waiter (and condvar fallback)
    * observes the cleared started flag. */
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
#if defined(__APPLE__)
   if (atomic_load_explicit(&ring->private_wake, memory_order_acquire))
      npt_ring_private_wake_host(ring, NPT_RING_WAKE_NOTIFY);
#endif

   thrd_join(ring->thread, NULL);

   return true;
}

void
npt_ring_notify(struct npt_ring *ring)
{
#if defined(__APPLE__)
   if (atomic_load_explicit(&ring->private_wake, memory_order_acquire)) {
      npt_ring_private_wake_host(ring, NPT_RING_WAKE_NOTIFY);
      return;
   }
#endif
   mtx_lock(&ring->mutex);
   ring->pending_notify = true;
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
}

void
npt_ring_notify_feedback(struct npt_ring *ring)
{
#if defined(__APPLE__)
   if (atomic_load_explicit(&ring->private_wake, memory_order_acquire)) {
      npt_ring_private_wake_host(ring, NPT_RING_WAKE_FEEDBACK);
      return;
   }
#endif
   mtx_lock(&ring->mutex);
   ring->feedback_notify = true;
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
}

void
npt_ring_stamp_alive(struct npt_ring *ring)
{
   if (ring->control.heartbeat) {
      atomic_store_explicit(ring->control.heartbeat, ++ring->heartbeat_seq,
                            memory_order_release);
   } else {
      npt_ring_set_status_bits(ring, NPT_RING_STATUS_ALIVE_BIT);
   }
}

void
npt_ring_wake(struct npt_ring *ring)
{
   mtx_lock(&ring->mutex);
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
#if defined(__APPLE__)
   if (atomic_load_explicit(&ring->private_wake, memory_order_acquire))
      npt_ring_private_wake_host(ring, NPT_RING_WAKE_NOTIFY);
#endif
}

bool
npt_ring_write_extra(struct npt_ring *ring, size_t offset, uint32_t val)
{
   struct npt_ring_extra *extra = &ring->extra;

   if (unlikely(extra->cached_offset != offset || !extra->cached_data)) {
      const struct npt_region access = NPT_REGION_INIT(offset, sizeof(val));
      if (!npt_region_is_valid(&access) || !npt_region_is_within(&access, &extra->region))
         return false;

      extra->cached_offset = offset;
      extra->cached_data = get_resource_pointer(ring->resource, extra->offset + offset);
   }

   atomic_store_explicit(extra->cached_data, val, memory_order_release);

   return true;
}

/* ====================================================================== */
/* Per-command helpers                                                    */
/* ====================================================================== */

static bool
npt_ring_validate_layout(const struct npt_ring_layout *layout)
{
   const struct npt_resource *res = layout->resource;
   const struct npt_region res_region = { .begin = 0, .end = res->size };

   if (!npt_region_is_valid(&layout->head) ||
       !npt_region_is_valid(&layout->tail) ||
       !npt_region_is_valid(&layout->status) ||
       !npt_region_is_valid(&layout->buffer) ||
       !npt_region_is_valid(&layout->extra))
      return false;

   if (npt_region_size(&layout->head) != sizeof(uint32_t) ||
       npt_region_size(&layout->tail) != sizeof(uint32_t) ||
       npt_region_size(&layout->status) != sizeof(uint32_t))
      return false;

   if (!npt_region_is_aligned(&layout->head, 4) ||
       !npt_region_is_aligned(&layout->tail, 4) ||
       !npt_region_is_aligned(&layout->status, 4))
      return false;

   const size_t buf_size = npt_region_size(&layout->buffer);
   if (!buf_size || !util_is_power_of_two_nonzero(buf_size) ||
       buf_size > NPT_RING_BUFFER_MAX_SIZE)
      return false;

   if (!npt_region_is_within(&layout->head, &res_region) ||
       !npt_region_is_within(&layout->tail, &res_region) ||
       !npt_region_is_within(&layout->status, &res_region) ||
       !npt_region_is_within(&layout->buffer, &res_region) ||
       !npt_region_is_within(&layout->extra, &res_region))
      return false;

   /* Reject overlapping control regions: a buggy guest aliasing head
    * onto tail would corrupt the producer/consumer invariant. */
   if (!npt_region_is_disjoint(&layout->head, &layout->tail) ||
       !npt_region_is_disjoint(&layout->head, &layout->status) ||
       !npt_region_is_disjoint(&layout->tail, &layout->status))
      return false;
   if (!npt_region_is_disjoint(&layout->head, &layout->buffer) ||
       !npt_region_is_disjoint(&layout->tail, &layout->buffer) ||
       !npt_region_is_disjoint(&layout->status, &layout->buffer))
      return false;
   if (!npt_region_is_disjoint(&layout->head, &layout->extra) ||
       !npt_region_is_disjoint(&layout->tail, &layout->extra) ||
       !npt_region_is_disjoint(&layout->status, &layout->extra) ||
       !npt_region_is_disjoint(&layout->buffer, &layout->extra))
      return false;

   return true;
}

struct npt_ring *
npt_ring_find_by_id(struct npt_context *ctx, uint64_t ring_id)
{
   mtx_lock(&ctx->ring_mutex);
   struct npt_ring *ring = NULL;
   list_for_each_entry(struct npt_ring, r, &ctx->rings, head) {
      if (r->id == ring_id) {
         ring = r;
         break;
      }
   }
   mtx_unlock(&ctx->ring_mutex);
   return ring;
}

bool
npt_ring_create_from_cmd(struct npt_context *ctx,
                         const struct npt_cmd_create_ring *cmd)
{
   struct npt_resource *res = npt_context_get_resource(ctx, cmd->res_id);
   if (!res || res->fd_type != VIRGL_RESOURCE_FD_SHM) {
      npt_log("create_ring: invalid resource %u", cmd->res_id);
      return false;
   }

   struct npt_ring_layout layout = {
      .resource = res,
      .head = NPT_REGION_INIT(cmd->head_offset, sizeof(uint32_t)),
      .tail = NPT_REGION_INIT(cmd->tail_offset, sizeof(uint32_t)),
      .status = NPT_REGION_INIT(cmd->status_offset, sizeof(uint32_t)),
      .buffer = NPT_REGION_INIT(cmd->buffer_offset, cmd->buffer_size),
      .extra = NPT_REGION_INIT(cmd->extra_offset, cmd->extra_size),
   };

   if (!npt_ring_validate_layout(&layout)) {
      npt_log("create_ring: invalid ring layout");
      return false;
   }

   /* Report the host backend's workaround flags into the guest-visible ring
    * blob; the guest reads this word once at init and gates host-backend-
    * specific shader/cap patches on it. Bounds-checked (4 bytes, 4-aligned,
    * within the resource); the guest picks an offset it keeps disjoint from the
    * ring regions it owns. NPT_WA_FLAGS_PRESENT marks the word as written. */
   if (cmd->workaround_offset) {
      if ((cmd->workaround_offset & 3u) ||
          (size_t)cmd->workaround_offset + sizeof(uint32_t) > res->size) {
         npt_log("create_ring: bad workaround_offset %u", cmd->workaround_offset);
         return false;
      }
      struct npt_d3d_library *lib = npt_renderer_get_library();
      uint32_t flags = (lib ? lib->workaround_flags : 0u) | NPT_WA_FLAGS_PRESENT;
      atomic_store_explicit(
         (_Atomic uint32_t *)((uint8_t *)res->u.data + cmd->workaround_offset),
         flags, memory_order_release);
   }

   struct npt_ring *ring = npt_ring_create(&layout, ctx, cmd->idle_timeout);
   if (!ring) {
      npt_log("create_ring: failed to create ring");
      return false;
   }

   ring->id = cmd->ring_id;

   /* Arm the ring as monitored and stamp a first ALIVE heartbeat before
    * publishing it to ctx->rings, under the same lock the monitor thread
    * scans.  The monitor is the only writer of the ALIVE bit and ticks
    * lazily on monitor_report_period_us, which is slower than the guest's
    * ring watchdog: without a heartbeat stamped before the ring is
    * reachable, the watchdog can observe a created-but-unserviced ring
    * and tear it down. */
   mtx_lock(&ctx->ring_mutex);
   if (cmd->monitor_report_period_us) {
      ring->monitor = true;
      npt_ring_stamp_alive(ring);
   }
   list_addtail(&ring->head, &ctx->rings);
   npt_context_on_ring_added_locked(ctx);
   mtx_unlock(&ctx->ring_mutex);

   if (cmd->monitor_report_period_us &&
       !npt_context_ring_monitor_init(ctx, cmd->monitor_report_period_us)) {
      /* Nothing will refresh that heartbeat without a monitor thread, so
       * fail loudly and let the guest tear down rather than leave it
       * spinning its watchdog to a hard abort.  Unpublish on the way out:
       * the ring reached ctx->rings but never started, and teardown walks
       * that list expecting every entry to own a running thread. */
      npt_log("create_ring: failed to start ring monitor for ring %"
              PRIu64, cmd->ring_id);
      mtx_lock(&ctx->ring_mutex);
      if (ctx->ring_count > 0)
         ctx->ring_count--;
      npt_ring_destroy(ring);
      mtx_unlock(&ctx->ring_mutex);
      return false;
   }

   if (cmd->priority_valid) {
      ring->prio_valid = true;
      ring->prio = (int)cmd->priority;
   }

   npt_ring_start(ring);

   npt_log("created ring %" PRIu64 " for context %u (blob res_id=%u)",
           cmd->ring_id, ctx->ctx_id, cmd->res_id);
   return true;
}

bool
npt_ring_destroy_by_id(struct npt_context *ctx, uint64_t ring_id)
{
   struct npt_ring *ring = npt_ring_find_by_id(ctx, ring_id);

   /* Stop without ring_mutex: the thread may need other locks to
    * exit.  npt_ring_stop returns false on self-destruct — fatal. */
   if (!ring || !npt_ring_stop(ring)) {
      npt_log("destroy_ring: ring %" PRIu64 " not found or self-destruct",
              ring_id);
      return false;
   }

   /* Re-take for the list_del() inside destroy. */
   mtx_lock(&ctx->ring_mutex);
   if (ctx->ring_count > 0)
      ctx->ring_count--;
   npt_ring_destroy(ring);
   mtx_unlock(&ctx->ring_mutex);
   return true;
}
