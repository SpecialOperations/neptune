/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Shared-HANDLE policy:
 *
 * On macOS, native D3D11 backends (DXMT, D3DMetal) implement linear
 * shm-backed shared 2D textures ('DMTX' v2 POD returned from
 * IDXGIResource::GetSharedHandle and imported via
 * ID3D11Device::OpenSharedResource).  Guest video players such as
 * AVProVideo (MF-MediaEngine-Hardware) decode on a MediaFoundation
 * D3D11 device and share the texture with Unity's D3D11 device inside
 * the SAME process using D3D11_RESOURCE_MISC_SHARED_NTHANDLE +
 * CreateSharedHandle / OpenSharedResource1 (or GetSharedHandle /
 * OpenSharedResource) and optionally IDXGIKeyedMutex.
 *
 * To support same-process cross-device sharing safely without ever
 * exposing raw host pointers to the guest or allowing unchecked
 * handles into the backend:
 *   - CreateTexture2D / CreateTexture2D1 translates SHARED_NTHANDLE
 *     to SHARED (preserving SHARED_KEYEDMUTEX) so native DXMT creates
 *     an shm-backed linear texture instead of failing with E_FAIL.
 *   - GetSharedHandle / CreateSharedHandle exports the host 'DMTX'
 *     descriptor, dups its shm fd into a per-context opaque token
 *     table, and returns an opaque token HANDLE to the guest.
 *   - OpenSharedResource / OpenSharedResource1 validates the token
 *     against the same context's table and imports the shm descriptor
 *     into the target D3D11 device.
 *   - IDXGIKeyedMutex::AcquireSync / ReleaseSync flushes the owning
 *     device's immediate context on ReleaseSync so unified-memory
 *     writes are submitted before the peer device samples them.
 *
 * Unregistered tokens, cross-process handles, and named handles
 * still fail with E_INVALIDARG.  D3D11 fence exports are supported
 * only over the VR DMTX socket and fail with E_INVALIDARG when it is
 * absent.
 */

#include "npt_overrides.h"
#include "npt_context.h"
#include "npt_library.h"
#include "npt_renderer.h"
#include "npt_resource.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <sys/un.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#endif

#include "c11/threads.h"

#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_host_id3d11device.h"
#include "neptune-protocol/npt_protocol_host_id3d11fence.h"
#include "neptune-protocol/npt_protocol_host_idxgikeyedmutex.h"
#include "neptune-protocol/npt_protocol_host_idxgiresource.h"

#ifdef __APPLE__

#define NPT_DARWIN_SHARED_TEXTURE_MAGIC  0x58544D44u /* 'DMTX' */
#define NPT_DARWIN_SHARED_HANDLE_VERSION 2u
#define NPT_LOCAL_SHARED_MAX_ENTRIES     4096u
#define NPT_D3D11_MISC_LINEAR_EXPORT     0x40000000u

struct npt_darwin_shared_texture {
   uint32_t magic;
   uint32_t version;
   int32_t  fd;
   uint32_t width, height;
   uint32_t dxgi_format;
   uint32_t mip_levels, array_size, sample_count;
   uint32_t bind_flags, misc_flags, cpu_access;
   uint64_t stride;
   uint64_t size;
   uint64_t offset;
};

struct npt_darwin_shared_texture_v3 {
   struct npt_darwin_shared_texture base;
   uint32_t iosurface_id;
   uint32_t iosurface_mach_port;
   uint32_t shared_event_mach_port;
   uint32_t flags;
};

#define NPT_LOCAL_SHARED_RELEASE_GRACE_NS 5000000000ull

struct npt_local_shared_entry {
   uint64_t token;
   void *owner_unk;
   bool is_nt;
   bool owner_released;
   uint64_t released_ns;
   struct npt_darwin_shared_texture_v3 desc;
   bool owns_iosurf_port;
   bool owns_event_port;
};

struct npt_shared_handle_table {
   mtx_t mutex;
   uint32_t next_seq;
   uint32_t count;
   uint32_t cap;
   struct npt_local_shared_entry *entries;
};

static struct npt_shared_handle_table *
npt_shared_handles_ensure(struct npt_context *ctx)
{
   struct npt_shared_handle_table *t =
      atomic_load_explicit(&ctx->shared_handles, memory_order_acquire);
   if (likely(t))
      return t;
   t = calloc(1, sizeof(*t));
   if (!t)
      return NULL;
   if (mtx_init(&t->mutex, mtx_plain) != thrd_success) {
      free(t);
      return NULL;
   }
   t->next_seq = 1;
   struct npt_shared_handle_table *expected = NULL;
   if (!atomic_compare_exchange_strong_explicit(&ctx->shared_handles, &expected,
                                                 t, memory_order_release,
                                                 memory_order_acquire)) {
      mtx_destroy(&t->mutex);
      free(t);
      return expected;
   }
   return t;
}

static void
npt_local_shared_entry_cleanup(struct npt_local_shared_entry *e)
{
   if (e->desc.base.fd >= 0)
      close(e->desc.base.fd);
   if (e->desc.base.version == 3u) {
      if (e->owns_iosurf_port &&
          (mach_port_t)e->desc.iosurface_mach_port != MACH_PORT_NULL)
         mach_port_deallocate(mach_task_self(),
                              (mach_port_t)e->desc.iosurface_mach_port);
      if (e->owns_event_port &&
          (mach_port_t)e->desc.shared_event_mach_port != MACH_PORT_NULL)
         mach_port_deallocate(mach_task_self(),
                              (mach_port_t)e->desc.shared_event_mach_port);
   }
}

