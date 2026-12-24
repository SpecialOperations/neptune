/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "npt_ring.h"
#include "npt_workaround.h"
#include "npt_device.h"
#include "npt_profile.h"
#include "npt_tls.h"

#include "util/os_misc.h"
#include "util/os_time.h"
#ifndef _WIN32
#include <errno.h>
#include <sys/resource.h>
#if defined(__APPLE__)
#include <dlfcn.h>
#endif
#endif

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h> /* __cpuid: detect x86-on-non-x86 translators (FEX/TCG) */
#endif

static_assert(ATOMIC_INT_LOCK_FREE >= 1 && sizeof(atomic_uint) == 4,
              "npt_ring requires lock-free 32-bit atomic_uint");

static void
npt_ring_notify(struct npt_ring *ring);

#define NPT_RING_IDLE_TIMEOUT_NS (1000000) /* 1ms */
/* TLS rings park 10x longer than the primary ring's 1ms idle so
 * worker-thread traffic doesn't churn the host wakeup path.  +9ms
 * worst-case first-submit-after-park latency. */
#define NPT_TLS_RING_IDLE_TIMEOUT_NS (10000000) /* 10ms */

/* Must be > host's ALIVE refresh + scheduler jitter so a healthy host
 * isn't killed. */
#define NPT_RING_WATCHDOG_REPORT_PERIOD_US (3 * 1000 * 1000)

/* buffer_size >> NPT_RING_DIRECT_ORDER threshold. */
#define NPT_RING_DIRECT_ORDER 4u

/* Grows on demand up to NPT_RING_UPLOAD_MAX_SIZE; oversized upload shmems
 * (> STEADY_MAX) shrink back once drained so bursts don't stay pinned. */
#define NPT_RING_UPLOAD_INITIAL_SIZE (1u << 20)
#define NPT_RING_UPLOAD_STEADY_MAX   (8u << 20)

/* The reusable upload shmem doubles up to this and is then kept for the
 * ring's lifetime, so this is what one ring holds on to.  128 MiB still
 * takes a 64 MiB update (a 4096x4096 RGBA8 texture) plus its header
 * without a shmem per call.  A larger command gets a shmem of its own,
 * dropped once the host has read it (npt_ring_upload_oneshot_locked). */
#define NPT_RING_UPLOAD_MAX_SIZE (128u << 20)

/* Grows on demand. */
#define NPT_RING_REPLY_POOL_MIN_SIZE (1u << 20)

/*
 * Whether an atomic read-modify-write works on the ring's write-combining
 * shmem.  ARM LSE atomics (ldclral) take a Data Abort on WC / Normal
 * Non-cacheable memory, and x86-on-ARM translators lower a LOCK-prefixed RMW
 * onto them, so both native ARM64 and translated x86 fault; plain loads and
 * stores are fine, so only the watchdog's ALIVE clear (the ring's sole atomic
 * RMW) is affected.
 *
 * -1 = undetected, 0 = unsupported (emulated), 1 = supported.  Detected once via
 * CPUID -- a passive read, no faulting: the translator self-identifies on the
 * hypervisor vendor leaf.  Real-x86 hypervisors (KVM/VMware/Hyper-V) also set
 * the present bit but do atomics fine, so we key off the specific translator
 * signatures, not the bit alone.
 */
static atomic_int npt_wc_atomic_ok = -1;

static int
npt_detect_wc_atomic_ok(void)
{
#if defined(_M_ARM64EC) || defined(__arm64ec__) || defined(_M_ARM64) || \
   defined(__aarch64__)
   /* All ARM64 flavors (native and arm64ec): the compiler lowers
    * atomic_fetch_and to an LSE atomic (ldclral) -- MSVC native arm64 does so
    * too, behind a runtime CPU-feature check that passes on every Apple
    * Silicon host -- and LSE atomics take a Data Abort on Write-Combining /
    * Non-cacheable memory.  The ring shmem is mapped WC, so the ALIVE-clear
    * faults on any wait that outlives the watchdog threshold.  Disable it;
    * the watchdog degrades to a no-op, as on the x86-emulation path. */
   return 0;
#elif defined(__x86_64__) || defined(__i386__)
   unsigned a, b, c, d;

   /* No hypervisor/emulator present bit -> bare-metal x86 -> atomics fine. */
   __cpuid(1, a, b, c, d);
   if (!(c & (1u << 31)))
      return 1;

   /* Hypervisor vendor leaf 0x40000000: 12-byte signature in EBX,ECX,EDX. */
   __cpuid(0x40000000u, a, b, c, d);
   (void)a;
   char sig[13];
   memcpy(sig + 0, &b, 4);
   memcpy(sig + 4, &c, 4);
   memcpy(sig + 8, &d, 4);
   sig[12] = '\0';

   if (!memcmp(sig, "FEXIFEXIEMU", 12) ||   /* FEX-Emu */
       !memcmp(sig, "TCGTCGTCGTCG", 12))    /* QEMU TCG (qemu-user / full TCG) */
      return 0;                             /* x86-on-non-x86: WC atomics fault */

   return 1; /* real-x86 hypervisor or an emulator that does atomics correctly */
#else
   return 1; /* other architectures: no known WC-atomic restriction */
#endif
}

/*
 * Adaptive backoff with per-wait watchdog state (matching fxgl#194).
 * After warn_order iters, check the ring's ALIVE bit (host sets every
 * NPT_RING_WATCHDOG_REPORT_PERIOD_US); too many misses = host wedged.
 * `ring` may be NULL when the watchdog isn't wanted.
 */
struct npt_ring_relax_state {
   uint32_t iter;
   uint64_t last_heartbeat_seq;
   int64_t last_heartbeat_ns;
   uint32_t missed_heartbeats;
};

static void
npt_ring_watchdog_poll_locked(struct npt_ring *ring, int64_t now)
{
   const uint64_t hb = ring->heartbeat
      ? atomic_load_explicit(ring->heartbeat, memory_order_acquire)
      : 0ull;
   if (hb != 0ull) {
      if (hb != ring->last_host_heartbeat) {
         ring->last_host_heartbeat = hb;
         atomic_fetch_add_explicit(&ring->watchdog_heartbeat_seq, 1u,
                                   memory_order_release);
         atomic_store_explicit(&ring->watchdog_last_clear_ns, now,
                               memory_order_release);
      } else if (atomic_load_explicit(&ring->watchdog_last_clear_ns,
                                      memory_order_acquire) < 0) {
         atomic_store_explicit(&ring->watchdog_last_clear_ns, now,
                               memory_order_release);
      }
      return;
   }

   const uint32_t owned_status =
      atomic_load_explicit(ring->status, memory_order_acquire);
   if (owned_status & NPT_RING_STATUS_ALIVE_BIT) {
      int wc_ok = atomic_load_explicit(&npt_wc_atomic_ok, memory_order_relaxed);
      if (unlikely(wc_ok < 0)) {
         wc_ok = npt_detect_wc_atomic_ok();
         atomic_store_explicit(&npt_wc_atomic_ok, wc_ok, memory_order_release);
      }
      atomic_fetch_add_explicit(&ring->watchdog_heartbeat_seq, 1u,
                                memory_order_release);
      if (wc_ok == 1)
         atomic_fetch_and_explicit(ring->status,
                                   ~(unsigned)NPT_RING_STATUS_ALIVE_BIT,
                                   memory_order_seq_cst);
      atomic_store_explicit(&ring->watchdog_last_clear_ns, now,
                            memory_order_release);
   } else if (atomic_load_explicit(&ring->watchdog_last_clear_ns,
                                   memory_order_acquire) < 0) {
      atomic_store_explicit(&ring->watchdog_last_clear_ns, now,
                            memory_order_release);
   }
}

static struct npt_ring_relax_state
npt_ring_relax_init(struct npt_ring *ring)
{
   const int64_t now = os_time_get_nano();
   uint64_t seq = 0;
   if (ring) {
      if (mtx_trylock(&ring->watchdog_mutex) == thrd_success) {
         npt_ring_watchdog_poll_locked(ring, now);
         mtx_unlock(&ring->watchdog_mutex);
      }
      seq = atomic_load_explicit(&ring->watchdog_heartbeat_seq,
                                 memory_order_acquire);
   }
   return (struct npt_ring_relax_state){
      .iter = 0,
      .last_heartbeat_seq = seq,
      .last_heartbeat_ns = now,
      .missed_heartbeats = 0,
   };
}

