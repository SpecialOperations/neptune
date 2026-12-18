/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Sync-queue worker(s).  Polls a sync_file fd per submitted fence and
 * retires the fence when the host signals it.
 *
 * On macOS, a single kqueue() reactor thread services all sync queues
 * belonging to a context (collapsing up to 32 per-ring threads into 1).
 */

#if defined(__APPLE__)
#include <pthread.h>
#include <sys/event.h>
#include <sys/qos.h>
#undef LIST_ENTRY
#endif

#include "npt_queue.h"
#include "npt_feedback.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "npt_context.h"
#include "npt_event.h"
#include "npt_profile.h"
#include "util/u_thread.h"

/* The host D3D library gives the sync path no DEVICE_LOST signal -- only
 * an fd, and for gates a fence value -- so a wall-clock budget is the
 * only way to stop a wedged producer from trapping the guest forever.
 * It has to be wall clock rather than a count of poll returns: the
 * ring's gate event is shared by all of that ring's gates, so another
 * gate's fire wakes this poll arbitrarily often without any time
 * passing.
 *
 * It has to be long, though.  Direct3D 12 lets an app arm
 * SetEventOnCompletion (or a queue Wait) for a value it signals much
 * later, and a wait retired early wakes the app with the fence short of
 * the value it asked for, which an engine reads as a lost device: Hunt:
 * Showdown 1896 keeps such waits for its whole session and quit with
 * "D3D12 Device Removed" 30 s after start.  A day still frees a guest from
 * a wedged host without cutting short any wait a game can plausibly hold. */
#define NPT_QUEUE_DEVICE_LOST_SEC 86400u

/* Value-gated (GATE_WAIT) syncs poll on a short period.  The wakeup
 * event is shared across the ring's gates, so this gate's fire can be
 * legally consumed by another gate's drain, leaving the value complete
 * with the event silent until the next timeout notices.  250 ms bounds
 * that latency at negligible idle cost, and the common path never
 * waits it out.  A gate that has already seen such a wake drops to
 * NPT_QUEUE_GATE_FAST_POLL_MS. */
#define NPT_QUEUE_POLL_TIMEOUT_MS      3000
#define NPT_QUEUE_GATE_POLL_MS         250
#define NPT_QUEUE_GATE_FAST_POLL_MS    2

/* ----------------------------------------------------------------- */
/* sync alloc / free / retire                                          */
/* ----------------------------------------------------------------- */

/* Take every queued wakeup off the fd.  The event is level-triggered and
 * shared across the ring's gates, so a token left behind would wake the
 * next gate on a fire that was never meant for it.  The wait fd is
 * non-blocking (npt_event.c), so the loop ends on EAGAIN.  Returns
 * whether anything was actually there: a poll that reports readable and
 * then yields nothing is a dead fd (POLLERR/POLLHUP), not a fire. */
static bool
npt_queue_drain_wakeups(int fd)
{
   if (fd < 0)
      return false;

   bool drained = false;
   uint64_t token;
   ssize_t n;
   do {
      n = read(fd, &token, sizeof(token));
      drained |= n > 0;
   } while (n > 0 || (n < 0 && errno == EINTR));

   return drained;
}

static struct npt_queue_sync *
npt_queue_alloc_sync(uint32_t ring_idx,
                     uint64_t fence_id,
                     const struct npt_event_paired *paired)
{
   struct npt_queue_sync *sync = malloc(sizeof(*sync));
   if (!sync)
      return NULL;

   sync->sync_fd  = paired->fd;
   sync->ring_idx = ring_idx;
   sync->fence_id = fence_id;
   sync->release_proxy = paired->release_proxy;
   sync->check_fence = paired->check_fence;
   sync->check_value = paired->check_value;
   sync->check_is_d3d11 = paired->check_is_d3d11;
   sync->fast_poll = false;
   sync->fd_dead = false;
   sync->deadline_ns = npt_profile_now_ns() +
      (uint64_t)NPT_QUEUE_DEVICE_LOST_SEC * 1000000000ull;

   return sync;
}

static void
npt_queue_free_sync(struct npt_queue_sync *sync)
{
   if (sync->sync_fd >= 0)
      close(sync->sync_fd);
   free(sync);
}

static inline void
npt_queue_sync_retire(struct npt_queue *queue, struct npt_queue_sync *sync)
{
   queue->context->retire_fence(queue->context->ctx_id,
                                 sync->ring_idx, sync->fence_id);
   /* AUTO_RELEASE arm: the proxy reference was transferred to this
    * entry at pairing; the fence has retired (the proxy fired), so the
    * D3D library is done writing the signal handle -- release it. */
   npt_event_release_proxy(queue->context, sync->release_proxy);
   if (sync->check_fence)
      npt_d3d12_gate_release(sync->check_fence);
   npt_queue_free_sync(sync);
}

#if defined(__APPLE__)

/* ----------------------------------------------------------------- */
/* macOS shared kqueue reactor (1 thread per context)                  */
/* ----------------------------------------------------------------- */

#define NPT_QUEUE_REACTOR_WAKE_IDENT 1u
#define NPT_QUEUE_MAX_RINGS          64u