static uint64_t
npt_shared_now_ns(void)
{
   return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void *
npt_shared_canonical_unk(void *obj)
{
   if (!obj)
      return NULL;
   void *unk = NULL;
   if (NPT_FAILED(npt_com_query_interface(obj, &NPT_IID_IUnknown, &unk)) || !unk)
      return obj;
   npt_com_release(unk);
   return unk;
}

static void
npt_shared_handles_sweep_locked(struct npt_context *ctx,
                                struct npt_shared_handle_table *t,
                                uint64_t now_ns)
{
   for (uint32_t i = 0; i < t->count;) {
      struct npt_local_shared_entry *e = &t->entries[i];
      if (e->owner_released && now_ns >= e->released_ns &&
          now_ns - e->released_ns >= NPT_LOCAL_SHARED_RELEASE_GRACE_NS) {
         npt_local_shared_entry_cleanup(e);
         t->entries[i] = t->entries[--t->count];
      } else {
         i++;
      }
   }
   atomic_store_explicit(&ctx->shared_handles_count, t->count,
                         memory_order_relaxed);
}

void
npt_shared_handles_fini(struct npt_context *ctx)
{
   struct npt_shared_handle_table *t =
      atomic_exchange_explicit(&ctx->shared_handles, NULL, memory_order_acq_rel);
   if (!t)
      return;
   for (uint32_t i = 0; i < t->count; i++)
      npt_local_shared_entry_cleanup(&t->entries[i]);
   free(t->entries);
   mtx_destroy(&t->mutex);
   free(t);
   atomic_store_explicit(&ctx->shared_handles_count, 0u,
                         memory_order_relaxed);
}

static uint32_t g_npt_shared_seq = 1;

struct npt_vr_dmtx_msg {
   uint32_t magic;       /* 'NVRD' = 0x4452564Eu */
   uint32_t version;     /* 1 */
   uint64_t token;
   uint32_t width;
   uint32_t height;
   uint32_t dxgi_format;
   uint32_t reserved;
   uint64_t stride;
   uint64_t size;
   uint64_t offset;
};

#define NPT_VR_DMTX_MAGIC      0x4452564Eu
#define NPT_VR_DMTX_VERSION    1u
#define NPT_VR_DMTX_VERSION_V2 2u
#define NPT_VR_DMTX_FLAG_IOSURFACE             (1u << 0)
#define NPT_VR_DMTX_FLAG_SHARED_EVENT          (1u << 1)
#define NPT_VR_DMTX_FLAG_SHARED_TEXTURE_HANDLE (1u << 2)
#define NPT_VR_MACH_MSG_ID                     0x4E565232u /* 'NVR2' */

struct npt_vr_dmtx_msg_v2 {
   uint32_t magic;        /* 'NVRD' = 0x4452564Eu */
   uint32_t version;      /* 2 */
   uint64_t token;
   uint32_t width;
   uint32_t height;
   uint32_t dxgi_format;
   uint32_t flags;        /* bit0=IOSURFACE, bit1=SHARED_EVENT, bit2=SHARED_TEXTURE_HANDLE */
   uint32_t iosurface_id;
   uint32_t reserved;
   uint64_t mach_token;
   uint64_t initial_val;
   uint64_t stride;
   uint64_t size;
};

struct npt_vr_mach_msg {
   mach_msg_header_t hdr;
   mach_msg_body_t body;
   mach_msg_port_descriptor_t ports[2];
   uint64_t mach_token;
   uint32_t flags;
   uint32_t pad;
};

/* Wire layout must stay bit-exact with Obelisk/vr-runtime/renderer/main.swift. */
_Static_assert(sizeof(struct npt_vr_mach_msg) == 72, "npt_vr_mach_msg size");
_Static_assert(offsetof(struct npt_vr_mach_msg, ports[0]) == 28, "ports[0] offset");
_Static_assert(offsetof(struct npt_vr_mach_msg, ports[1]) == 40, "ports[1] offset");
_Static_assert(offsetof(struct npt_vr_mach_msg, mach_token) == 56, "mach_token offset");
_Static_assert(offsetof(struct npt_vr_mach_msg, flags) == 64, "flags offset");

static _Atomic uint64_t g_npt_vr_mach_seq = 1;

static bool
npt_vr_needs_linear_export(void)
{
   char sock_path[128];
   int n = snprintf(sock_path, sizeof(sock_path),
                    "/tmp/obelisk-vr-dmtx-%u.sock", (unsigned)getuid());
   if (n <= 0 || (size_t)n >= sizeof(sock_path) || access(sock_path, F_OK) != 0)
      return false;

   static _Atomic uint64_t cached_state = 0; /* (ts_ms << 2) | (valid << 1) | val */
   const uint64_t now_ms = npt_shared_now_ns() / 1000000ull;
   const uint64_t state = atomic_load_explicit(&cached_state, memory_order_relaxed);
   if ((state & 2ull) != 0ull) {
      const uint64_t prev_ms = state >> 2;
      if (now_ms >= prev_ms && (now_ms - prev_ms) < 1000ull)
         return (state & 1ull) != 0ull;
   }

   bool need = true;
   char svc[64];
   snprintf(svc, sizeof(svc), "com.obelisk.vr.dmtx.%u", (unsigned)getuid());
   mach_port_t remote = MACH_PORT_NULL;
   kern_return_t kr = bootstrap_look_up(bootstrap_port, svc, &remote);
   if (kr == KERN_SUCCESS && remote != MACH_PORT_NULL) {
      mach_port_deallocate(mach_task_self(), remote);
      need = false;
   } else {
      if (remote != MACH_PORT_NULL)
         mach_port_deallocate(mach_task_self(), remote);
   }

   atomic_store_explicit(&cached_state, (now_ms << 2) | 2ull | (need ? 1ull : 0ull),
                         memory_order_relaxed);
   return need;
}

static uint64_t
npt_vr_next_mach_token(void)
{
   uint32_t seq = (uint32_t)atomic_fetch_add_explicit(&g_npt_vr_mach_seq, 1u,
                                                       memory_order_relaxed);
   if (seq == 0)
      seq = (uint32_t)atomic_fetch_add_explicit(&g_npt_vr_mach_seq, 1u,
                                                memory_order_relaxed);
   return ((uint64_t)(uint32_t)getpid() << 32) | (uint64_t)seq;
}

static int
npt_vr_connect_dmtx_sock(void)
{
   struct sockaddr_un addr;
   memset(&addr, 0, sizeof(addr));
   addr.sun_family = AF_UNIX;
   int path_len = snprintf(addr.sun_path, sizeof(addr.sun_path),
                           "/tmp/obelisk-vr-dmtx-%u.sock", (unsigned)getuid());
   if (path_len <= 0 || (size_t)path_len >= sizeof(addr.sun_path)) {
      npt_log("shared: VR DMTX export failed: socket path truncated");
      return -1;
   }

   int sock = socket(AF_UNIX, SOCK_STREAM, 0);
   if (sock < 0) {
      npt_log("shared: VR DMTX export failed: socket errno=%d (%s)",
              errno, strerror(errno));
      return -1;
   }

   int one = 1;
   setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
   struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
   setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

   if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
      if (errno != ENOENT)
         npt_log("shared: VR DMTX export failed: connect(%s) errno=%d (%s)",
                 addr.sun_path, errno, strerror(errno));
      close(sock);
      return -1;
   }
   return sock;
}