static void
npt_ring_relax(struct npt_ring *ring, struct npt_ring_relax_state *state)
{
   /* busy_wait_order=8 (256 yields) hides a virtio-gpu HOST3D blob
    * page-staleness race: each yield is a scheduler slice for the
    * kernel to reconcile the guest VMA with the host memfd pages.  A
    * shorter budget lets reply reads see stale pre-submission bytes. */
   const uint32_t busy_wait_order = 8;
   const uint32_t base_sleep_us = 160;
   /* Warn at iter=4096 (~3.5s slept). */
   const uint32_t warn_order = 12;
   const uint32_t max_misses = 3;

   state->iter++;
   if (state->iter < (1u << busy_wait_order)) {
      thrd_yield();
   } else {
      const uint32_t shift = util_last_bit(state->iter) - busy_wait_order - 1;
      npt_relax_sleep_us(base_sleep_us << shift);
   }

   if (ring && state->iter >= (1u << warn_order) &&
       !(state->iter & ((1u << warn_order) - 1))) {
      const uint32_t status =
         atomic_load_explicit(ring->status, memory_order_seq_cst);
      if (status & NPT_RING_STATUS_FATAL_BIT)
         return;

      const int64_t now = os_time_get_nano();
      const int64_t period_ns =
         (int64_t)NPT_RING_WATCHDOG_REPORT_PERIOD_US * 1000ll;
      if (mtx_trylock(&ring->watchdog_mutex) == thrd_success) {
         npt_ring_watchdog_poll_locked(ring, now);
         mtx_unlock(&ring->watchdog_mutex);
      }

      const bool alive_bit = (status & NPT_RING_STATUS_ALIVE_BIT) != 0;
      const uint64_t cur_seq =
         atomic_load_explicit(&ring->watchdog_heartbeat_seq,
                              memory_order_acquire);
      if (alive_bit || cur_seq != state->last_heartbeat_seq) {
         state->last_heartbeat_seq = cur_seq;
         state->last_heartbeat_ns = now;
         state->missed_heartbeats = 0;
      } else if (now - state->last_heartbeat_ns >= period_ns) {
         state->missed_heartbeats++;
         state->last_heartbeat_ns = now;
      }

      const int64_t last_clear =
         atomic_load_explicit(&ring->watchdog_last_clear_ns,
                              memory_order_acquire);
      const bool timed_out = last_clear >= 0 && (now - last_clear) >= period_ns;
      if (timed_out && state->missed_heartbeats >= max_misses) {
         const uint32_t head =
            atomic_load_explicit(ring->head, memory_order_acquire);
         const uint32_t tail =
            atomic_load_explicit(ring->tail, memory_order_acquire);
         const uint32_t cur = npt_ring_seqno_now(ring);
         npt_log("watchdog: ring %llu wedged after %u iters, head=%u tail=%u cur=%u "
                 "status=0x%x is_tls=%d",
                 (unsigned long long)ring->id, state->iter, head, tail, cur, status,
                 (int)ring->is_tls_ring);
         if (head == 0 && status == 0 && cur != 0 &&
             ring->renderer && !npt_renderer_is_lost(ring->renderer)) {
            npt_log("watchdog: ring %llu mapping reads as zero page -- "
                    "device removed; marking renderer lost",
                    (unsigned long long)ring->id);
            npt_renderer_set_lost(ring->renderer);
         }
         state->missed_heartbeats = 0;
      }
   }
}

/* Ring waits past the busy-wait phase ask the transport whether the context
 * is still served, at most every NPT_RING_ALIVE_CHECK_NS: a render worker
 * that died leaves head where it was, and nothing else would end the wait. */
#define NPT_RING_ALIVE_CHECK_ITER 256
#define NPT_RING_ALIVE_CHECK_NS (100ll * 1000 * 1000)

static bool
npt_ring_renderer_lost(struct npt_ring *ring, uint32_t iter)
{
   struct npt_renderer *renderer = ring->renderer;
   if (!renderer)
      return false;
   if (npt_renderer_is_lost(renderer))
      return true;
   if (iter < NPT_RING_ALIVE_CHECK_ITER || !renderer->ops.check_alive)
      return false;

   const int64_t now = os_time_get_nano();
   int64_t last = atomic_load_explicit(&renderer->alive_checked_ns,
                                       memory_order_relaxed);
   if (now - last < NPT_RING_ALIVE_CHECK_NS ||
       !atomic_compare_exchange_strong_explicit(
          &renderer->alive_checked_ns, &last, now, memory_order_relaxed,
          memory_order_relaxed))
      return false;
   if (renderer->ops.check_alive(renderer))
      return false;
   npt_renderer_set_lost(renderer);
   return true;
}

void
npt_ring_get_layout(size_t buf_size, size_t extra_size,
                    struct npt_ring_layout *layout)
{
   assert(buf_size && util_is_power_of_two_nonzero(buf_size));

   /* Explicit constants instead of alignas for MinGW portability. */
   layout->head_offset = 0;
   layout->tail_offset = 128;
   layout->status_offset = 256;
   /* In the gap between status and the buffer, apart from the words the
    * host writes there (heartbeat sits at 320 before buffer). */
   layout->workaround_offset = layout->status_offset + 32;
   layout->buffer_offset = 384;
   layout->buffer_size = buf_size;
   layout->extra_offset = layout->buffer_offset + buf_size;
   layout->extra_size = extra_size;
   layout->shmem_size = layout->extra_offset + extra_size;
}

static inline uint32_t
npt_ring_load_head(const struct npt_ring *ring)
{
   return atomic_load_explicit(ring->head, memory_order_acquire);
}

/* Order this thread's ring and upload writes before its next store, the
 * mark of its slot.  The ring shmem is mapped write-combining
 * (virglrenderer returns VIRGL_RENDERER_MAP_CACHE_WC for the ring blob),
 * which x86 TSO does not order: without a drain the host can see the tail
 * a publisher stored after that mark while the bytes are still in this
 * CPU's WC buffer.  SFENCE drains it; a seq_cst store would too, but its
 * LOCK/MFENCE costs far more on a WC mapping.
 *
 * The GCC/Clang builtin is gated on __x86_64__/__i386__, which the
 * guest's MSVC (cl.exe) toolchain does not define, so MSVC uses
 * _mm_sfence() (from <intrin.h>, pulled in via windows.h).  arm64ec must
 * not take that branch: MSVC defines _M_X64 for it while emitting ARM64
 * code.  ARM needs no drain: the release store of the slot orders Normal
 * Non-cacheable stores before it. */
static inline void
npt_ring_drain_writes(void)
{
#if (defined(__x86_64__) || defined(__i386__)) && \
    __has_builtin(__builtin_ia32_sfence)
   __builtin_ia32_sfence();
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86)) && \
    !defined(_M_ARM64EC) && !defined(__arm64ec__)
   _mm_sfence();
#endif
}

static inline uint32_t
npt_ring_load_status(const struct npt_ring *ring)
{
   /* acquire is enough: the producer side only reads status to test
    * IDLE / FATAL bits; release-on-write from host pairs with this. */
   return atomic_load_explicit(ring->status, memory_order_acquire);
}

/* Caller holds ring->lock.  Defer the doorbell to unlock: the escape
 * ioctl behind npt_ring_notify (and the renderer CS it takes) must not
 * run under the ring lock, where waiters spin.
 * The profile count stays here -- it equals doorbells delivered, since
 * each pending transition fires exactly one notify (flush or unlock). */
static void
npt_ring_request_notify_locked(struct npt_ring *ring)
{
   if (ring->notify_pending)
      return;
   ring->notify_pending = true;
   npt_profile_record_notify(&ring->profile);
}

/* Caller holds ring->lock.  A parked host advances head only after
 * the doorbell, so deliver a deferred one before any lock-held wait
 * on host progress. */
static void
npt_ring_flush_notify_locked(struct npt_ring *ring)
{
   if (ring->notify_pending) {
      ring->notify_pending = false;
      npt_ring_notify(ring);
   }
}

static void
npt_ring_upload_release_oneshot_locked(struct npt_ring *ring, bool wait);

/* Drop ring->lock, then deliver any deferred doorbell.  Late delivery
 * is safe: the host re-checks the tail after setting IDLE (Dekker
 * pairing in npt_ring_publish), so it never parks with the tail
 * already visible, and a concurrent submitter that still sees IDLE
 * requests its own notify -- a redundant wake at worst, never a
 * missed one.
 *
 * Every locked submit ends here, and while a one-shot upload shmem is
 * alive a lock-free one too when the lock is free (npt_ring_push), so it
 * goes at the first submit after the host has read it. */
static void
npt_ring_unlock_and_notify(struct npt_ring *ring)
{
   if (unlikely(ring->upload_oneshot))
      npt_ring_upload_release_oneshot_locked(ring, false);
   const bool notify = ring->notify_pending;
   ring->notify_pending = false;
   npt_ring_lock_release(&ring->lock);
   if (notify)
      npt_ring_notify(ring);
}

/* Move tail past every finished ticket in a row, unless another thread is
 * doing so: then that thread sees the slot the caller marked.  Returns
 * whether the host parked and needs the doorbell. */