struct npt_queue_reactor;

struct npt_queue_entry {
   struct npt_queue pub; /* MUST be first member */
   struct npt_queue_reactor *reactor;
   int armed_fd;
   uint64_t wait_start_ns;
   uint64_t next_poll_ns;
   bool head_initialized;
   bool destroying;
   bool detached;
};

static_assert(offsetof(struct npt_queue_entry, pub) == 0, "pub must be first");

struct npt_queue_reactor {
   struct npt_context *ctx;
   int kq;
   mtx_t mutex;
   cnd_t cond;
   thrd_t thread;
   uint32_t refcount;
   bool stop;
   bool dead;
   struct npt_queue_entry *queues[NPT_QUEUE_MAX_RINGS];
   struct list_head head;
};

static pthread_mutex_t g_npt_reactors_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct list_head g_npt_reactors;
static bool g_npt_reactors_inited;

static void
npt_reactor_wake(struct npt_queue_reactor *reactor)
{
   struct kevent kev;
   EV_SET(&kev, NPT_QUEUE_REACTOR_WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
   int ret;
   do {
      ret = kevent(reactor->kq, &kev, 1, NULL, 0, NULL);
   } while (ret < 0 && errno == EINTR);
}

static bool
npt_reactor_arm_fd(int kq, int fd, uint32_t ring_idx)
{
   struct kevent kev;
   EV_SET(&kev, (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0,
          (void *)(uintptr_t)ring_idx);
   int ret;
   do {
      ret = kevent(kq, &kev, 1, NULL, 0, NULL);
   } while (ret < 0 && errno == EINTR);
   return ret == 0;
}

static void
npt_reactor_disarm_fd(int kq, int fd)
{
   if (fd < 0)
      return;
   struct kevent kev;
   EV_SET(&kev, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
   int ret;
   do {
      ret = kevent(kq, &kev, 1, NULL, 0, NULL);
   } while (ret < 0 && errno == EINTR);
}

struct npt_reactor_retire_item {
   struct npt_queue_entry *q;
   struct npt_queue_sync *sync;
   bool drain_fd;
   int rc;
   uint64_t wait_us;
};

struct npt_reactor_gate_check {
   uint32_t ring_idx;
   struct npt_queue_sync *sync;
};

static uint64_t
npt_reactor_trace_wait_us(const struct npt_queue_entry *q, uint64_t now_ns)
{
   if (!q->wait_start_ns || now_ns <= q->wait_start_ns)
      return 0;
   return (now_ns - q->wait_start_ns) / 1000ull;
}

static void
npt_reactor_flush_retires(struct npt_context *ctx,
                          struct npt_reactor_retire_item *items,
                          unsigned count)
{
   if (!count)
      return;

   const bool trace = NPT_DEBUG(FENCE_TRACE);
   for (unsigned i = 0; i < count; i++) {
      struct npt_queue_entry *q = items[i].q;
      struct npt_queue_sync *sync = items[i].sync;
      if (items[i].drain_fd)
         npt_queue_drain_wakeups(sync->sync_fd);
      if (trace)
         npt_profile_log_q_retire(q->pub.ring_idx, sync->fence_id,
                                  sync->sync_fd, items[i].wait_us, items[i].rc);
      /* Publish feedback slots before waking guest waiter (see comment below). */
      npt_feedback_poll_interval(ctx, 0);
      npt_queue_sync_retire(&q->pub, sync);
   }
}

static int
npt_queue_reactor_thread(void *arg)
{
   struct npt_queue_reactor *reactor = arg;
   struct npt_context *ctx = reactor->ctx;
   char thread_name[16];
   snprintf(thread_name, sizeof(thread_name), "npt-queue-%u", ctx->ctx_id);
   u_thread_setname(thread_name);

   /* Per-thread QoS (see npt_ring_thread for why nice is not usable on
    * Darwin).  This thread turns GPU completion into the guest's fence
    * wake, so its scheduling delay lands directly in every waiter's
    * latency. */
   pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

   struct kevent events[NPT_QUEUE_MAX_RINGS + 1];
   struct npt_reactor_retire_item to_retire[NPT_QUEUE_MAX_RINGS];
   struct npt_reactor_gate_check gate_checks[NPT_QUEUE_MAX_RINGS];

   for (;;) {
      unsigned n_retire = 0;
      unsigned n_gate = 0;
      const bool trace = NPT_DEBUG(FENCE_TRACE);

      mtx_lock(&reactor->mutex);

      /* Phase A: detach any queues awaiting destruction. */
      bool detached_any = false;
      for (uint32_t r = 0; r < NPT_QUEUE_MAX_RINGS; r++) {
         struct npt_queue_entry *q = reactor->queues[r];
         if (q && q->destroying) {
            if (q->armed_fd >= 0) {
               npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
               q->armed_fd = -1;
            }
            reactor->queues[r] = NULL;
            q->detached = true;
            detached_any = true;
         }
      }
      if (detached_any)
         cnd_broadcast(&reactor->cond);

      if (reactor->stop) {
         mtx_unlock(&reactor->mutex);
         break;
      }

      /* Phase B: inspect head sync of each active queue. */
      uint64_t now = 0;
      bool have_active = false;
      uint64_t earliest_wake_ns = UINT64_MAX;

      for (uint32_t r = 0; r < NPT_QUEUE_MAX_RINGS; r++) {
         struct npt_queue_entry *q = reactor->queues[r];
         if (!q)
            continue;

         if (list_is_empty(&q->pub.sync_thread.syncs)) {
            if (q->armed_fd >= 0) {
               npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
               q->armed_fd = -1;
            }
            q->head_initialized = false;
            continue;
         }

         struct npt_queue_sync *sync =
            list_first_entry(&q->pub.sync_thread.syncs,
                             struct npt_queue_sync, head);
         if (!now)
            now = npt_profile_now_ns();

         if (!q->head_initialized) {
            q->head_initialized = true;
            q->wait_start_ns = trace ? now : 0;
            q->next_poll_ns = 0;
         }

         if (!sync->check_fence && sync->sync_fd < 0) {
            list_del(&sync->head);
            q->head_initialized = false;
            to_retire[n_retire++] = (struct npt_reactor_retire_item){
               .q = q,
               .sync = sync,
               .drain_fd = false,
               .rc = 0,
               .wait_us = trace ? npt_reactor_trace_wait_us(q, now) : 0,
            };
            continue;
         }

         if (sync->check_fence) {
            if (q->next_poll_ns == 0 || now >= q->next_poll_ns) {
               gate_checks[n_gate++] = (struct npt_reactor_gate_check){
                  .ring_idx = r,
                  .sync = sync,
               };
            } else {
               if (sync->sync_fd >= 0 && !sync->fd_dead &&
                   q->armed_fd != sync->sync_fd) {
                  if (npt_reactor_arm_fd(reactor->kq, sync->sync_fd, r))
                     q->armed_fd = sync->sync_fd;
                  else
                     sync->fd_dead = true;
               }
               have_active = true;
               if (q->next_poll_ns < earliest_wake_ns)
                  earliest_wake_ns = q->next_poll_ns;
            }
            continue;
         }

         /* Normal non-gate sync with valid sync_fd. */
         if (now >= sync->deadline_ns) {
            npt_log("queue %u fence_id=%" PRIu64 ": no completion in %us, "
                    "retiring as device-lost", q->pub.ring_idx, sync->fence_id,
                    NPT_QUEUE_DEVICE_LOST_SEC);
            if (q->armed_fd >= 0) {
               npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
               q->armed_fd = -1;
            }
            list_del(&sync->head);
            q->head_initialized = false;
            to_retire[n_retire++] = (struct npt_reactor_retire_item){
               .q = q,
               .sync = sync,
               .drain_fd = false,
               .rc = 0,
               .wait_us = trace ? npt_reactor_trace_wait_us(q, now) : 0,
            };
            continue;
         }

         if (q->armed_fd != sync->sync_fd) {
            if (q->armed_fd >= 0) {
               npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
               q->armed_fd = -1;
            }
            if (!npt_reactor_arm_fd(reactor->kq, sync->sync_fd, r)) {
               /* Treat registration failure (e.g. dead fd) as signaled so we
                * retire rather than wedge. */
               list_del(&sync->head);
               q->head_initialized = false;
               to_retire[n_retire++] = (struct npt_reactor_retire_item){
                  .q = q,
                  .sync = sync,
                  .drain_fd = true,
                  .rc = 1,
                  .wait_us = trace ? npt_reactor_trace_wait_us(q, now) : 0,
               };
               continue;
            }
            q->armed_fd = sync->sync_fd;
         }

         have_active = true;
         uint64_t poll_cap = now + (uint64_t)NPT_QUEUE_POLL_TIMEOUT_MS * 1000000ull;
         uint64_t wake_at = sync->deadline_ns < poll_cap ? sync->deadline_ns : poll_cap;
         if (wake_at < earliest_wake_ns)
            earliest_wake_ns = wake_at;
      }

      mtx_unlock(&reactor->mutex);

      /* Check gate fences outside reactor->mutex.  `q` cannot be detached/freed
       * until Phase A on a subsequent pass, and `sync` is only removed by us. */
      if (n_gate) {
         bool gate_reached[NPT_QUEUE_MAX_RINGS];
         for (unsigned i = 0; i < n_gate; i++) {
            struct npt_queue_sync *sync = gate_checks[i].sync;
            gate_reached[i] =
               npt_gate_reached(sync->check_fence, sync->check_is_d3d11,
                                sync->check_value);
         }

         now = npt_profile_now_ns();
         mtx_lock(&reactor->mutex);
         for (unsigned i = 0; i < n_gate; i++) {
            uint32_t r = gate_checks[i].ring_idx;
            struct npt_queue_entry *q = reactor->queues[r];
            struct npt_queue_sync *sync = gate_checks[i].sync;
            if (!q || q->destroying || list_is_empty(&q->pub.sync_thread.syncs) ||
                list_first_entry(&q->pub.sync_thread.syncs,
                                 struct npt_queue_sync, head) != sync)
               continue;

            if (gate_reached[i] || now >= sync->deadline_ns) {
               if (!gate_reached[i]) {
                  npt_log("queue %u fence_id=%" PRIu64 ": gate value %" PRIu64
                          " not reached in %us, retiring as device-lost",
                          q->pub.ring_idx, sync->fence_id, sync->check_value,
                          NPT_QUEUE_DEVICE_LOST_SEC);
               }
               if (q->armed_fd >= 0) {
                  npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
                  q->armed_fd = -1;
               }
               list_del(&sync->head);
               q->head_initialized = false;
               to_retire[n_retire++] = (struct npt_reactor_retire_item){
                  .q = q,
                  .sync = sync,
                  .drain_fd = gate_reached[i],
                  .rc = gate_reached[i] ? 1 : 0,
                  .wait_us = trace ? npt_reactor_trace_wait_us(q, now) : 0,
               };
            } else {
               const uint64_t period_ns =
                  (uint64_t)(sync->fast_poll ? NPT_QUEUE_GATE_FAST_POLL_MS
                                             : NPT_QUEUE_GATE_POLL_MS) * 1000000ull;
               uint64_t next_poll = now + period_ns;
               if (next_poll > sync->deadline_ns)
                  next_poll = sync->deadline_ns;
               q->next_poll_ns = next_poll;
               if (sync->sync_fd >= 0 && !sync->fd_dead &&
                   q->armed_fd != sync->sync_fd) {
                  if (npt_reactor_arm_fd(reactor->kq, sync->sync_fd, r))
                     q->armed_fd = sync->sync_fd;
                  else
                     sync->fd_dead = true;
               }
               have_active = true;
               if (q->next_poll_ns < earliest_wake_ns)
                  earliest_wake_ns = q->next_poll_ns;
            }
         }
         mtx_unlock(&reactor->mutex);
      }

      if (n_retire) {
         npt_reactor_flush_retires(ctx, to_retire, n_retire);
         /* Immediately re-inspect queues so any queued next sync is armed. */
         continue;
      }

      struct timespec ts;
      const struct timespec *timeout_ptr = NULL;
      if (have_active) {
         if (!now)
            now = npt_profile_now_ns();
         uint64_t wait_ns = earliest_wake_ns > now ? earliest_wake_ns - now : 0;
         ts.tv_sec = (time_t)(wait_ns / 1000000000ull);
         ts.tv_nsec = (long)(wait_ns % 1000000000ull);
         timeout_ptr = &ts;
      }

      const int nev =
         kevent(reactor->kq, NULL, 0, events, ARRAY_SIZE(events), timeout_ptr);
      if (nev < 0) {
         if (errno == EINTR)
            continue;
         npt_log("queue reactor: kevent failed: %s", strerror(errno));
         break;
      }
      if (nev == 0)
         continue;

      /* Phase C: handle EVFILT_READ completions. */
      now = trace ? npt_profile_now_ns() : 0;
      n_retire = 0;

      for (int i = 0; i < nev; i++) {
         if (events[i].filter != EVFILT_READ)
            continue;

         const uint32_t r = (uint32_t)(uintptr_t)events[i].udata;
         mtx_lock(&reactor->mutex);
         struct npt_queue_entry *q = r < NPT_QUEUE_MAX_RINGS ? reactor->queues[r] : NULL;
         if (!q || q->destroying || list_is_empty(&q->pub.sync_thread.syncs)) {
            mtx_unlock(&reactor->mutex);
            continue;
         }
         struct npt_queue_sync *sync =
            list_first_entry(&q->pub.sync_thread.syncs,
                             struct npt_queue_sync, head);
         if (q->armed_fd != (int)events[i].ident ||
             sync->sync_fd != (int)events[i].ident) {
            mtx_unlock(&reactor->mutex);
            continue;
         }

         if (!sync->check_fence) {
            npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
            q->armed_fd = -1;
            list_del(&sync->head);
            q->head_initialized = false;
            const uint64_t wait_us = trace ? npt_reactor_trace_wait_us(q, now) : 0;
            mtx_unlock(&reactor->mutex);

            /* Consume the fire's token(s) like the gate path does so a reused
             * guest HANDLE does not start out readable on its next arm. */
            npt_queue_drain_wakeups(sync->sync_fd);
            if (trace)
               npt_profile_log_q_retire(q->pub.ring_idx, sync->fence_id,
                                        sync->sync_fd, wait_us, 1);
            npt_feedback_poll_interval(ctx, 0);
            npt_queue_sync_retire(&q->pub, sync);
         } else {
            mtx_unlock(&reactor->mutex);
            const bool drained = npt_queue_drain_wakeups(sync->sync_fd);
            const bool reached =
               npt_gate_reached(sync->check_fence, sync->check_is_d3d11,
                                sync->check_value);

            const uint64_t check_now = npt_profile_now_ns();
            mtx_lock(&reactor->mutex);
            q = r < NPT_QUEUE_MAX_RINGS ? reactor->queues[r] : NULL;
            if (!q || q->destroying || list_is_empty(&q->pub.sync_thread.syncs) ||
                list_first_entry(&q->pub.sync_thread.syncs,
                                 struct npt_queue_sync, head) != sync) {
               mtx_unlock(&reactor->mutex);
               continue;
            }
            if (reached) {
               if (q->armed_fd >= 0) {
                  npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
                  q->armed_fd = -1;
               }
               list_del(&sync->head);
               q->head_initialized = false;
               const uint64_t wait_us = trace ? npt_reactor_trace_wait_us(q, now) : 0;
               mtx_unlock(&reactor->mutex);

               if (trace)
                  npt_profile_log_q_retire(q->pub.ring_idx, sync->fence_id,
                                           sync->sync_fd, wait_us, 1);
               npt_feedback_poll_interval(ctx, 0);
               npt_queue_sync_retire(&q->pub, sync);
            } else {
               int dead_fd = -1;
               if (events[i].flags & (EV_EOF | EV_ERROR)) {
                  if (q->armed_fd >= 0) {
                     npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
                     q->armed_fd = -1;
                  }
                  sync->fd_dead = true;
                  dead_fd = sync->sync_fd;
                  sync->sync_fd = -1;
               }
               if (check_now >= sync->deadline_ns) {
                  npt_log("queue %u fence_id=%" PRIu64 ": gate value %" PRIu64
                          " not reached in %us, retiring as device-lost",
                          q->pub.ring_idx, sync->fence_id, sync->check_value,
                          NPT_QUEUE_DEVICE_LOST_SEC);
                  if (q->armed_fd >= 0) {
                     npt_reactor_disarm_fd(reactor->kq, q->armed_fd);
                     q->armed_fd = -1;
                  }
                  list_del(&sync->head);
                  q->head_initialized = false;
                  const uint64_t wait_us =
                     trace ? npt_reactor_trace_wait_us(q, check_now) : 0;
                  mtx_unlock(&reactor->mutex);
                  if (dead_fd >= 0)
                     close(dead_fd);
                  if (trace)
                     npt_profile_log_q_retire(q->pub.ring_idx, sync->fence_id,
                                              sync->sync_fd, wait_us, 0);
                  npt_feedback_poll_interval(ctx, 0);
                  npt_queue_sync_retire(&q->pub, sync);
               } else {
                  if (drained) {
                     /* A fire arrived but the value is not ours: this gate's own
                      * fire may already have been drained by an earlier one. */
                     sync->fast_poll = true;
                  }
                  const uint64_t period_ns =
                     (uint64_t)(sync->fast_poll ? NPT_QUEUE_GATE_FAST_POLL_MS
                                                : NPT_QUEUE_GATE_POLL_MS) * 1000000ull;
                  uint64_t next_poll = check_now + period_ns;
                  if (next_poll > sync->deadline_ns)
                     next_poll = sync->deadline_ns;
                  q->next_poll_ns = next_poll;
                  mtx_unlock(&reactor->mutex);
                  if (dead_fd >= 0)
                     close(dead_fd);
               }
            }
         }
      }
   }

   mtx_lock(&reactor->mutex);
   if (!reactor->stop) {
      reactor->dead = true;
      for (uint32_t r = 0; r < NPT_QUEUE_MAX_RINGS; r++) {
         struct npt_queue_entry *q = reactor->queues[r];
         if (q) {
            q->armed_fd = -1;
            reactor->queues[r] = NULL;
            q->detached = true;
         }
      }
      cnd_broadcast(&reactor->cond);
   }
   mtx_unlock(&reactor->mutex);

   return 0;
}

static struct npt_queue_reactor *
npt_queue_reactor_acquire(struct npt_context *ctx)
{
   pthread_mutex_lock(&g_npt_reactors_mutex);
   if (!g_npt_reactors_inited) {
      list_inithead(&g_npt_reactors);
      g_npt_reactors_inited = true;
   }

   list_for_each_entry (struct npt_queue_reactor, r, &g_npt_reactors, head) {
      if (r->ctx == ctx) {
         r->refcount++;
         pthread_mutex_unlock(&g_npt_reactors_mutex);
         return r;
      }
   }

   struct npt_queue_reactor *reactor = calloc(1, sizeof(*reactor));
   if (!reactor)
      goto fail_alloc;

   reactor->ctx = ctx;
   reactor->kq = kqueue();
   if (reactor->kq < 0)
      goto fail_kq;

   const int fd_flags = fcntl(reactor->kq, F_GETFD);
   if (fd_flags >= 0)
      fcntl(reactor->kq, F_SETFD, fd_flags | FD_CLOEXEC);

   struct kevent kev;
   EV_SET(&kev, NPT_QUEUE_REACTOR_WAKE_IDENT, EVFILT_USER,
          EV_ADD | EV_CLEAR, 0, 0, NULL);
   int krc;
   do {
      krc = kevent(reactor->kq, &kev, 1, NULL, 0, NULL);
   } while (krc < 0 && errno == EINTR);
   if (krc < 0)
      goto fail_wake;

   if (mtx_init(&reactor->mutex, mtx_plain) != thrd_success)
      goto fail_wake;

   if (cnd_init(&reactor->cond) != thrd_success)
      goto fail_cnd;

   reactor->refcount = 1;
   if (thrd_create(&reactor->thread, npt_queue_reactor_thread, reactor) != thrd_success)
      goto fail_thread;

   list_addtail(&reactor->head, &g_npt_reactors);
   pthread_mutex_unlock(&g_npt_reactors_mutex);
   return reactor;

fail_thread:
   cnd_destroy(&reactor->cond);
fail_cnd:
   mtx_destroy(&reactor->mutex);
fail_wake:
   close(reactor->kq);
fail_kq:
   free(reactor);
fail_alloc:
   pthread_mutex_unlock(&g_npt_reactors_mutex);
   return NULL;
}

static void
npt_queue_reactor_release(struct npt_queue_reactor *reactor)
{
   pthread_mutex_lock(&g_npt_reactors_mutex);
   const bool last = (--reactor->refcount == 0);
   if (last)
      list_del(&reactor->head);
   pthread_mutex_unlock(&g_npt_reactors_mutex);

   if (!last)
      return;

   mtx_lock(&reactor->mutex);
   reactor->stop = true;
   const bool dead = reactor->dead;
   mtx_unlock(&reactor->mutex);
   if (!dead)
      npt_reactor_wake(reactor);

   thrd_join(reactor->thread, NULL);

   close(reactor->kq);
   cnd_destroy(&reactor->cond);
   mtx_destroy(&reactor->mutex);
   free(reactor);
}

bool
npt_queue_sync_submit(struct npt_queue *queue,
                      uint32_t ring_idx,
                      uint64_t fence_id,
                      const struct npt_event_paired *paired)
{
   struct npt_queue_sync *sync =
      npt_queue_alloc_sync(ring_idx, fence_id, paired);
   if (!sync) {
      if (paired->fd >= 0)
         close(paired->fd);
      npt_event_release_proxy(queue->context, paired->release_proxy);
      if (paired->check_fence)
         npt_d3d12_gate_release(paired->check_fence);
      return false;
   }

   struct npt_queue_entry *entry = (struct npt_queue_entry *)queue;
   struct npt_queue_reactor *reactor = entry->reactor;

   mtx_lock(&reactor->mutex);
   if (reactor->dead) {
      mtx_unlock(&reactor->mutex);
      npt_event_release_proxy(queue->context, sync->release_proxy);
      if (sync->check_fence)
         npt_d3d12_gate_release(sync->check_fence);
      npt_queue_free_sync(sync);
      return false;
   }
   const bool was_empty = list_is_empty(&queue->sync_thread.syncs);
   list_addtail(&sync->head, &queue->sync_thread.syncs);
   mtx_unlock(&reactor->mutex);

   if (was_empty)
      npt_reactor_wake(reactor);

   return true;
}

struct npt_queue *
npt_queue_create(struct npt_context *ctx, uint32_t ring_idx)
{
   if (ring_idx >= ARRAY_SIZE(ctx->sync_queues) ||
       ring_idx >= NPT_QUEUE_MAX_RINGS)
      return NULL;

   struct npt_queue_entry *entry = calloc(1, sizeof(*entry));
   if (!entry)
      return NULL;

   entry->pub.context = ctx;
   entry->pub.ring_idx = ring_idx;
   list_inithead(&entry->pub.sync_thread.syncs);
   entry->armed_fd = -1;

   struct npt_queue_reactor *reactor = npt_queue_reactor_acquire(ctx);
   if (!reactor) {
      free(entry);
      return NULL;
   }

   mtx_lock(&reactor->mutex);
   if (reactor->dead || reactor->queues[ring_idx] != NULL) {
      mtx_unlock(&reactor->mutex);
      npt_queue_reactor_release(reactor);
      free(entry);
      return NULL;
   }
   entry->reactor = reactor;
   reactor->queues[ring_idx] = entry;
   mtx_unlock(&reactor->mutex);

   return &entry->pub;
}

void
npt_queue_destroy(struct npt_queue *queue)
{
   if (!queue)
      return;

   struct npt_queue_entry *entry = (struct npt_queue_entry *)queue;
   struct npt_queue_reactor *reactor = entry->reactor;

   mtx_lock(&reactor->mutex);
   entry->destroying = true;
   const bool dead = reactor->dead;
   mtx_unlock(&reactor->mutex);
   if (!dead)
      npt_reactor_wake(reactor);

   mtx_lock(&reactor->mutex);
   while (!entry->detached && !reactor->dead)
      cnd_wait(&reactor->cond, &reactor->mutex);
   mtx_unlock(&reactor->mutex);

   unsigned leftover = 0;
   list_for_each_entry_safe (struct npt_queue_sync, sync,
                             &queue->sync_thread.syncs, head) {
      list_del(&sync->head);
      npt_queue_sync_retire(queue, sync);
      leftover++;
   }
   if (leftover)
      npt_log("queue %u: drained %u leftover sync(s) on destroy",
              queue->ring_idx, leftover);

   npt_queue_reactor_release(reactor);
   free(entry);
}

#else /* !__APPLE__ */

/* ----------------------------------------------------------------- */
/* submit                                                              */
/* ----------------------------------------------------------------- */

bool
npt_queue_sync_submit(struct npt_queue *queue,
                      uint32_t ring_idx,
                      uint64_t fence_id,
                      const struct npt_event_paired *paired)
{
   struct npt_queue_sync *sync =
      npt_queue_alloc_sync(ring_idx, fence_id, paired);
   if (!sync) {
      if (paired->fd >= 0)
         close(paired->fd);
      npt_event_release_proxy(queue->context, paired->release_proxy);
      if (paired->check_fence)
         npt_d3d12_gate_release(paired->check_fence);
      return false;
   }

   /* Append to the queue's sync list and wake the worker. */
   mtx_lock(&queue->sync_thread.mutex);
   list_addtail(&sync->head, &queue->sync_thread.syncs);
   cnd_signal(&queue->sync_thread.cond);
   mtx_unlock(&queue->sync_thread.mutex);

   return true;
}

/* ----------------------------------------------------------------- */
/* worker thread                                                       */
/* ----------------------------------------------------------------- */

static int
npt_wait_sync_fd(int fd, int timeout_ms)
{
   if (fd < 0)
      return 0;

   struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
   int ret;
   do {
      ret = poll(&pfd, 1, timeout_ms);
   } while (ret < 0 && errno == EINTR);

   /* Treat POLLNVAL / POLLERR / POLLHUP and any other error as a
    * signal so the worker retires the fence rather than re-polling a
    * dead fd forever.  A concurrent close() of the sync fd can race a
    * poll already in flight; the sync queue is that fd's only
    * downstream and must not wedge. */
   if (ret > 0 && (pfd.revents & (POLLNVAL | POLLERR | POLLHUP)))
      return 1;
   if (ret < 0)
      return 1;

   return ret;
}

static int
npt_queue_thread(void *arg)
{
   struct npt_queue *queue = arg;
   struct npt_context *ctx = queue->context;
   char thread_name[16];
   snprintf(thread_name, sizeof(thread_name), "npt-queue-%u", ctx->ctx_id);
   u_thread_setname(thread_name);

   /* sync_thread.mutex protects the list; dropped across the poll,
    * reacquired before popping the entry. */
   const int kPollTimeoutMs = NPT_QUEUE_POLL_TIMEOUT_MS;
   const int kGatePollTimeoutMs = NPT_QUEUE_GATE_POLL_MS;
   const int kGateFastPollMs = NPT_QUEUE_GATE_FAST_POLL_MS;

   mtx_lock(&queue->sync_thread.mutex);
   while (true) {
      while (list_is_empty(&queue->sync_thread.syncs) && !queue->sync_thread.join)
         cnd_wait(&queue->sync_thread.cond, &queue->sync_thread.mutex);

      if (queue->sync_thread.join)
         break;

      struct npt_queue_sync *sync =
         list_first_entry(&queue->sync_thread.syncs, struct npt_queue_sync, head);

      mtx_unlock(&queue->sync_thread.mutex);

      struct timespec t0, t1;
      const bool trace = NPT_DEBUG(FENCE_TRACE);
      if (trace) {
         clock_gettime(CLOCK_MONOTONIC, &t0);
         t1 = t0;
      }
      int rc = 0;

      if (sync->check_fence) {
         /* The event is only a wakeup source; the value is the truth.
          * Check it before waiting, since this gate's fire may already
          * have been consumed and polling first would then wait out a
          * full period while the value sits complete. */
         if (npt_gate_reached(sync->check_fence, sync->check_is_d3d11,
                              sync->check_value)) {
            npt_queue_drain_wakeups(sync->sync_fd);
            mtx_lock(&queue->sync_thread.mutex);
            goto retire;
         }

         rc = npt_wait_sync_fd(sync->sync_fd,
                               sync->fast_poll ? kGateFastPollMs
                                               : kGatePollTimeoutMs);

         bool stale = false;
         if (rc > 0 && npt_queue_drain_wakeups(sync->sync_fd)) {
            stale = !npt_gate_reached(sync->check_fence, sync->check_is_d3d11,
                                      sync->check_value);
         }

         mtx_lock(&queue->sync_thread.mutex);
         if (stale) {
            /* A fire arrived but the value is not ours: this gate's own
             * fire may already have been drained by an earlier one and
             * will never wake us. */
            sync->fast_poll = true;
         }
         if (npt_profile_now_ns() < sync->deadline_ns)
            continue;
         npt_log("queue %u fence_id=%" PRIu64 ": gate value %" PRIu64
                 " not reached in %us, retiring as device-lost",
                 queue->ring_idx, sync->fence_id, sync->check_value,
                 NPT_QUEUE_DEVICE_LOST_SEC);
         goto retire;
      }

      rc = npt_wait_sync_fd(sync->sync_fd, kPollTimeoutMs);
      if (trace)
         clock_gettime(CLOCK_MONOTONIC, &t1);

      /* Consume the fire's token(s) like the gate path does: the proxy
       * event is manual-reset and nothing else ever drains its exported
       * pipe, so a leftover token would make the NEXT arm of this
       * guest HANDLE (guests reuse them) start out readable and retire
       * its fence before the GPU work ran. */
      if (rc > 0)
         npt_queue_drain_wakeups(sync->sync_fd);

      mtx_lock(&queue->sync_thread.mutex);

      if (rc == 0) {
         /* Poll timeout: keep waiting until the device-lost budget is
          * spent, then retire anyway so a wedged host (driver hang,
          * missing sync_file signal) doesn't trap the guest forever. */
         if (npt_profile_now_ns() < sync->deadline_ns)
            continue;
         npt_log("queue %u fence_id=%" PRIu64 ": no completion in %us, "
                 "retiring as device-lost", queue->ring_idx, sync->fence_id,
                 NPT_QUEUE_DEVICE_LOST_SEC);
      }
retire:;

      if (trace) {
         const int64_t dt_ns =
            (int64_t)(t1.tv_sec  - t0.tv_sec ) * 1000000000ll +
            (int64_t)(t1.tv_nsec - t0.tv_nsec);
         const uint64_t wait_us = dt_ns > 0 ? (uint64_t)(dt_ns / 1000) : 0;
         npt_profile_log_q_retire(queue->ring_idx, sync->fence_id,
                                  sync->sync_fd, wait_us, rc);
      }

      /* The retirement wakes the guest's waiter, which signals the app's
       * event, and the app then reads the fence from its feedback slot:
       * publish the slots first.  The ring threads publish them at most
       * every NPT_FEEDBACK_POLL_INTERVAL_NS, and a reader that came back
       * sooner saw the old value and waited again with nothing armed (THE
       * FINALS' RHI interrupt thread: a 5 s stall at every few frames
       * once the game had the focus). */
      npt_feedback_poll_interval(queue->context, 0);
      list_del(&sync->head);
      npt_queue_sync_retire(queue, sync);
   }
   mtx_unlock(&queue->sync_thread.mutex);

   return 0;
}

/* ----------------------------------------------------------------- */
/* thread init / fini                                                  */
/* ----------------------------------------------------------------- */

static int
npt_queue_sync_thread_init(struct npt_queue *queue)
{
   STATIC_ASSERT(thrd_success == 0);

   int ret = mtx_init(&queue->sync_thread.mutex, mtx_plain);
   if (ret != thrd_success)
      return ret;

   ret = cnd_init(&queue->sync_thread.cond);
   if (ret != thrd_success)
      goto fail_cnd_init;

   list_inithead(&queue->sync_thread.syncs);
   queue->sync_thread.join = false;

   ret = thrd_create(&queue->sync_thread.thread, npt_queue_thread, queue);
   if (ret != thrd_success)
      goto fail_thrd_create;

   return 0;

fail_thrd_create:
   cnd_destroy(&queue->sync_thread.cond);
fail_cnd_init:
   mtx_destroy(&queue->sync_thread.mutex);
   return ret;
}

static void
npt_queue_sync_thread_fini(struct npt_queue *queue)
{
   /* Signal exit and join. */
   mtx_lock(&queue->sync_thread.mutex);
   queue->sync_thread.join = true;
   cnd_signal(&queue->sync_thread.cond);
   mtx_unlock(&queue->sync_thread.mutex);

   thrd_join(queue->sync_thread.thread, NULL);

   /* Drain leftover syncs: free them and let the renderer treat
    * unretired fences as context-destroy. */
   unsigned leftover = 0;
   list_for_each_entry_safe (struct npt_queue_sync, sync,
                             &queue->sync_thread.syncs, head) {
      list_del(&sync->head);
      npt_queue_sync_retire(queue, sync);
      leftover++;
   }
   if (leftover)
      npt_log("queue %u: drained %u leftover sync(s) on destroy",
              queue->ring_idx, leftover);

   mtx_destroy(&queue->sync_thread.mutex);
   cnd_destroy(&queue->sync_thread.cond);
}

/* ----------------------------------------------------------------- */
/* create / destroy                                                    */
/* ----------------------------------------------------------------- */

struct npt_queue *
npt_queue_create(struct npt_context *ctx, uint32_t ring_idx)
{
   /* Reject ring_idx values that would overflow ctx->sync_queues[].
    * Submit already bounds-checks, but creation has other callers; a
    * defensive check here prevents an orphan queue from arising on a
    * corrupt-command path. */
   if (ring_idx >= ARRAY_SIZE(ctx->sync_queues))
      return NULL;

   struct npt_queue *queue = calloc(1, sizeof(*queue));
   if (!queue)
      return NULL;

   queue->context  = ctx;
   queue->ring_idx = ring_idx;

   if (npt_queue_sync_thread_init(queue)) {
      free(queue);
      return NULL;
   }

   return queue;
}

void
npt_queue_destroy(struct npt_queue *queue)
{
   if (!queue)
      return;
   npt_queue_sync_thread_fini(queue);
   free(queue);
}

#endif /* __APPLE__ */