static bool
npt_vr_send_mach_ports(mach_port_t iosurf_port, mach_port_t event_port,
                       uint64_t mach_token, uint32_t flags)
{
   if (iosurf_port == MACH_PORT_NULL &&
       (!(flags & NPT_VR_DMTX_FLAG_SHARED_EVENT) || event_port == MACH_PORT_NULL)) {
      npt_log("shared: VR DMTX export failed: null iosurface mach port");
      return false;
   }

   char svc[64];
   snprintf(svc, sizeof(svc), "com.obelisk.vr.dmtx.%u", (unsigned)getuid());
   mach_port_t remote = MACH_PORT_NULL;
   kern_return_t kr = bootstrap_look_up(bootstrap_port, svc, &remote);
   if (kr != KERN_SUCCESS || remote == MACH_PORT_NULL) {
      npt_log("shared: VR DMTX export failed: bootstrap_look_up(%s) kr=%d port=0x%x",
              svc, (int)kr, (unsigned)remote);
      if (remote != MACH_PORT_NULL)
         mach_port_deallocate(mach_task_self(), remote);
      return false;
   }

   struct npt_vr_mach_msg msg;
   memset(&msg, 0, sizeof(msg));
   msg.hdr.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) |
                       MACH_MSGH_BITS_COMPLEX;
   msg.hdr.msgh_size = sizeof(msg);
   msg.hdr.msgh_remote_port = remote;
   msg.hdr.msgh_id = NPT_VR_MACH_MSG_ID;
   msg.body.msgh_descriptor_count = 2;

   msg.ports[0].name = iosurf_port;
   msg.ports[0].disposition = MACH_MSG_TYPE_COPY_SEND;
   msg.ports[0].type = MACH_MSG_PORT_DESCRIPTOR;

   /* Keep descriptor count == 2 with a valid port disposition even when
    * a port is MACH_PORT_NULL so offsets match NeptuneShare exactly. */
   msg.ports[1].name = event_port;
   msg.ports[1].disposition = MACH_MSG_TYPE_COPY_SEND;
   msg.ports[1].type = MACH_MSG_PORT_DESCRIPTOR;

   msg.mach_token = mach_token;
   msg.flags = flags;

   mach_msg_return_t mr = mach_msg(&msg.hdr, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                                   sizeof(msg), 0, MACH_PORT_NULL, 100,
                                   MACH_PORT_NULL);
   mach_port_deallocate(mach_task_self(), remote);
   if (mr != KERN_SUCCESS)
      npt_log("shared: VR DMTX export failed: mach_msg mr=0x%x", (unsigned)mr);
   return mr == KERN_SUCCESS;
}

static int32_t
npt_vr_export_fence(int sock, uint64_t token, void *fence_self,
                    uint64_t initial_val, struct npt_d3d_library *lib)
{
   mach_port_t event_port =
      (mach_port_t)lib->pfn_fence_create_shared_event_mach_port(fence_self);
   if (event_port == MACH_PORT_NULL) {
      npt_log("shared: VR fence export failed: null shared_event mach port");
      close(sock);
      return NPT_E_FAIL;
   }

   const uint64_t mach_token = npt_vr_next_mach_token();
   const uint32_t vr_flags = NPT_VR_DMTX_FLAG_SHARED_EVENT;
   const bool mach_sent =
      npt_vr_send_mach_ports(MACH_PORT_NULL, event_port, mach_token, vr_flags);
   mach_port_deallocate(mach_task_self(), event_port);
   if (!mach_sent) {
      close(sock);
      return NPT_E_FAIL;
   }

   struct npt_vr_dmtx_msg_v2 payload_v2;
   memset(&payload_v2, 0, sizeof(payload_v2));
   payload_v2.magic = NPT_VR_DMTX_MAGIC;
   payload_v2.version = NPT_VR_DMTX_VERSION_V2;
   payload_v2.token = token;
   payload_v2.flags = vr_flags;
   payload_v2.mach_token = mach_token;
   payload_v2.initial_val = initial_val;

   struct iovec iov = {
      .iov_base = &payload_v2,
      .iov_len = sizeof(payload_v2),
   };
   struct msghdr msg;
   memset(&msg, 0, sizeof(msg));
   msg.msg_iov = &iov;
   msg.msg_iovlen = 1;

   ssize_t sent = sendmsg(sock, &msg, 0);
   const int send_err = errno;
   close(sock);
   if (sent != (ssize_t)iov.iov_len) {
      npt_log("shared: VR fence export failed: sendmsg token=0x%" PRIx64
              " sent=%zd/%zu errno=%d (%s)",
              token, sent, iov.iov_len, send_err, strerror(send_err));
      return NPT_E_FAIL;
   }

   npt_log("shared: exported VR fence v2 token=0x%" PRIx64 " initial_val=%" PRIu64,
           token, initial_val);
   return 0; /* S_OK */
}