static bool
npt_ring_publish(struct npt_ring *ring)
{
   bool notify = false;

   for (;;) {
      /* The caller's slot store before the load of pub_lock. */
      atomic_thread_fence(memory_order_seq_cst);
      uint32_t expected = 0;
      if (atomic_load_explicit(&ring->pub_lock, memory_order_relaxed) ||
          !atomic_compare_exchange_strong_explicit(
             &ring->pub_lock, &expected, 1, memory_order_acquire,
             memory_order_relaxed))
         return notify;

      uint32_t ticket =
         atomic_load_explicit(&ring->pub_ticket, memory_order_relaxed);
      const uint32_t first = ticket;
      uint32_t cur = 0;
      for (;;) {
         const uint64_t slot = atomic_load_explicit(
            &ring->slots[ticket & (NPT_RING_SLOTS - 1)], memory_order_acquire);
         if ((uint32_t)(slot >> 32) != ticket + 1)
            break;
         cur = (uint32_t)slot;
         ticket++;
      }
      if (ticket != first) {
         /* Every byte up to cur was drained before its slot was marked
          * (npt_ring_drain_writes), and the slots were acquired above. */
         atomic_store_explicit(ring->tail, cur, memory_order_release);
         atomic_store_explicit(&ring->pub_ticket, ticket, memory_order_release);
      }
      atomic_store_explicit(&ring->pub_lock, 0, memory_order_release);

      /* The tail store before the load of status (Dekker pairing with the
       * host's idle transition: it sets IDLE, seq_cst, then reads the tail
       * again; without a full fence here the host can miss the tail while
       * this thread misses IDLE, and the host sleeps with work published),
       * and the unlock before the load of the next slot. */
      atomic_thread_fence(memory_order_seq_cst);
      if (ticket != first) {
         const uint32_t status = npt_ring_load_status(ring);
         if (unlikely(status & NPT_RING_STATUS_FATAL_BIT)) {
            npt_log("ring fatal error (ring %llu status=0x%x head=%u tail=%u cur=%u is_tls=%d)",
                    (unsigned long long)ring->id, status,
                    atomic_load_explicit(ring->head, memory_order_relaxed),
                    atomic_load_explicit(ring->tail, memory_order_relaxed),
                    npt_ring_seqno_now(ring), (int)ring->is_tls_ring);
         }
         if (status & NPT_RING_STATUS_IDLE_BIT) {
#ifndef _WIN32
            const int64_t now = os_time_get_nano();
            if (os_time_timeout(ring->last_notify, ring->next_notify, now)) {
               ring->last_notify = now;
               ring->next_notify = now + NPT_RING_IDLE_TIMEOUT_NS;
               notify = true;
            }
#else
            notify = true;
#endif
         }
      }
      const uint64_t next = atomic_load_explicit(
         &ring->slots[ticket & (NPT_RING_SLOTS - 1)], memory_order_relaxed);
      if ((uint32_t)(next >> 32) != ticket + 1)
         return notify;
   }
}

static void
npt_ring_publish_and_notify(struct npt_ring *ring, bool locked)
{
   if (!npt_ring_publish(ring))
      return;
   if (locked) {
      npt_ring_request_notify_locked(ring);
   } else {
      npt_profile_record_notify(&ring->profile);
      npt_ring_notify(ring);
   }
}

/* Reserve `size` bytes and a ticket if the ring has room for them now. */
static bool
npt_ring_try_reserve(struct npt_ring *ring, uint32_t size,
                     uint32_t *out_cur, uint32_t *out_ticket)
{
   assert(size <= ring->buffer_size);

   uint64_t rsv = atomic_load_explicit(&ring->rsv, memory_order_relaxed);
   bool looked = false;
   for (;;) {
      const uint32_t cur = (uint32_t)rsv;
      const uint32_t ticket = (uint32_t)(rsv >> 32);
      if (likely(cur + size - atomic_load_explicit(&ring->head_seen,
                                                   memory_order_acquire) <=
                    ring->buffer_size &&
                 ticket - atomic_load_explicit(&ring->pub_seen,
                                               memory_order_acquire) <
                    NPT_RING_SLOTS)) {
         const uint64_t next =
            (uint64_t)(ticket + 1) << 32 | (uint32_t)(cur + size);
         if (atomic_compare_exchange_weak_explicit(
                &ring->rsv, &rsv, next, memory_order_acq_rel,
                memory_order_relaxed)) {
            *out_cur = cur;
            *out_ticket = ticket;
            return true;
         }
         continue;
      }
      if (looked)
         return false;

      /* Look again.  rsv is read after head and pub_ticket, so that it is
       * not behind them. */
      const uint32_t head = npt_ring_load_head(ring);
      const uint32_t pub =
         atomic_load_explicit(&ring->pub_ticket, memory_order_acquire);
      atomic_store_explicit(&ring->head_seen, head, memory_order_release);
      atomic_store_explicit(&ring->pub_seen, pub, memory_order_release);
      rsv = atomic_load_explicit(&ring->rsv, memory_order_acquire);
      looked = true;
   }
}

/* Caller holds ring->lock.  Reserve `size` bytes and a ticket, waiting for
 * the host to make room; while this waits, lock_wanted queues every other
 * submission behind it on the lock.  False when the ring is dead.  The
 * caller commits what it reserved without waiting for anything in
 * between. */
static bool
npt_ring_reserve_locked(struct npt_ring *ring, uint32_t size,
                        uint32_t *out_cur, uint32_t *out_ticket)
{
   if (likely(npt_ring_try_reserve(ring, size, out_cur, out_ticket)))
      return true;

   atomic_fetch_add_explicit(&ring->lock_wanted, 1, memory_order_relaxed);
   /* Full ring + parked host can only converge if the host wakes. */
   npt_ring_publish_and_notify(ring, true);
   npt_ring_flush_notify_locked(ring);

   /* Wait with adaptive backoff -- raw thrd_yield burns CPU when the host
    * falls behind. */
   struct npt_ring_relax_state rstate = npt_ring_relax_init(ring);
   bool ok = false;
   while (!(npt_ring_load_status(ring) & NPT_RING_STATUS_FATAL_BIT) &&
          !npt_ring_renderer_lost(ring, rstate.iter)) {
      if (rstate.iter && (rstate.iter & 0x7fff) == 0) {
         const uint64_t rsv =
            atomic_load_explicit(&ring->rsv, memory_order_relaxed);
         npt_log("reserve: ring %llu size=%u head=%u tail=%u cur=%u ticket=%u published=%u iter=%u",
                 (unsigned long long)ring->id, size, npt_ring_load_head(ring),
                 atomic_load_explicit(ring->tail, memory_order_acquire),
                 (uint32_t)rsv, (uint32_t)(rsv >> 32),
                 atomic_load_explicit(&ring->pub_ticket, memory_order_relaxed),
                 rstate.iter);
      }
      npt_ring_relax(ring, &rstate);
      if (npt_ring_try_reserve(ring, size, out_cur, out_ticket)) {
         ok = true;
         break;
      }
   }
   atomic_fetch_sub_explicit(&ring->lock_wanted, 1, memory_order_relaxed);
   if (ok)
      npt_profile_record_full_wait(&ring->profile, rstate.iter);
   return ok;
}

/* Wrap-aware write of `size` bytes from `data` starting at `cur`. */
static void
npt_ring_write_buffer_at(struct npt_ring *ring, uint32_t cur,
                         const void *data, uint32_t size)
{
   const uint32_t offset = cur & ring->buffer_mask;

   if (offset + size <= ring->buffer_size) {
      memcpy((uint8_t *)ring->buffer + offset, data, size);
   } else {
      const uint32_t s = ring->buffer_size - offset;
      memcpy((uint8_t *)ring->buffer + offset, data, s);
      memcpy(ring->buffer, (const uint8_t *)data + s, size - s);
   }
}

/* The submission: `prefix_size` bytes of `prefix`, `a_size` bytes of `a`,
 * then `b_size` bytes that begin with `b_copy` bytes of `b` (the rest
 * keeps what the ring held), as one reservation, so nothing of another
 * thread comes between them.  *out_seqno is what head must reach for them
 * to be decoded, or, when nothing was reserved, for all that was submitted
 * before.  `locked`: the caller holds ring->lock, and the doorbell is left
 * to its unlock. */
static bool
npt_ring_push(struct npt_ring *ring, const void *prefix, uint32_t prefix_size,
              const void *a, uint32_t a_size, const void *b, uint32_t b_copy,
              uint32_t b_size, bool locked, uint32_t *out_seqno)
{
   const uint32_t size = prefix_size + a_size + b_size;
   uint32_t cur, ticket;
   if (locked) {
      if (!npt_ring_reserve_locked(ring, size, &cur, &ticket)) {
         if (out_seqno)
            *out_seqno = npt_ring_seqno_now(ring);
         return false;
      }
   } else if (atomic_load_explicit(&ring->lock_wanted,
                                   memory_order_relaxed) ||
              !npt_ring_try_reserve(ring, size, &cur, &ticket)) {
      /* Full, or a submission waits under the lock: queue behind it. */
      npt_ring_lock_acquire(&ring->lock);
      const bool ok = npt_ring_push(ring, prefix, prefix_size, a, a_size, b,
                                    b_copy, b_size, true, out_seqno);
      npt_ring_unlock_and_notify(ring);
      return ok;
   }

   if (prefix_size)
      npt_ring_write_buffer_at(ring, cur, prefix, prefix_size);
   npt_ring_write_buffer_at(ring, cur + prefix_size, a, a_size);
   if (b_copy)
      npt_ring_write_buffer_at(ring, cur + prefix_size + a_size, b, b_copy);

   const uint32_t end = cur + size;
   npt_ring_drain_writes();
   atomic_store_explicit(&ring->slots[ticket & (NPT_RING_SLOTS - 1)],
                         (uint64_t)(ticket + 1) << 32 | end,
                         memory_order_release);
   npt_ring_publish_and_notify(ring, locked);
   /* A one-shot upload shmem goes at the first unlock after the host has
    * read it; nobody may unlock for a while once submissions stop taking
    * the lock. */
   if (!locked &&
       unlikely(atomic_load_explicit(&ring->upload_oneshot_alive,
                                     memory_order_relaxed)) &&
       npt_ring_lock_try(&ring->lock))
      npt_ring_unlock_and_notify(ring);
   if (out_seqno)
      *out_seqno = end;
   return !(npt_ring_load_status(ring) & NPT_RING_STATUS_FATAL_BIT);
}

/* Caller holds ring->lock. */
static bool
npt_ring_submit_locked(struct npt_ring *ring, const void *data, uint32_t size,
                       uint32_t *out_seqno)
{
   return npt_ring_push(ring, NULL, 0, data, size, NULL, 0, 0, true,
                        out_seqno);
}

static bool
npt_ring_submit_dispatch_locked(struct npt_ring *ring,
                                const void *prefix, uint32_t prefix_size,
                                const void *header, uint32_t header_size,
                                const void *payload, uint32_t payload_size,
                                uint32_t payload_padded_size,
                                uint32_t *out_seqno);

/*
 * Cross-ring drain barrier: wait for every TLS / instance ring to
 * dispatch past its current tail.  Closes the UAF window where a
 * COM_RELEASE(X) on primary could race a pending async use of X on
 * another thread's ring.
 *
 * Caller MUST hold primary->lock on entry; we drop it for the drain
 * (holding it across long TLS-ring waits would serialize every other
 * primary path and starve the watchdog) and re-acquire before return.
 */
static void
npt_ring_drain_peer_rings_unlocked(struct npt_ring *primary)
{
   struct npt_device *dev = primary->device;
   if (!dev || primary != dev->ring)
      return;

   npt_ring_unlock_and_notify(primary);

   mtx_lock(&dev->tls_rings_mutex);
   list_for_each_entry(struct npt_tls_ring, tr, &dev->tls_rings, dev_head) {
      mtx_lock(&tr->mutex);
      struct npt_ring *tr_ring =
         atomic_load_explicit(&tr->ring, memory_order_acquire);
      if (tr_ring && tr_ring != primary)
         npt_ring_wait_all(tr_ring);
      mtx_unlock(&tr->mutex);
   }
   mtx_unlock(&dev->tls_rings_mutex);

   mtx_lock(&dev->instance_rings_mutex);
   list_for_each_entry(struct npt_ring, ir, &dev->instance_rings,
                       instance_head) {
      if (ir != primary)
         npt_ring_wait_all(ir);
   }
   mtx_unlock(&dev->instance_rings_mutex);

   npt_ring_lock_acquire(&primary->lock);
}

/*
 * A COM_RELEASE held back until the peer rings dispatch past the tails
 * they had when the app released the object.  The release used to wait
 * for them, under the primary ring: a ring busy with a pipeline
 * compilation holds its current command for up to a second, so every
 * release of every thread waited that long (THE FINALS rendered one
 * frame a second while its PSO precompile threads ran).
 */
struct npt_pending_release {
   struct list_head head;
   uint64_t host_id;
   uint32_t count;
   struct npt_release_peer {
      uint64_t ring_id;
      uint32_t seqno;
   } peers[];
};

/* Rings a release can wait for, and releases held back, before the
 * release waits the old way. */
#define NPT_RELEASE_PEERS_MAX 256
#define NPT_PENDING_RELEASES_MAX 16384

struct npt_peer_state {
   uint64_t ring_id;
   uint32_t head;
   uint32_t cur;
   uint32_t buffer_size;
};

struct npt_peer_states {
   struct npt_peer_state *out;
   int n, max;
   bool overflow;
};

static void
npt_peer_states_add(struct npt_peer_states *ps, struct npt_ring *r)
{
   if (ps->n == ps->max) {
      ps->overflow = true;
      return;
   }
   struct npt_peer_state *st = &ps->out[ps->n++];
   st->ring_id = r->id;
   st->cur = npt_ring_seqno_now(r);
   st->head = npt_ring_load_head(r);
   st->buffer_size = r->buffer_size;
}

/* The peer rings of primary (TLS rings, instance rings) as they are
 * now.  The list mutexes keep each ring alive while it is read.
 * Returns the count, or -1 when there are more than max. */
static int
npt_ring_peer_states(struct npt_device *dev, struct npt_ring *primary,
                     struct npt_peer_state *out, int max)
{
   struct npt_peer_states ps = { out, 0, max, false };
   mtx_lock(&dev->tls_rings_mutex);
   list_for_each_entry(struct npt_tls_ring, tr, &dev->tls_rings, dev_head) {
      mtx_lock(&tr->mutex);
      struct npt_ring *r =
         atomic_load_explicit(&tr->ring, memory_order_acquire);
      if (r && r != primary)
         npt_peer_states_add(&ps, r);
      mtx_unlock(&tr->mutex);
   }
   mtx_unlock(&dev->tls_rings_mutex);
   mtx_lock(&dev->instance_rings_mutex);
   list_for_each_entry(struct npt_ring, ir, &dev->instance_rings,
                       instance_head) {
      if (ir != primary)
         npt_peer_states_add(&ps, ir);
   }
   mtx_unlock(&dev->instance_rings_mutex);
   return ps.overflow ? -1 : ps.n;
}

/* npt_ring_seqno_status on a state read by npt_ring_peer_states. */
static bool
npt_peer_state_reached(const struct npt_peer_state *st, uint32_t seqno)
{
   if ((uint32_t)(st->cur - seqno) >= st->buffer_size)
      return true;
   return (int32_t)(st->head - seqno) >= 0;
}

/* Whether peer's ring has dispatched past its seqno.  A ring that is
 * gone was destroyed, and DESTROY_RING is host-synchronous: its bytes
 * were consumed already. */
static bool
npt_peer_reached(const struct npt_peer_state *states, int n,
                 const struct npt_release_peer *peer)
{
   for (int i = 0; i < n; i++) {
      if (states[i].ring_id == peer->ring_id)
         return npt_peer_state_reached(&states[i], peer->seqno);
   }
   return true;
}

static void
npt_ring_submit_com_release_locked(struct npt_ring *primary,
                                   uint64_t host_id)
{
   struct npt_cmd_com_release cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                             NPT_TRANSPORT_COM_RELEASE);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.header.object_id = host_id;
   npt_ring_submit_dispatch_locked(primary, NULL, 0, &cmd, sizeof(cmd), NULL,
                                   0, 0, NULL);
}

/* Caller holds pending_releases_mutex.  states is a snapshot of the peer
 * rings (npt_ring_peer_states, n of them, -1 when too many), any older
 * one only holds releases back longer; NULL to take one. */
static void
npt_ring_flush_pending_releases_locked(struct npt_device *dev, bool wait,
                                       const struct npt_peer_state *states,
                                       int n)
{
   if (list_is_empty(&dev->pending_releases))
      return;
   struct npt_ring *primary = dev->ring;
   struct npt_peer_state own[NPT_RELEASE_PEERS_MAX];
   if (!wait && !states) {
      n = npt_ring_peer_states(dev, primary, own, NPT_RELEASE_PEERS_MAX);
      states = own;
   }
   if (n < 0)
      wait = true;
   bool locked = false;
   list_for_each_entry_safe(struct npt_pending_release, pr,
                            &dev->pending_releases, head) {
      for (uint32_t i = 0; i < pr->count; i++) {
         if (wait) {
            npt_tls_wait_ring_seqno(dev, pr->peers[i].ring_id,
                                    pr->peers[i].seqno);
         } else if (!npt_peer_reached(states, n, &pr->peers[i])) {
            /* Oldest first: the ones after it can wait for the next
             * flush. */
            goto out;
         }
      }
      if (!locked) {
         npt_ring_lock_acquire(&primary->lock);
         locked = true;
      }
      npt_ring_submit_com_release_locked(primary, pr->host_id);
      list_del(&pr->head);
      atomic_fetch_sub_explicit(&dev->pending_release_count, 1,
                                memory_order_relaxed);
      free(pr);
   }
out:
   if (locked)
      npt_ring_unlock_and_notify(primary);
}

void
npt_ring_flush_pending_releases(struct npt_device *dev, bool wait)
{
   /* Unlocked: a release queued meanwhile waits for the next flush. */
   if (!dev || !dev->ring ||
       !atomic_load_explicit(&dev->pending_release_count,
                             memory_order_relaxed))
      return;
   mtx_lock(&dev->pending_releases_mutex);
   npt_ring_flush_pending_releases_locked(dev, wait, NULL, 0);
   mtx_unlock(&dev->pending_releases_mutex);
}