static void
npt_vr_export_dmtx(uint64_t token, const struct npt_darwin_shared_texture *pod,
                   void *dxgi_resource_self)
{
   if (!pod)
      return;

   /* Connect to the VR runtime listener BEFORE creating or sending Mach ports
    * so inactive VR sessions never orphan Mach send rights in transit. */
   int sock = npt_vr_connect_dmtx_sock();
   if (sock < 0)
      return;

   struct npt_d3d_library *lib = npt_renderer_get_library();
   mach_port_t iosurf_port = MACH_PORT_NULL;
   mach_port_t event_port = MACH_PORT_NULL;
   uint32_t iosurf_id = 0;
   uint32_t pod_flags = 0;
   bool iosurf_owned = false;

   if (pod->version == 3u) {
      const struct npt_darwin_shared_texture_v3 *v3 =
         (const struct npt_darwin_shared_texture_v3 *)pod;
      iosurf_id = v3->iosurface_id;
      iosurf_port = (mach_port_t)v3->iosurface_mach_port;
      event_port = (mach_port_t)v3->shared_event_mach_port;
      pod_flags = v3->flags;
   }

   if ((!iosurf_id || iosurf_port == MACH_PORT_NULL) &&
       lib && dxgi_resource_self &&
       (lib->pfn_texture_iosurface_id ||
        lib->pfn_texture_create_iosurface_mach_port)) {
      void *tex2d = NULL;
      if (NPT_SUCCEEDED(npt_com_query_interface(dxgi_resource_self,
                                                &NPT_IID_ID3D11Texture2D,
                                                &tex2d)) && tex2d) {
         if (!iosurf_id && lib->pfn_texture_iosurface_id)
            iosurf_id = lib->pfn_texture_iosurface_id(tex2d);
         if (iosurf_port == MACH_PORT_NULL &&
             lib->pfn_texture_create_iosurface_mach_port) {
            iosurf_port = (mach_port_t)lib->pfn_texture_create_iosurface_mach_port(
               tex2d);
            iosurf_owned = (iosurf_port != MACH_PORT_NULL);
         }
         npt_com_release(tex2d);
      }
   }

   uint64_t mach_token = 0;
   uint32_t vr_flags = 0;
   bool mach_sent = false;
   if (iosurf_port != MACH_PORT_NULL || event_port != MACH_PORT_NULL) {
      mach_token = npt_vr_next_mach_token();
      if (iosurf_port != MACH_PORT_NULL) {
         if (!iosurf_owned &&
             (pod_flags & NPT_VR_DMTX_FLAG_SHARED_TEXTURE_HANDLE)) {
            vr_flags = NPT_VR_DMTX_FLAG_SHARED_TEXTURE_HANDLE |
                       (pod_flags & NPT_VR_DMTX_FLAG_IOSURFACE);
         } else {
            vr_flags = NPT_VR_DMTX_FLAG_IOSURFACE;
         }
      }
      if (event_port != MACH_PORT_NULL)
         vr_flags |= NPT_VR_DMTX_FLAG_SHARED_EVENT;
      mach_sent = npt_vr_send_mach_ports(iosurf_port, event_port, mach_token,
                                         vr_flags);
      if (!mach_sent) {
         mach_token = 0;
         vr_flags = 0;
      }
   }
   if (iosurf_owned && iosurf_port != MACH_PORT_NULL)
      mach_port_deallocate(mach_task_self(), iosurf_port);

   if (!mach_sent && pod->fd < 0) {
      npt_log("shared: VR DMTX export failed: token=0x%" PRIx64
              " no Mach port and no shm fd (ver=%u fd=%d iosurf_id=%u port=0x%x)",
              token, pod->version, pod->fd, iosurf_id, (unsigned)iosurf_port);
      close(sock);
      return;
   }

   struct npt_vr_dmtx_msg payload_v1;
   struct npt_vr_dmtx_msg_v2 payload_v2;
   struct iovec iov;
   if (mach_sent) {
      memset(&payload_v2, 0, sizeof(payload_v2));
      payload_v2.magic = NPT_VR_DMTX_MAGIC;
      payload_v2.version = NPT_VR_DMTX_VERSION_V2;
      payload_v2.token = token;
      payload_v2.width = pod->width;
      payload_v2.height = pod->height;
      payload_v2.dxgi_format = pod->dxgi_format;
      payload_v2.flags = vr_flags;
      payload_v2.iosurface_id = iosurf_id;
      payload_v2.mach_token = mach_token;
      payload_v2.stride = pod->stride;
      payload_v2.size = pod->size;
      iov.iov_base = &payload_v2;
      iov.iov_len = sizeof(payload_v2);
   } else {
      memset(&payload_v1, 0, sizeof(payload_v1));
      payload_v1.magic = NPT_VR_DMTX_MAGIC;
      payload_v1.version = NPT_VR_DMTX_VERSION;
      payload_v1.token = token;
      payload_v1.width = pod->width;
      payload_v1.height = pod->height;
      payload_v1.dxgi_format = pod->dxgi_format;
      payload_v1.stride = pod->stride;
      payload_v1.size = pod->size;
      payload_v1.offset = pod->offset;
      iov.iov_base = &payload_v1;
      iov.iov_len = sizeof(payload_v1);
   }

   union {
      char buf[CMSG_SPACE(sizeof(int))];
      struct cmsghdr align;
   } cmsg_u;
   memset(&cmsg_u, 0, sizeof(cmsg_u));

   struct msghdr msg;
   memset(&msg, 0, sizeof(msg));
   msg.msg_iov = &iov;
   msg.msg_iovlen = 1;
   if (pod->fd >= 0) {
      msg.msg_control = cmsg_u.buf;
      msg.msg_controllen = sizeof(cmsg_u.buf);
      struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(int));
      int send_fd = pod->fd;
      memcpy(CMSG_DATA(cm), &send_fd, sizeof(send_fd));
   }

   ssize_t sent = sendmsg(sock, &msg, 0);
   const int send_err = errno;
   close(sock);
   if (sent == (ssize_t)iov.iov_len) {
      npt_log("shared: exported VR DMTX v%u token=0x%" PRIx64 " (%ux%u fmt=%u stride=%" PRIu64 "%s)",
              mach_sent ? 2u : 1u, token, pod->width, pod->height,
              pod->dxgi_format, pod->stride,
              (vr_flags & NPT_VR_DMTX_FLAG_SHARED_TEXTURE_HANDLE)
                 ? " mach-shared-tex"
                 : (mach_sent ? " mach-iosurface" : ""));
   } else {
      npt_log("shared: VR DMTX export failed: sendmsg token=0x%" PRIx64
              " sent=%zd/%zu errno=%d (%s)",
              token, sent, iov.iov_len, send_err, strerror(send_err));
   }
}