void
npt_ring_send_com_release(struct npt_device *dev, uint64_t host_id)
{
   if (!dev || !dev->ring || !host_id)
      return;

   struct npt_ring *primary = dev->ring;
   struct npt_peer_state states[NPT_RELEASE_PEERS_MAX];
   const int n = npt_ring_peer_states(dev, primary, states,
                                      NPT_RELEASE_PEERS_MAX);
   struct npt_release_peer peers[NPT_RELEASE_PEERS_MAX];
   uint32_t count = 0;
   for (int i = 0; i < n; i++) {
      if (!npt_peer_state_reached(&states[i], states[i].cur))
         peers[count++] = (struct npt_release_peer){ states[i].ring_id,
                                                     states[i].cur };
   }

   struct npt_pending_release *pr = NULL;
   if (n >= 0 && count) {
      pr = malloc(sizeof(*pr) + count * sizeof(pr->peers[0]));
      if (pr) {
         pr->host_id = host_id;
         pr->count = count;
         memcpy(pr->peers, peers, count * sizeof(peers[0]));
      }
   }

   mtx_lock(&dev->pending_releases_mutex);
   if (pr) {
      list_addtail(&pr->head, &dev->pending_releases);
      const uint32_t pending =
         atomic_fetch_add_explicit(&dev->pending_release_count, 1,
                                   memory_order_relaxed) + 1;
      npt_ring_flush_pending_releases_locked(
         dev, pending > NPT_PENDING_RELEASES_MAX, states, n);
      mtx_unlock(&dev->pending_releases_mutex);
      return;
   }
   npt_ring_flush_pending_releases_locked(dev, false, states, n);
   mtx_unlock(&dev->pending_releases_mutex);

   npt_ring_lock_acquire(&primary->lock);
   if (n < 0 || count)
      npt_ring_drain_peer_rings_unlocked(primary); /* too many rings, or no memory */
   npt_ring_submit_com_release_locked(primary, host_id);
   npt_ring_unlock_and_notify(primary);
}

#if defined(__APPLE__) && !defined(_WIN32)
typedef int (*npt_os_sync_wake_fn)(void *, size_t, uint32_t);
static npt_os_sync_wake_fn npt_guest_pfn_wake;
static atomic_int npt_guest_wake_once = 0;

static void
npt_guest_resolve_wake(void)
{
   npt_guest_pfn_wake =
      (npt_os_sync_wake_fn)(uintptr_t)dlsym(RTLD_DEFAULT,
                                            "os_sync_wake_by_address_any");
}
#endif

static void
npt_ring_notify(struct npt_ring *ring)
{
#if defined(__APPLE__) && !defined(_WIN32)
   if (npt_ring_load_status(ring) & NPT_RING_STATUS_SHARED_WAKE_BIT) {
      NPT_CALL_ONCE(npt_guest_wake_once, npt_guest_resolve_wake());
      if (npt_guest_pfn_wake) {
         int rc = npt_guest_pfn_wake((void *)(uintptr_t)ring->tail,
                                     sizeof(uint32_t), 1u);
         if (rc >= 0)
            return;
         if (errno == ENOENT &&
             !(npt_ring_load_status(ring) & NPT_RING_STATUS_IDLE_BIT))
            return;
      }
   }
#endif
   struct npt_cmd_notify_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_NOTIFY);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = ring->id;

   npt_renderer_submit_cmd(ring->renderer, &cmd, sizeof(cmd));
}

static inline bool
npt_ring_seqno_status(const struct npt_ring *ring, uint32_t seqno)
{
   /* The int32 wrap-safe comparison is only valid for a half-counter
    * (~2GB).  A long-lived slot tracker can hold a pending_seqno the
    * ring has long since pumped past, so the gap exceeds INT32_MAX
    * and the comparison wraps to "not reached".  Use the physical
    * invariant (head lags the write pointer by at most buffer_size):
    * if the unsigned distance from seqno to cur is one buffer's
    * worth, head has unconditionally passed it. */
   const uint32_t cur = npt_ring_seqno_now(ring);
   if ((uint32_t)(cur - seqno) >= ring->buffer_size)
      return true;
   return (int32_t)(npt_ring_load_head(ring) - seqno) >= 0;
}

bool
npt_ring_seqno_reached(const struct npt_ring *ring, uint32_t seqno)
{
   return ring ? npt_ring_seqno_status(ring, seqno) : true;
}

void
npt_ring_wait_all(struct npt_ring *ring)
{
   /* The cursor, not ring->tail: a submission that returned may still be
    * behind one that another thread is copying.  Pass NULL to
    * npt_ring_relax to disable the ALIVE watchdog: a deep host dispatch
    * (batch of draws) can legitimately blow past the 3-miss threshold,
    * and the submitter's own sync-reply wait still gets watchdog
    * coverage. */
   const uint32_t target = npt_ring_seqno_now(ring);
   struct npt_ring_relax_state rstate = npt_ring_relax_init(NULL);
   while (!npt_ring_seqno_status(ring, target)) {
      const uint32_t status = npt_ring_load_status(ring);
      if (status & NPT_RING_STATUS_FATAL_BIT)
         return;
      if (npt_ring_renderer_lost(ring, rstate.iter))
         return;
      /* The ALIVE watchdog is off here (NULL relax; see comment
       * above), which made a TDR mapping-teardown a SILENT hang.
       * Run the zero-page check directly at the same cadence the
       * watchdog would. */
      if (rstate.iter && (rstate.iter & 0x3fff) == 0 && npt_ring_seqno_now(ring) != 0 &&
          npt_ring_load_head(ring) == 0 &&
          npt_ring_load_status(ring) == 0 && ring->renderer) {
         npt_log("wait_all: ring %llu mapping reads as zero page -- "
                 "device removed; marking renderer lost",
                 (unsigned long long)ring->id);
         npt_renderer_set_lost(ring->renderer);
         return;
      }
      /* The watchdog is disabled on this wait, so report progress here
       * instead; a set IDLE bit while still stuck is the fingerprint of a
       * missed notify (host parked with work already published). */
      if (rstate.iter && (rstate.iter & 0x7fff) == 0) {
         const uint32_t head =
            atomic_load_explicit(ring->head, memory_order_acquire);
         npt_log("wait_all: ring %llu target=%u head=%u cur=%u status=0x%x "
                 "iter=%u%s",
                 (unsigned long long)ring->id, target, head,
                 npt_ring_seqno_now(ring), status, rstate.iter,
                 (status & NPT_RING_STATUS_IDLE_BIT)
                    ? " HOST-IDLE (missed notify?)" : "");
      }
      npt_ring_relax(NULL, &rstate);
   }
}

uint32_t
npt_ring_wait_seqno(struct npt_ring *ring, uint32_t seqno)
{
   /* Each yield is a kernel scheduler slice for virtio-gpu page
    * bookkeeping that reconciles the guest VMA with the host memfd
    * pages -- without that, reads after head-advance can see stale
    * bytes. */
   struct npt_ring_relax_state rstate = npt_ring_relax_init(ring);
   while (!npt_ring_seqno_status(ring, seqno)) {
      if (npt_ring_load_status(ring) & NPT_RING_STATUS_FATAL_BIT)
         return rstate.iter;
      if (npt_ring_renderer_lost(ring, rstate.iter))
         return rstate.iter;
      /* Log once per ~32k iters so a wedged caller's target seqno is
       * recoverable from the log alongside the ring's own watchdog. */
      if (rstate.iter && (rstate.iter & 0x7fff) == 0) {
         const uint32_t head =
            atomic_load_explicit(ring->head, memory_order_acquire);
         const uint32_t tail =
            atomic_load_explicit(ring->tail, memory_order_acquire);
         npt_log("wait_seqno: ring %llu target=%u head=%u tail=%u cur=%u iter=%u",
                 (unsigned long long)ring->id, seqno, head, tail,
                 npt_ring_seqno_now(ring), rstate.iter);
      }
      npt_ring_relax(ring, &rstate);
   }
   return rstate.iter;
}

/* Wait for the host to consume past the last EXECUTE on this ring
 * (i.e. done reading upload_shmem).  Caller holds ring->lock. */
static void
npt_ring_wait_upload_drained_locked(struct npt_ring *ring)
{
   npt_ring_flush_notify_locked(ring);
   npt_ring_wait_seqno(ring, ring->upload_horizon_seqno);
}

/* Caller holds ring->lock.  Unrefs the one-shot upload shmem once the
 * host has read past the EXECUTE naming it; with wait, waits for that
 * first. */
static void
npt_ring_upload_release_oneshot_locked(struct npt_ring *ring, bool wait)
{
   if (!ring->upload_oneshot)
      return;
   if (!npt_ring_seqno_status(ring, ring->upload_oneshot_seqno)) {
      if (!wait)
         return;
      npt_ring_flush_notify_locked(ring);
      npt_ring_wait_seqno(ring, ring->upload_oneshot_seqno);
   }
   npt_renderer_shmem_unref(ring->renderer, ring->upload_oneshot);
   ring->upload_oneshot = NULL;
   atomic_store_explicit(&ring->upload_oneshot_alive, false,
                         memory_order_relaxed);
}

/* Caller holds ring->lock.  A command larger than NPT_RING_UPLOAD_MAX_SIZE
 * gets a shmem sized to it instead of growing the reusable one for good.
 * Only one is alive at a time -- the next waits for the host to finish
 * with the previous -- so a ring holds at most one such payload, and only
 * while the host reads it. */
static struct npt_renderer_shmem *
npt_ring_upload_oneshot_locked(struct npt_ring *ring, uint64_t size,
                               uint32_t *out_offset, bool *out_fresh)
{
   npt_ring_upload_release_oneshot_locked(ring, true);
   ring->upload_oneshot = npt_renderer_shmem_create(ring->renderer,
                                                    (size_t)size);
   if (!ring->upload_oneshot)
      return NULL;
   atomic_store_explicit(&ring->upload_oneshot_alive, true,
                         memory_order_relaxed);
   /* Nothing names it yet; npt_ring_upload_submitted_locked moves this
    * past the EXECUTE that does. */
   ring->upload_oneshot_seqno = npt_ring_seqno_now(ring);
   *out_offset = 0;
   *out_fresh = true;
   return ring->upload_oneshot;
}

/* Caller holds ring->lock.  Returns the shmem `size` bytes go to, at
 * *out_offset, or NULL.  *out_fresh = that shmem was just created =>
 * caller must roundtrip before the host consumes its res_id (same reason
 * as the reply-pool fresh flag).  Once the EXECUTE naming it is on the
 * ring, the caller reports it with npt_ring_upload_submitted_locked. */
static struct npt_renderer_shmem *
npt_ring_upload_reserve_locked(struct npt_ring *ring, uint32_t size,
                               uint32_t *out_offset, bool *out_fresh)
{
   /* 64-bit, so a size near 4 GiB cannot wrap the padding. */
   const uint64_t aligned = ((uint64_t)size + 7u) & ~(uint64_t)7u;
   *out_fresh = false;

   if (aligned > NPT_RING_UPLOAD_MAX_SIZE)
      return npt_ring_upload_oneshot_locked(ring, aligned, out_offset,
                                            out_fresh);

   if (ring->upload_shmem &&
       ring->upload_size > NPT_RING_UPLOAD_STEADY_MAX &&
       aligned <= NPT_RING_UPLOAD_STEADY_MAX &&
       (npt_ring_seqno_status(ring, ring->upload_horizon_seqno) ||
        ring->upload_used + aligned > ring->upload_size)) {
      /* Shrink an oversized upload shmem back to STEADY_MAX once the host has
       * finished consuming the large burst. */
      if (!npt_ring_seqno_status(ring, ring->upload_horizon_seqno))
         npt_ring_wait_upload_drained_locked(ring);
      npt_renderer_shmem_unref_async(ring->renderer, ring->upload_shmem);
      ring->upload_shmem = NULL;
      ring->upload_size = NPT_RING_UPLOAD_STEADY_MAX;
      ring->upload_used = 0;
   }

   if (!ring->upload_shmem || aligned > ring->upload_size) {
      if (ring->upload_shmem) {
         npt_ring_wait_upload_drained_locked(ring);
         npt_renderer_shmem_unref_async(ring->renderer, ring->upload_shmem);
         ring->upload_shmem = NULL;
      }
      /* Powers of two from 1 MiB: stops at NPT_RING_UPLOAD_MAX_SIZE. */
      uint32_t new_size = ring->upload_size ? ring->upload_size
                                            : NPT_RING_UPLOAD_INITIAL_SIZE;
      while (new_size < aligned)
         new_size <<= 1;
      ring->upload_shmem = npt_renderer_shmem_create(ring->renderer, new_size);
      if (!ring->upload_shmem) {
         ring->upload_size = 0;
         ring->upload_used = 0;
         return NULL;
      }
      ring->upload_size = new_size;
      ring->upload_used = 0;
      *out_fresh = true;
   } else if (ring->upload_used + aligned > ring->upload_size) {
      /* Wrap: wait for indirect commands to retire, then reset. */
      npt_ring_wait_upload_drained_locked(ring);
      ring->upload_used = 0;
   }

   *out_offset = ring->upload_used;
   ring->upload_used += (uint32_t)aligned;
   return ring->upload_shmem;
}

/* Caller holds ring->lock and has just put the EXECUTE naming `upload`
 * on the ring: once head passes seqno, the host is done with those
 * bytes.  Called even when the submit failed, as a failed submit may
 * still have written the EXECUTE and a one-shot shmem must outlive any
 * EXECUTE naming it: npt_ring_push's seqno is then at or past anything
 * written. */
static void
npt_ring_upload_submitted_locked(struct npt_ring *ring,
                                 const struct npt_renderer_shmem *upload,
                                 uint32_t seqno)
{
   if (upload == ring->upload_oneshot)
      ring->upload_oneshot_seqno = seqno;
   else
      ring->upload_horizon_seqno = seqno;
}

/*
 * SUBMIT goes via the sync path so it blocks until QEMU has handed
 * the command to the render server -- which, because the virtqueue
 * preserves order, happens only after any preceding
 * RESOURCE_CREATE_BLOB has reached the resource table.  Takes no ring
 * lock: the wait it pairs with does.
 *
 * The submit must be synchronous: the wait must already be satisfied
 * when the host ring thread reaches it.  An asynchronous submit lets
 * the ring thread genuinely block in WAIT_VIRTQUEUE_SEQNO -- blocking
 * EVERY client of that ring -- while the packet carrying the seqno
 * queues behind the KMD scheduler's bounded set of running commands,
 * whose completions can themselves need the ring to advance.  Where the
 * transport already orders the create, the whole roundtrip is skipped
 * instead (shmem_create_host_visible).
 */
static uint64_t
npt_ring_roundtrip_submit(struct npt_ring *ring)
{
   /* acq_rel: a thread minting a later seqno is thereby ordered after
    * this thread's create submission, which the out-of-order wait
    * argument in npt_ring_force_roundtrip relies on. */
   const uint64_t seqno =
      atomic_fetch_add_explicit(&ring->roundtrip_next, 1,
                                memory_order_acq_rel) + 1;

   struct npt_cmd_submit_virtqueue_seqno submit_cmd;
   memset(&submit_cmd, 0, sizeof(submit_cmd));
   submit_cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                             NPT_TRANSPORT_RING_SUBMIT_VQ_SEQNO);
   submit_cmd.header.cmd_size = sizeof(submit_cmd);
   submit_cmd.ring_id = ring->id;
   submit_cmd.seqno = seqno;
   npt_renderer_submit_cmd_sync(ring->renderer, &submit_cmd,
                                sizeof(submit_cmd));
   return seqno;
}

/*
 * WAIT goes on the ring so the ring thread stops before processing the
 * EXECUTE / SET_REPLY_STREAM that references the fresh res_id.  Caller
 * holds ring->lock.
 */
static void
npt_ring_roundtrip_wait_locked(struct npt_ring *ring, uint64_t seqno)
{
   npt_profile_record_roundtrip(&ring->profile);

   struct npt_cmd_wait_virtqueue_seqno wait_cmd;
   memset(&wait_cmd, 0, sizeof(wait_cmd));
   wait_cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                             NPT_TRANSPORT_RING_WAIT_VQ_SEQNO);
   wait_cmd.header.cmd_size = sizeof(wait_cmd);
   wait_cmd.ring_id = ring->id;
   wait_cmd.seqno = seqno;
   npt_ring_submit_locked(ring, &wait_cmd, sizeof(wait_cmd), NULL);
}

/* A transport that publishes the create to the host before shmem_create
 * returns has already established what the roundtrip establishes. */
static inline bool
npt_ring_needs_create_roundtrip(const struct npt_ring *ring)
{
   return !ring->renderer->shmem_create_host_visible;
}

/* Caller holds ring->lock (upload-shmem growth, mid-reservation). */
static void
npt_ring_roundtrip_locked(struct npt_ring *ring)
{
   if (!npt_ring_needs_create_roundtrip(ring))
      return;
   npt_ring_roundtrip_wait_locked(ring, npt_ring_roundtrip_submit(ring));
}

/*
 * Indirect EXECUTE_COMMAND_STREAM: copy bytes to upload_shmem and
 * place a small reference in the ring.  On fresh upload_shmem, force
 * a virtqueue-seqno roundtrip so the ring thread sees the
 * RESOURCE_CREATE_BLOB before it reads our res_id.  Caller holds
 * ring->lock.
 */
static struct npt_renderer_shmem *
npt_ring_upload_locked(struct npt_ring *ring,
                       const void *header, uint32_t header_size,
                       const void *payload, uint32_t payload_size,
                       uint32_t payload_padded_size,
                       struct npt_cmd_execute_command_stream *cmd)
{
   const uint32_t total = header_size + payload_padded_size;
   uint32_t offset = 0;
   bool upload_fresh = false;
   struct npt_renderer_shmem *upload =
      npt_ring_upload_reserve_locked(ring, total, &offset, &upload_fresh);
   if (!upload)
      return NULL;

   uint8_t *dst = (uint8_t *)upload->mmap_ptr + offset;
   memcpy(dst, header, header_size);
   if (payload_size)
      memcpy(dst + header_size, payload, payload_size);

   if (upload_fresh)
      npt_ring_roundtrip_locked(ring);

   memset(cmd, 0, sizeof(*cmd));
   cmd->header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE,
                             NPT_TRANSPORT_RESOURCE_EXECUTE_CMD_STREAM);
   cmd->header.cmd_size = sizeof(*cmd);
   cmd->res_id = upload->res_id;
   cmd->offset = offset;
   cmd->size = total;
   return upload;
}

/* Caller holds ring->lock.  The header and payload go to the upload shmem;
 * the ring carries `prefix`, then the EXECUTE naming them. */