static uint64_t
npt_shared_handles_insert(struct npt_context *ctx,
                          const struct npt_darwin_shared_texture *src,
                          bool is_nt, void *owner_unk)
{
   struct npt_shared_handle_table *t = npt_shared_handles_ensure(ctx);
   if (!t)
      return 0;

   const uint64_t now = npt_shared_now_ns();
   mtx_lock(&t->mutex);
   npt_shared_handles_sweep_locked(ctx, t, now);
   if (!is_nt && owner_unk) {
      for (uint32_t i = 0; i < t->count; i++) {
         struct npt_local_shared_entry *e = &t->entries[i];
         if (e->owner_unk == owner_unk && !e->is_nt && !e->owner_released) {
            const uint64_t existing = e->token;
            mtx_unlock(&t->mutex);
            return existing;
         }
      }
   }
   mtx_unlock(&t->mutex);

   struct npt_darwin_shared_texture_v3 copy_desc;
   memset(&copy_desc, 0, sizeof(copy_desc));
   if (src->version == 3u) {
      copy_desc = *(const struct npt_darwin_shared_texture_v3 *)src;
   } else {
      copy_desc.base = *src;
   }

   int fd_copy = -1;
   if (src->fd >= 0) {
      fd_copy = dup(src->fd);
      if (fd_copy < 0)
         return 0;
      int fdflags = fcntl(fd_copy, F_GETFD);
      if (fdflags >= 0)
         fcntl(fd_copy, F_SETFD, fdflags | FD_CLOEXEC);
   } else if (src->version != 3u ||
              (!copy_desc.iosurface_id &&
               (mach_port_t)copy_desc.iosurface_mach_port == MACH_PORT_NULL)) {
      return 0;
   }
   copy_desc.base.fd = fd_copy;

   bool owns_iosurf = false;
   bool owns_event = false;
   if (copy_desc.base.version == 3u) {
      if ((mach_port_t)copy_desc.iosurface_mach_port != MACH_PORT_NULL) {
         if (mach_port_mod_refs(mach_task_self(),
                                (mach_port_t)copy_desc.iosurface_mach_port,
                                MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS)
            owns_iosurf = true;
      }
      if ((mach_port_t)copy_desc.shared_event_mach_port != MACH_PORT_NULL) {
         if (mach_port_mod_refs(mach_task_self(),
                                (mach_port_t)copy_desc.shared_event_mach_port,
                                MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS)
            owns_event = true;
      }
   }

   mtx_lock(&t->mutex);
   if (!is_nt && owner_unk) {
      for (uint32_t i = 0; i < t->count; i++) {
         struct npt_local_shared_entry *e = &t->entries[i];
         if (e->owner_unk == owner_unk && !e->is_nt && !e->owner_released) {
            const uint64_t existing = e->token;
            mtx_unlock(&t->mutex);
            struct npt_local_shared_entry tmp = {
               .desc = copy_desc,
               .owns_iosurf_port = owns_iosurf,
               .owns_event_port = owns_event,
            };
            npt_local_shared_entry_cleanup(&tmp);
            return existing;
         }
      }
   }

   if (t->count >= NPT_LOCAL_SHARED_MAX_ENTRIES) {
      /* Evict oldest slot to prevent unbounded handle/fd accumulation. */
      npt_local_shared_entry_cleanup(&t->entries[0]);
      memmove(&t->entries[0], &t->entries[1],
              (t->count - 1) * sizeof(t->entries[0]));
      t->count--;
   } else if (t->count == t->cap) {
      uint32_t new_cap = t->cap ? t->cap * 2 : 16;
      struct npt_local_shared_entry *n =
         realloc(t->entries, new_cap * sizeof(*n));
      if (!n) {
         mtx_unlock(&t->mutex);
         struct npt_local_shared_entry tmp = {
            .desc = copy_desc,
            .owns_iosurf_port = owns_iosurf,
            .owns_event_port = owns_event,
         };
         npt_local_shared_entry_cleanup(&tmp);
         return 0;
      }
      t->entries = n;
      t->cap = new_cap;
   }

   uint32_t seq = __atomic_fetch_add(&g_npt_shared_seq, 1u, __ATOMIC_RELAXED);
   t->next_seq = seq + 1u;
   /* Aligned opaque tokens unique across worker processes and contexts:
    * NT handles stay in 0x10000000..0x3FFFFFFC, KMT handles in 0x40000000..0x7FFFFFFC. */
   uint64_t pid_bits = ((uint64_t)((uint32_t)getpid() & 0x3FFu)) << 18;
   uint64_t seq_bits = ((uint64_t)(seq & 0xFFFFu)) << 2;
   uint64_t token = is_nt ? (0x10000000ull | pid_bits | seq_bits)
                          : (0x40000000ull | pid_bits | seq_bits);
   struct npt_local_shared_entry *e = &t->entries[t->count++];
   e->token = token;
   e->owner_unk = owner_unk;
   e->is_nt = is_nt;
   e->owner_released = false;
   e->released_ns = 0;
   e->desc = copy_desc;
   e->owns_iosurf_port = owns_iosurf;
   e->owns_event_port = owns_event;
   atomic_store_explicit(&ctx->shared_handles_count, t->count,
                         memory_order_relaxed);
   mtx_unlock(&t->mutex);
   return token;
}

static bool
npt_shared_handles_lookup_retained(struct npt_context *ctx, uint64_t token,
                                   struct npt_local_shared_entry *out)
{
   struct npt_shared_handle_table *t =
      atomic_load_explicit(&ctx->shared_handles, memory_order_acquire);
   if (!t || !token)
      return false;

   bool found = false;
   mtx_lock(&t->mutex);
   for (uint32_t i = 0; i < t->count; i++) {
      if (t->entries[i].token == token) {
         *out = t->entries[i];
         out->owns_iosurf_port = false;
         out->owns_event_port = false;
         if (out->desc.base.fd >= 0) {
            int dup_fd = dup(out->desc.base.fd);
            if (dup_fd >= 0) {
               int fdflags = fcntl(dup_fd, F_GETFD);
               if (fdflags >= 0)
                  fcntl(dup_fd, F_SETFD, fdflags | FD_CLOEXEC);
            }
            out->desc.base.fd = dup_fd;
            if (dup_fd < 0)
               break;
         }
         if (out->desc.base.version == 3u) {
            if ((mach_port_t)out->desc.iosurface_mach_port != MACH_PORT_NULL &&
                mach_port_mod_refs(mach_task_self(),
                                   (mach_port_t)out->desc.iosurface_mach_port,
                                   MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS)
               out->owns_iosurf_port = true;
            if ((mach_port_t)out->desc.shared_event_mach_port != MACH_PORT_NULL &&
                mach_port_mod_refs(mach_task_self(),
                                   (mach_port_t)out->desc.shared_event_mach_port,
                                   MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS)
               out->owns_event_port = true;
         }
         found = true;
         break;
      }
   }
   mtx_unlock(&t->mutex);
   return found;
}

void
npt_shared_handles_on_release_object(struct npt_context *ctx, void *host_obj)
{
   if (!ctx || !host_obj)
      return;
   if (atomic_load_explicit(&ctx->shared_handles_count, memory_order_relaxed) == 0u)
      return;
   struct npt_shared_handle_table *t =
      atomic_load_explicit(&ctx->shared_handles, memory_order_acquire);
   if (!t)
      return;

   /* Only retire shared entries when this release drops the last host ref. */
   const uint32_t refs = npt_com_add_ref(host_obj);
   npt_com_release(host_obj);
   if (refs != 2u)
      return;

   void *owner_unk = npt_shared_canonical_unk(host_obj);
   const uint64_t now = npt_shared_now_ns();
   mtx_lock(&t->mutex);
   npt_shared_handles_sweep_locked(ctx, t, now);
   for (uint32_t i = 0; i < t->count;) {
      struct npt_local_shared_entry *e = &t->entries[i];
      if (e->owner_unk == owner_unk) {
         if (!e->is_nt) {
            npt_local_shared_entry_cleanup(e);
            t->entries[i] = t->entries[--t->count];
            continue;
         }
         if (!e->owner_released) {
            e->owner_released = true;
            e->released_ns = now;
         }
      }
      i++;
   }
   atomic_store_explicit(&ctx->shared_handles_count, t->count,
                         memory_order_relaxed);
   mtx_unlock(&t->mutex);
}

void
npt_shared_handles_gc(struct npt_context *ctx, uint64_t now_ns)
{
   if (!ctx)
      return;
   if (atomic_load_explicit(&ctx->shared_handles_count, memory_order_relaxed) == 0u)
      return;
   struct npt_shared_handle_table *t =
      atomic_load_explicit(&ctx->shared_handles, memory_order_acquire);
   if (!t)
      return;
   mtx_lock(&t->mutex);
   npt_shared_handles_sweep_locked(ctx, t, now_ns);
   mtx_unlock(&t->mutex);
}

static HRESULT
export_local_shared_handle(struct npt_dispatch_context *dctx,
                           void *dxgi_resource_self,
                           bool is_nt,
                           HANDLE *out_handle)
{
   if (!out_handle)
      return NPT_E_INVALIDARG;
   *out_handle = (HANDLE)0;

   /* Both IDXGIResource and IDXGIResource1 share GetSharedHandle at the same vtable slot. */
   PFN_IDXGIResource_GetSharedHandle get_shared = NPT_COM_VTBL_FUNC(
      PFN_IDXGIResource_GetSharedHandle,
      npt_com_vtable(dxgi_resource_self),
      NPT_VTBL_IDXGIResource_GetSharedHandle);

   HANDLE host_handle = (HANDLE)0;
   HRESULT hr = get_shared(dxgi_resource_self, &host_handle);
   if (NPT_FAILED(hr) || !host_handle) {
      npt_log("shared: local %s host GetSharedHandle failed (hr=0x%x handle=%p)",
              is_nt ? "CreateSharedHandle" : "GetSharedHandle", hr, host_handle);
      return NPT_FAILED(hr) ? hr : NPT_E_INVALIDARG;
   }

   const struct npt_darwin_shared_texture *pod =
      (const struct npt_darwin_shared_texture *)(uintptr_t)host_handle;
   if (pod->magic != NPT_DARWIN_SHARED_TEXTURE_MAGIC ||
       (pod->version != NPT_DARWIN_SHARED_HANDLE_VERSION && pod->version != 3u) ||
       (pod->fd < 0 && pod->version != 3u)) {
      npt_log("shared: local %s bad DMTX descriptor (magic=0x%x ver=%u fd=%d)",
              is_nt ? "CreateSharedHandle" : "GetSharedHandle",
              pod->magic, pod->version, pod->fd);
      return NPT_E_INVALIDARG;
   }

   void *owner_unk = npt_shared_canonical_unk(dxgi_resource_self);
   uint64_t token = npt_shared_handles_insert(
      npt_context_from_dispatch(dctx), pod, is_nt, owner_unk);
   if (!token)
      return NPT_E_FAIL;

   npt_vr_export_dmtx(token, pod, dxgi_resource_self);

   *out_handle = (HANDLE)(uintptr_t)token;
   npt_log("shared: local %s %ux%u fmt=%u misc=0x%x -> token=0x%" PRIx64,
           is_nt ? "CreateSharedHandle" : "GetSharedHandle",
           pod->width, pod->height, pod->dxgi_format, pod->misc_flags, token);
   return 0; /* S_OK */
}

static HRESULT
open_local_shared_resource(struct npt_dispatch_context *dctx,
                           void *d3d11_device_self,
                           HANDLE guest_handle,
                           const IID *riid,
                           void **ppResource,
                           const char *method_name)
{
   if (ppResource)
      *ppResource = NULL;
   if (!guest_handle || !riid || !ppResource)
      return NPT_E_INVALIDARG;

   struct npt_local_shared_entry tmp;
   uint64_t token = (uint64_t)(uintptr_t)guest_handle;
   if (!npt_shared_handles_lookup_retained(npt_context_from_dispatch(dctx), token, &tmp)) {
      npt_log("shared: %s unknown token 0x%" PRIx64, method_name, token);
      return NPT_E_INVALIDARG;
   }

   /* Both ID3D11Device and ID3D11Device1 share OpenSharedResource at the same vtable slot. */
   PFN_ID3D11Device_OpenSharedResource open_shared = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Device_OpenSharedResource,
      npt_com_vtable(d3d11_device_self),
      NPT_VTBL_ID3D11Device_OpenSharedResource);

   HRESULT hr = open_shared(d3d11_device_self, (HANDLE)(uintptr_t)&tmp.desc, riid, ppResource);
   npt_log("shared: %s token=0x%" PRIx64 " (%ux%u fmt=%u) -> hr=0x%x obj=%p",
           method_name, token, tmp.desc.base.width, tmp.desc.base.height,
           tmp.desc.base.dxgi_format, hr, *ppResource);
   npt_local_shared_entry_cleanup(&tmp);
   return hr;
}

static void
flush_keyed_mutex_device(void *keyed_mutex_self)
{
   PFN_IDXGIDeviceSubObject_GetDevice get_device = NPT_COM_VTBL_FUNC(
      PFN_IDXGIDeviceSubObject_GetDevice,
      npt_com_vtable(keyed_mutex_self),
      NPT_VTBL_IDXGIDeviceSubObject_GetDevice);

   void *dev = NULL;
   if (NPT_FAILED(get_device(keyed_mutex_self, &NPT_IID_ID3D11Device, &dev)) || !dev)
      return;

   PFN_ID3D11Device_GetImmediateContext get_imm = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Device_GetImmediateContext,
      npt_com_vtable(dev),
      NPT_VTBL_ID3D11Device_GetImmediateContext);

   ID3D11DeviceContext *imm = NULL;
   get_imm(dev, &imm);
   if (imm) {
      PFN_ID3D11DeviceContext_Flush flush = NPT_COM_VTBL_FUNC(
         PFN_ID3D11DeviceContext_Flush,
         npt_com_vtable(imm),
         NPT_VTBL_ID3D11DeviceContext_Flush);
      flush(imm);
      npt_com_release(imm);
   }
   npt_com_release(dev);
}

#else /* !__APPLE__ */

void
npt_shared_handles_fini(UNUSED struct npt_context *ctx)
{
}

void
npt_shared_handles_on_release_object(UNUSED struct npt_context *ctx,
                                     UNUSED void *host_obj)
{
}

void
npt_shared_handles_gc(UNUSED struct npt_context *ctx, UNUSED uint64_t now_ns)
{
}

#endif /* __APPLE__ */

/* -------------------------------------------------------------------- */
/* Texture2D creation: translate SHARED_NTHANDLE -> SHARED on macOS     */
/* -------------------------------------------------------------------- */

static HRESULT
override_ID3D11Device_CreateTexture2D(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device_CreateTexture2D *args,
   PFN_ID3D11Device_CreateTexture2D original)
{
   if (ctx && args->pDesc && !args->pInitialData && args->ppTexture2D &&
       args->pDesc->Usage == D3D11_USAGE_STAGING &&
       args->pDesc->BindFlags == 0 && args->pDesc->MiscFlags == 0 &&
       args->pDesc->SampleDesc.Count <= 1u &&
       args->pDesc->SampleDesc.Quality == 0 && args->pDesc->MipLevels > 0) {
      void *cached = npt_staging_pool_acquire(
         npt_context_from_dispatch(ctx), args->_self,
         args->pDesc->Width, args->pDesc->Height,
         args->pDesc->MipLevels, args->pDesc->ArraySize,
         args->pDesc->Format, args->pDesc->CPUAccessFlags);
      if (cached) {
         *args->ppTexture2D = (ID3D11Texture2D *)cached;
         args->ret = 0;
         return args->ret;
      }
   }
#ifdef __APPLE__
   if (args->pDesc &&
       (args->pDesc->MiscFlags & (D3D11_RESOURCE_MISC_SHARED |
                                  D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                                  D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX))) {
      D3D11_TEXTURE2D_DESC desc = *args->pDesc;
      uint32_t orig_misc = desc.MiscFlags;
      if (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) {
         desc.MiscFlags &= ~D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
         if (!(desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)))
            desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED;
      }
      if (!(desc.MiscFlags & NPT_D3D11_MISC_LINEAR_EXPORT) &&
          (desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) &&
          npt_vr_needs_linear_export())
         desc.MiscFlags |= NPT_D3D11_MISC_LINEAR_EXPORT;
      if (desc.MiscFlags != orig_misc) {
         args->ret = original(args->_self, &desc, args->pInitialData, args->ppTexture2D);
         npt_log("shared: CreateTexture2D %ux%u fmt=%u misc=0x%x->0x%x -> hr=0x%x",
                 desc.Width, desc.Height, desc.Format, orig_misc, desc.MiscFlags, args->ret);
         return args->ret;
      }
   }
#endif
   args->ret = original(args->_self, args->pDesc, args->pInitialData, args->ppTexture2D);
   return args->ret;
}

static HRESULT
override_ID3D11Device3_CreateTexture2D1(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device3_CreateTexture2D1 *args,
   PFN_ID3D11Device3_CreateTexture2D1 original)
{
   if (ctx && args->pDesc1 && !args->pInitialData && args->ppTexture2D &&
       args->pDesc1->Usage == D3D11_USAGE_STAGING &&
       args->pDesc1->BindFlags == 0 && args->pDesc1->MiscFlags == 0 &&
       args->pDesc1->TextureLayout == 0 &&
       args->pDesc1->SampleDesc.Count <= 1u &&
       args->pDesc1->SampleDesc.Quality == 0 && args->pDesc1->MipLevels > 0) {
      void *cached = npt_staging_pool_acquire(
         npt_context_from_dispatch(ctx), args->_self,
         args->pDesc1->Width, args->pDesc1->Height,
         args->pDesc1->MipLevels, args->pDesc1->ArraySize,
         args->pDesc1->Format, args->pDesc1->CPUAccessFlags);
      if (cached) {
         void *tex1 = NULL;
         if (!NPT_FAILED(npt_com_query_interface(cached, &NPT_IID_ID3D11Texture2D1, &tex1)) && tex1) {
            npt_com_release(cached);
            *args->ppTexture2D = (ID3D11Texture2D1 *)tex1;
            args->ret = 0;
            return args->ret;
         }
         npt_com_release(cached);
      }
   }
#ifdef __APPLE__
   if (args->pDesc1 &&
       (args->pDesc1->MiscFlags & (D3D11_RESOURCE_MISC_SHARED |
                                   D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                                   D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX))) {
      D3D11_TEXTURE2D_DESC1 desc = *args->pDesc1;
      uint32_t orig_misc = desc.MiscFlags;
      if (desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) {
         desc.MiscFlags &= ~D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
         if (!(desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)))
            desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED;
      }
      if (!(desc.MiscFlags & NPT_D3D11_MISC_LINEAR_EXPORT) &&
          (desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) &&
          npt_vr_needs_linear_export())
         desc.MiscFlags |= NPT_D3D11_MISC_LINEAR_EXPORT;
      if (desc.MiscFlags != orig_misc) {
         args->ret = original(args->_self, &desc, args->pInitialData, args->ppTexture2D);
         npt_log("shared: CreateTexture2D1 %ux%u fmt=%u misc=0x%x->0x%x -> hr=0x%x",
                 desc.Width, desc.Height, desc.Format, orig_misc, desc.MiscFlags, args->ret);
         return args->ret;
      }
   }
#endif
   args->ret = original(args->_self, args->pDesc1, args->pInitialData, args->ppTexture2D);
   return args->ret;
}