static bool
npt_ring_submit_indirect_locked(struct npt_ring *ring,
                                const void *prefix, uint32_t prefix_size,
                                const void *header, uint32_t header_size,
                                const void *payload, uint32_t payload_size,
                                uint32_t payload_padded_size,
                                uint32_t *out_seqno)
{
   struct npt_cmd_execute_command_stream cmd;
   struct npt_renderer_shmem *upload =
      npt_ring_upload_locked(ring, header, header_size, payload,
                             payload_size, payload_padded_size, &cmd);
   if (!upload) {
      if (out_seqno)
         *out_seqno = npt_ring_seqno_now(ring);
      return false;
   }

   uint32_t seqno;
   const bool ok = npt_ring_push(ring, prefix, prefix_size, &cmd, sizeof(cmd),
                                 NULL, 0, 0, true, &seqno);
   npt_ring_upload_submitted_locked(ring, upload, seqno);
   if (out_seqno)
      *out_seqno = seqno;
   return ok;
}

/* Caller holds ring->lock.  `prefix`, then the header and a payload of
 * payload_padded_size bytes that begins with payload_size bytes of
 * `payload`: in the ring when header and payload fit direct_size, else
 * through the upload shmem. */
static bool
npt_ring_submit_dispatch_locked(struct npt_ring *ring,
                                const void *prefix, uint32_t prefix_size,
                                const void *header, uint32_t header_size,
                                const void *payload, uint32_t payload_size,
                                uint32_t payload_padded_size,
                                uint32_t *out_seqno)
{
   if (header_size + payload_padded_size > ring->direct_size)
      return npt_ring_submit_indirect_locked(ring, prefix, prefix_size,
                                             header, header_size, payload,
                                             payload_size,
                                             payload_padded_size, out_seqno);
   return npt_ring_push(ring, prefix, prefix_size, header, header_size,
                        payload, payload_size, payload_padded_size, true,
                        out_seqno);
}

/* npt_ring_submit_dispatch_locked, taking ring->lock only for the upload
 * shmem, or to wait first for roundtrip_seqno (0: none). */
static bool
npt_ring_submit(struct npt_ring *ring,
                const void *prefix, uint32_t prefix_size,
                const void *header, uint32_t header_size,
                const void *payload, uint32_t payload_size,
                uint32_t payload_padded_size, uint64_t roundtrip_seqno,
                uint32_t *out_seqno)
{
   if (header_size + payload_padded_size <= ring->direct_size &&
       !roundtrip_seqno)
      return npt_ring_push(ring, prefix, prefix_size, header, header_size,
                           payload, payload_size, payload_padded_size, false,
                           out_seqno);

   npt_ring_lock_acquire(&ring->lock);
   if (roundtrip_seqno)
      npt_ring_roundtrip_wait_locked(ring, roundtrip_seqno);
   const bool ok = npt_ring_submit_dispatch_locked(
      ring, prefix, prefix_size, header, header_size, payload, payload_size,
      payload_padded_size, out_seqno);
   npt_ring_unlock_and_notify(ring);
   return ok;
}

bool
npt_ring_submit_raw(struct npt_ring *ring, const void *data, uint32_t size)
{
   return npt_ring_submit_raw_seqno(ring, data, size, NULL);
}

bool
npt_ring_submit_raw_with_payload(struct npt_ring *ring,
                                 const void *header, uint32_t header_size,
                                 const void *payload, uint32_t payload_size,
                                 uint32_t payload_padded_size)
{
   if (!ring || !header || !header_size)
      return false;
   if (payload_size && !payload)
      return false;
   if (payload_size > payload_padded_size)
      return false;

   return npt_ring_submit(ring, NULL, 0, header, header_size, payload,
                          payload_size, payload_padded_size, 0, NULL);
}

void
npt_ring_force_roundtrip(struct npt_ring *ring)
{
   if (!ring || !npt_ring_needs_create_roundtrip(ring))
      return;
   /* Mint and submit outside ring->lock: the submit is a kernel
    * transition.  Seqnos can then enter the ring out of order, which is
    * sound: a seqno is minted only after its own resource create is
    * queued on the FIFO control queue, so the host observing ANY seqno
    * >= mine proves my create reached the resource table. */
   const uint64_t seqno = npt_ring_roundtrip_submit(ring);
   npt_ring_lock_acquire(&ring->lock);
   npt_ring_roundtrip_wait_locked(ring, seqno);
   npt_ring_unlock_and_notify(ring);
}

bool
npt_ring_submit_raw_seqno(struct npt_ring *ring, const void *data,
                          uint32_t size, uint32_t *out_seqno)
{
   if (!ring || !data || !size)
      return false;

   return npt_ring_submit(ring, NULL, 0, data, size, NULL, 0, 0, 0,
                          out_seqno);
}

struct npt_cs_encoder *
npt_ring_submit_command_init(struct npt_ring *ring,
                             struct npt_ring_submit_command *submit,
                             void *cmd_data, size_t cmd_size,
                             size_t reply_size)
{
   (void)ring;
   submit->cmd_data = cmd_data;
   submit->cmd_size = cmd_size;
   submit->reply_size = reply_size;
   submit->enc.cur = (uint8_t *)cmd_data;
   submit->enc.end = (uint8_t *)cmd_data + cmd_size;
   if (unlikely(reply_size))
      memset(&submit->dec, 0, sizeof(submit->dec));
   submit->reply_shmem = NULL;
   submit->reply_offset = 0;
   submit->seqno = 0;
   submit->prof_cmd_type = 0;
   submit->cmd_type = 0;
   return &submit->enc;
}

void
npt_ring_submit_command(struct npt_ring *ring,
                        struct npt_ring_submit_command *submit)
{
   if (!submit->cmd_size || !submit->cmd_data)
      return;

   /* Every command and reply header starts with its cmd_type. */
   if (submit->cmd_size >= sizeof(submit->cmd_type))
      memcpy(&submit->cmd_type, submit->cmd_data, sizeof(submit->cmd_type));

   /* prof_cmd_type stashes cmd_type so get_command_reply can attribute
    * reply_ns -- sync thunks free cmd_data before the reply arrives. */
   struct npt_profile_submit_state prof;
   npt_profile_submit_begin(submit, ring->direct_size, &prof);

   /* Reply window must be carved BEFORE ring->lock: the pool's growth
    * path takes its own lock and may call shmem_create. */
   bool shmem_fresh = false;
   if (submit->reply_size) {
      size_t off = 0;
      submit->reply_shmem = npt_shmem_pool_alloc(
         ring->renderer, &ring->reply_pool, submit->reply_size, &off,
         &shmem_fresh);
      if (!submit->reply_shmem) {
         npt_log("submit_command: reply pool alloc failed (%zu bytes)",
                 submit->reply_size);
         return;
      }
      submit->reply_offset = (uint32_t)off;
   }

   /* Fresh shmem: roundtrip so the virtqueue dispatcher's
    * RESOURCE_CREATE_BLOB lands before the ring thread reads
    * SET_REPLY_STREAM and finds no resource for our res_id.  The submit
    * half is a kernel transition, so it runs before the lock is taken. */
   const bool need_roundtrip =
      shmem_fresh && npt_ring_needs_create_roundtrip(ring);
   const uint64_t roundtrip_seqno =
      need_roundtrip ? npt_ring_roundtrip_submit(ring) : 0;

   struct npt_cmd_set_reply_stream set_cmd;
   if (submit->reply_size) {
      memset(&set_cmd, 0, sizeof(set_cmd));
      set_cmd.header.cmd_type =
         NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_CORE,
                                NPT_TRANSPORT_CORE_SET_REPLY_STREAM);
      set_cmd.header.cmd_size = sizeof(set_cmd);
      set_cmd.res_id = submit->reply_shmem->res_id;
      set_cmd.offset = submit->reply_offset;
      set_cmd.size = (uint32_t)submit->reply_size;
   }

   /* SET_REPLY + (EXECUTE_)CMD are one reservation, so the host writes
    * its reply into our window before any peer SET_REPLY can re-target
    * the stream. */
   const bool ok = npt_ring_submit(
      ring, &set_cmd, submit->reply_size ? sizeof(set_cmd) : 0,
      submit->cmd_data, (uint32_t)submit->cmd_size, NULL, 0, 0,
      roundtrip_seqno, &submit->seqno);

   if (!ok) {
      if (submit->reply_shmem) {
         npt_renderer_shmem_unref(ring->renderer, submit->reply_shmem);
         submit->reply_shmem = NULL;
      }
      return;
   }

   npt_profile_submit_finalize(&ring->profile, &prof);
}

/* The reply of a device that is gone: zeros under a header that carries the
 * command's cmd_type and DXGI_ERROR_DEVICE_REMOVED, so generated decoders
 * and the hand-written readers alike return that to the app.  It lives in
 * the decoder's temp pool, which npt_ring_free_command_reply frees. */
static struct npt_cs_decoder *
npt_ring_removed_reply(struct npt_ring_submit_command *submit)
{
   uint8_t *reply = npt_cs_decoder_alloc_temp(&submit->dec, submit->reply_size);
   if (!reply)
      return NULL;
   memset(reply, 0, submit->reply_size);
   const struct npt_reply_header header = {
      .cmd_type = submit->cmd_type,
      .cmd_return = (uint32_t)NPT_DXGI_ERROR_DEVICE_REMOVED,
   };
   memcpy(reply, &header, submit->reply_size < sizeof(header)
                             ? submit->reply_size : sizeof(header));
   submit->dec.cur = reply;
   submit->dec.end = reply + submit->reply_size;
   return &submit->dec;
}

struct npt_cs_decoder *
npt_ring_get_command_reply(struct npt_ring *ring,
                           struct npt_ring_submit_command *submit)
{
   if (!submit->reply_size)
      return NULL;

   if (ring->renderer && npt_renderer_is_lost(ring->renderer))
      return npt_ring_removed_reply(submit);

   if (!submit->reply_shmem)
      return NULL;

   const bool prof_enabled = npt_profile_enabled();
   const uint64_t prof_t0 = prof_enabled ? npt_profile_now_ns() : 0;
   const bool prof_was_ready =
      prof_enabled && npt_ring_seqno_status(ring, submit->seqno);
   const uint32_t wait_iters = npt_ring_wait_seqno(ring, submit->seqno);
   if (prof_enabled) {
      const uint64_t prof_wait_ns = npt_profile_now_ns() - prof_t0;
      ring->profile.total_reply_ns += prof_wait_ns;
      if (!prof_was_ready)
         npt_profile_record_reply_wait(&ring->profile, wait_iters);
      /* prof_cmd_type was captured at submit; sync thunks free
       * cmd_data before this runs (would be UAF). */
      npt_profile_record_reply_ns(submit->prof_cmd_type, prof_wait_ns);
      npt_profile_record_thread_reply_ns(prof_wait_ns);
   }
   if (npt_ring_load_status(ring) & NPT_RING_STATUS_FATAL_BIT) {
      npt_log("ring fatal while waiting for reply");
      return npt_ring_removed_reply(submit);
   }
   if (ring->renderer && npt_renderer_is_lost(ring->renderer))
      return npt_ring_removed_reply(submit);

   const uint8_t *reply_base = (const uint8_t *)submit->reply_shmem->mmap_ptr
                               + submit->reply_offset;
   submit->dec.cur = reply_base;
   submit->dec.end = reply_base + submit->reply_size;
   return &submit->dec;
}

void
npt_ring_free_command_reply(struct npt_ring *ring,
                            struct npt_ring_submit_command *submit)
{
   npt_cs_decoder_fini_temp_pool(&submit->dec);
   submit->dec.cur = NULL;
   submit->dec.end = NULL;

   if (submit->reply_shmem) {
      npt_renderer_shmem_unref(ring->renderer, submit->reply_shmem);
      submit->reply_shmem = NULL;
   }
}

struct npt_ring *
npt_ring_create(struct npt_device *device,
                const struct npt_ring_layout *layout,
                uint64_t ring_id,
                bool is_tls_ring)
{
   struct npt_ring *ring = npt_alloc(sizeof(*ring));
   if (!ring)
      return NULL;

   struct npt_renderer *renderer = device->renderer;
   ring->id = ring_id;
   ring->renderer = renderer;
   ring->device = device;
   ring->is_tls_ring = is_tls_ring;
   list_inithead(&ring->instance_head);

   ring->shmem = npt_renderer_shmem_create(renderer, layout->shmem_size);
   if (!ring->shmem) {
      free(ring);
      return NULL;
   }

   uint8_t *base = ring->shmem->mmap_ptr;
   ring->head = (volatile atomic_uint *)(base + layout->head_offset);
   ring->tail = (volatile atomic_uint *)(base + layout->tail_offset);
   ring->status = (volatile atomic_uint *)(base + layout->status_offset);
   /* Host writes the backend workaround-flags word here once at ring create. */
   ring->wa_word =
      (const volatile atomic_uint *)(base + layout->workaround_offset);
   ring->heartbeat =
      (const volatile _Atomic uint64_t *)(base + NPT_RING_HEARTBEAT_OFFSET);
   ring->buffer = base + layout->buffer_offset;
   ring->extra = base + layout->extra_offset;

   ring->buffer_size = layout->buffer_size;
   ring->buffer_mask = layout->buffer_size - 1;
   ring->direct_size = layout->buffer_size >> NPT_RING_DIRECT_ORDER;
   assert(ring->direct_size);

   atomic_store_explicit((volatile atomic_uint *)ring->head, 0, memory_order_relaxed); /* clang: head is const for the guest */
   atomic_store_explicit(ring->tail, 0, memory_order_relaxed);
   atomic_store_explicit(ring->status, 0, memory_order_relaxed);
   atomic_store_explicit((volatile _Atomic uint64_t *)ring->heartbeat, 0,
                         memory_order_relaxed);

   atomic_store_explicit(&ring->rsv, 0, memory_order_relaxed);
   atomic_store_explicit(&ring->head_seen, 0, memory_order_relaxed);
   atomic_store_explicit(&ring->pub_seen, 0, memory_order_relaxed);
   atomic_store_explicit(&ring->lock_wanted, 0, memory_order_relaxed);
   atomic_store_explicit(&ring->upload_oneshot_alive, false,
                         memory_order_relaxed);
   atomic_store_explicit(&ring->pub_lock, 0, memory_order_relaxed);
   atomic_store_explicit(&ring->pub_ticket, 0, memory_order_relaxed);
   npt_ring_lock_init(&ring->lock);
   mtx_init(&ring->watchdog_mutex, mtx_plain);
   atomic_init(&ring->watchdog_heartbeat_seq, 0);
   atomic_init(&ring->watchdog_last_clear_ns, -1);
   ring->last_host_heartbeat = 0;

   npt_shmem_pool_init(&ring->reply_pool, NPT_RING_REPLY_POOL_MIN_SIZE);

   ring->upload_shmem = NULL;
   ring->upload_size = 0;
   ring->upload_used = 0;
   ring->upload_horizon_seqno = 0;
   ring->upload_oneshot = NULL;
   ring->upload_oneshot_seqno = 0;

   npt_profile_register_ring(ring);

   struct npt_cmd_create_ring create_cmd;
   memset(&create_cmd, 0, sizeof(create_cmd));
   create_cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                       NPT_TRANSPORT_RING_CREATE);
   create_cmd.header.cmd_size = sizeof(create_cmd);
   create_cmd.ring_id = ring_id;
   create_cmd.res_id = ring->shmem->res_id;
   create_cmd.head_offset = layout->head_offset;
   create_cmd.tail_offset = layout->tail_offset;
   create_cmd.status_offset = layout->status_offset;
   create_cmd.workaround_offset = layout->workaround_offset;
   create_cmd.buffer_offset = layout->buffer_offset;
   create_cmd.buffer_size = layout->buffer_size;
   create_cmd.extra_offset = layout->extra_offset;
   create_cmd.extra_size = layout->extra_size;
   create_cmd.idle_timeout = is_tls_ring
                                ? NPT_TLS_RING_IDLE_TIMEOUT_NS
                                : NPT_RING_IDLE_TIMEOUT_NS;
   /* Monitor every ring: without this, the cross-ring drain would
    * spin on a TLS ring whose ALIVE bit never gets set. */
   create_cmd.monitor_report_period_us = NPT_RING_WATCHDOG_REPORT_PERIOD_US;

   /* Forward priority so the host doesn't starve under elevated
    * guest foreground load.  Win32 needs a different API. */
#if !defined(_WIN32)
   errno = 0;
   const int prio = getpriority(PRIO_PROCESS, 0);
   if (!(prio == -1 && errno)) {
      create_cmd.priority_valid = 1;
      create_cmd.priority = prio;
   }
#endif

   /* TLS rings use SYNC so the ring thread is polling before the
    * caller can submit; primary stays async (device init masks the
    * latency). */
   if (is_tls_ring)
      npt_renderer_submit_cmd_sync(renderer, &create_cmd, sizeof(create_cmd));
   else
      npt_renderer_submit_cmd(renderer, &create_cmd, sizeof(create_cmd));

   return ring;
}

void
npt_ring_destroy(struct npt_ring *ring)
{
   if (!ring)
      return;

   /*
    * DESTROY_RING is synchronous via the renderer (not the ring) so
    * a ring stop-command isn't asked to wait on its own thread.  The
    * sync ensures the host has stopped reading the shmem before we
    * unref it.
    */
   if (ring->shmem) {
      struct npt_cmd_destroy_ring cmd;
      memset(&cmd, 0, sizeof(cmd));
      cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                   NPT_TRANSPORT_RING_DESTROY);
      cmd.header.cmd_size = sizeof(cmd);
      cmd.ring_id = ring->id;
      npt_renderer_submit_cmd_sync(ring->renderer, &cmd, sizeof(cmd));

      npt_renderer_shmem_unref(ring->renderer, ring->shmem);
   }
   if (ring->upload_shmem)
      npt_renderer_shmem_unref(ring->renderer, ring->upload_shmem);
   if (ring->upload_oneshot)
      npt_renderer_shmem_unref(ring->renderer, ring->upload_oneshot);
   npt_shmem_pool_fini(ring->renderer, &ring->reply_pool);
   npt_profile_unregister_ring(ring);
   mtx_destroy(&ring->watchdog_mutex);
   free(ring);
}