/* -------------------------------------------------------------------- */
/* Outbound: Create*SharedHandle / GetSharedHandle                      */
/* -------------------------------------------------------------------- */

static HRESULT
override_IDXGIResource_GetSharedHandle(
   struct npt_dispatch_context *ctx,
   struct npt_command_IDXGIResource_GetSharedHandle *args,
   UNUSED PFN_IDXGIResource_GetSharedHandle original)
{
#ifdef __APPLE__
   args->ret = export_local_shared_handle(ctx, args->_self, false, args->pSharedHandle);
   return args->ret;
#else
   if (args->pSharedHandle)
      *args->pSharedHandle = (HANDLE)0;
   args->ret = NPT_E_INVALIDARG;
   return args->ret;
#endif
}

static HRESULT
override_IDXGIResource1_CreateSharedHandle(
   struct npt_dispatch_context *ctx,
   struct npt_command_IDXGIResource1_CreateSharedHandle *args,
   UNUSED PFN_IDXGIResource1_CreateSharedHandle original)
{
#ifdef __APPLE__
   if (args->lpName) {
      if (args->pHandle)
         *args->pHandle = (HANDLE)0;
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }
   args->ret = export_local_shared_handle(ctx, args->_self, true, args->pHandle);
   return args->ret;
#else
   if (args->pHandle)
      *args->pHandle = (HANDLE)0;
   args->ret = NPT_E_INVALIDARG;
   return args->ret;
#endif
}

static HRESULT
reject_ID3D11Fence_CreateSharedHandle(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Fence_CreateSharedHandle *args,
   UNUSED PFN_ID3D11Fence_CreateSharedHandle original)
{
#ifdef __APPLE__
   if (args->pHandle)
      *args->pHandle = (HANDLE)0;
   if (!args->pHandle || args->lpName) {
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }

   struct npt_d3d_library *lib = npt_renderer_get_library();
   if (!lib || !lib->pfn_fence_create_shared_event_mach_port) {
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }

   /* Connect before minting a token or querying fence state so absent
    * VR sessions fail cleanly with E_INVALIDARG. */
   int sock = npt_vr_connect_dmtx_sock();
   if (sock < 0) {
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }

   uint32_t seq = __atomic_fetch_add(&g_npt_shared_seq, 1u, __ATOMIC_RELAXED);
   uint64_t pid_bits = ((uint64_t)((uint32_t)getpid() & 0x3FFu)) << 18;
   uint64_t seq_bits = ((uint64_t)(seq & 0xFFFFu)) << 2;
   uint64_t token = 0x10000000ull | pid_bits | seq_bits;

   PFN_ID3D11Fence_GetCompletedValue get_val = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Fence_GetCompletedValue,
      npt_com_vtable(args->_self),
      NPT_VTBL_ID3D11Fence_GetCompletedValue);
   const uint64_t initial_val = get_val ? get_val(args->_self) : 0ull;

   const int32_t export_hr =
      npt_vr_export_fence(sock, token, args->_self, initial_val, lib);
   if (export_hr != 0) {
      args->ret = export_hr;
      return args->ret;
   }

   *args->pHandle = (HANDLE)(uintptr_t)token;
   args->ret = 0; /* S_OK */
   return args->ret;
#else
   if (args->pHandle)
      *args->pHandle = (HANDLE)0;
   args->ret = NPT_E_INVALIDARG;
   return args->ret;
#endif
}

/* -------------------------------------------------------------------- */
/* Inbound: OpenShared*                                                 */
/* -------------------------------------------------------------------- */

static HRESULT
override_ID3D11Device_OpenSharedResource(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device_OpenSharedResource *args,
   UNUSED PFN_ID3D11Device_OpenSharedResource original)
{
#ifdef __APPLE__
   args->ret = open_local_shared_resource(
      ctx, args->_self, args->hResource, args->ReturnedInterface,
      args->ppResource, "OpenSharedResource");
   return args->ret;
#else
   if (args->ppResource)
      *args->ppResource = NULL;
   args->ret = NPT_E_INVALIDARG;
   return args->ret;
#endif
}

static HRESULT
override_ID3D11Device1_OpenSharedResource1(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device1_OpenSharedResource1 *args,
   UNUSED PFN_ID3D11Device1_OpenSharedResource1 original)
{
#ifdef __APPLE__
   args->ret = open_local_shared_resource(
      ctx, args->_self, args->hResource, args->returnedInterface,
      args->ppResource, "OpenSharedResource1");
   return args->ret;
#else
   if (args->ppResource)
      *args->ppResource = NULL;
   args->ret = NPT_E_INVALIDARG;
   return args->ret;
#endif
}

static HRESULT
reject_ID3D11Device1_OpenSharedResourceByName(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device1_OpenSharedResourceByName *args,
   UNUSED PFN_ID3D11Device1_OpenSharedResourceByName original)
{
   if (args->ppResource)
      *args->ppResource = NULL;
   args->ret = NPT_E_INVALIDARG;
   return args->ret;
}

static HRESULT
reject_ID3D11Device5_OpenSharedFence(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device5_OpenSharedFence *args,
   UNUSED PFN_ID3D11Device5_OpenSharedFence original)
{
   if (args->ppFence)
      *args->ppFence = NULL;
   args->ret = NPT_E_INVALIDARG;
   return args->ret;
}

static HRESULT
override_ID3D11Device5_CreateFence(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device5_CreateFence *args,
   PFN_ID3D11Device5_CreateFence original)
{
   D3D11_FENCE_FLAG flags = args->Flags;
#ifdef __APPLE__
   /* Native DXMT fails CreateFence with E_FAIL when D3D11_FENCE_FLAG_SHARED
    * (0x2) or D3D11_FENCE_FLAG_SHARED_CROSS_ADAPTER (0x4) is set because
    * D3DKMT is unavailable in dxmt-native.framework.  Strip those flags so
    * DXMT creates a normal MTLSharedEvent-backed fence instead of leaving the
    * guest's async fence ID unregistered on the host. */
   struct npt_d3d_library *lib = npt_renderer_get_library();
   if (lib && lib->backend == NPT_BACKEND_DXMT)
      flags = (D3D11_FENCE_FLAG)(flags & ~(0x2u | 0x4u));
#endif
   args->ret = original(args->_self, args->InitialValue, flags,
                        args->ReturnedInterface, args->ppFence);
   return args->ret;
}

/* -------------------------------------------------------------------- */
/* IDXGIKeyedMutex: native DXMT stubs AcquireSync/ReleaseSync           */
/* -------------------------------------------------------------------- */

static HRESULT
override_IDXGIKeyedMutex_AcquireSync(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_IDXGIKeyedMutex_AcquireSync *args,
   PFN_IDXGIKeyedMutex_AcquireSync original)
{
#ifdef __APPLE__
   static bool logged;
   if (!logged) {
      logged = true;
      npt_log("shared: IDXGIKeyedMutex::AcquireSync active (key=%" PRIu64 ")",
              (uint64_t)args->Key);
   }
   (void)original;
   args->ret = 0; /* S_OK */
   return args->ret;
#else
   args->ret = original(args->_self, args->Key, args->dwMilliseconds);
   return args->ret;
#endif
}

static HRESULT
override_IDXGIKeyedMutex_ReleaseSync(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_IDXGIKeyedMutex_ReleaseSync *args,
   PFN_IDXGIKeyedMutex_ReleaseSync original)
{
#ifdef __APPLE__
   (void)original;
   flush_keyed_mutex_device(args->_self);
   args->ret = 0; /* S_OK */
   return args->ret;
#else
   args->ret = original(args->_self, args->Key);
   return args->ret;
#endif
}

/* -------------------------------------------------------------------- */
/* Override tables                                                      */
/* -------------------------------------------------------------------- */

struct npt_dispatch_idxgiresource_overrides npt_idxgiresource_overrides = {
   .GetSharedHandle = override_IDXGIResource_GetSharedHandle,
};

struct npt_dispatch_idxgiresource1_overrides npt_idxgiresource1_overrides = {
   .CreateSharedHandle = override_IDXGIResource1_CreateSharedHandle,
};

struct npt_dispatch_idxgikeyedmutex_overrides npt_idxgikeyedmutex_overrides = {
   .AcquireSync = override_IDXGIKeyedMutex_AcquireSync,
   .ReleaseSync = override_IDXGIKeyedMutex_ReleaseSync,
};

struct npt_dispatch_id3d11device_overrides npt_id3d11device_overrides = {
   .CreateTexture2D = override_ID3D11Device_CreateTexture2D,
   .OpenSharedResource = override_ID3D11Device_OpenSharedResource,
};

struct npt_dispatch_id3d11device1_overrides npt_id3d11device1_overrides = {
   .OpenSharedResource1 = override_ID3D11Device1_OpenSharedResource1,
   .OpenSharedResourceByName = reject_ID3D11Device1_OpenSharedResourceByName,
};

struct npt_dispatch_id3d11device3_overrides npt_id3d11device3_overrides = {
   .CreateTexture2D1 = override_ID3D11Device3_CreateTexture2D1,
};

struct npt_dispatch_id3d11device5_overrides npt_id3d11device5_overrides = {
   .OpenSharedFence = reject_ID3D11Device5_OpenSharedFence,
   .CreateFence = override_ID3D11Device5_CreateFence,
};

struct npt_dispatch_id3d11fence_overrides npt_id3d11fence_overrides = {
   .CreateSharedHandle = reject_ID3D11Fence_CreateSharedHandle,
};
