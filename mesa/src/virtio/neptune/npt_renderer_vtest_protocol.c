/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include <stdlib.h>
#include <string.h>

#include "npt_common.h"
#include "npt_renderer_vtest_protocol.h"
#include "vtest/vtest_protocol.h"

void
npt_vtest_proto_read(struct npt_vtest_protocol *p, void *buf, size_t size)
{
   uint8_t *ptr = buf;
   while (size && !p->dead) {
      long r = p->transport->read(p->transport_ctx, ptr, size);
      if (r <= 0) {
         npt_log("vtest read failed: r=%ld, remaining=%zu -- connection lost",
                 r, size);
         p->dead = true;
         break;
      }
      ptr += r;
      size -= r;
   }
   if (size)
      memset(ptr, 0, size);
}

void
npt_vtest_proto_write(struct npt_vtest_protocol *p, const void *buf, size_t size)
{
   const uint8_t *ptr = buf;
   while (size && !p->dead) {
      long r = p->transport->write(p->transport_ctx, ptr, size);
      if (r <= 0) {
         npt_log("vtest write failed: r=%ld, remaining=%zu -- connection lost",
                 r, size);
         p->dead = true;
         break;
      }
      ptr += r;
      size -= r;
   }
}

void
npt_vtest_vcmd_create_renderer(struct npt_vtest_protocol *p, const char *name)
{
   const size_t sz = strlen(name) + 1;
   if (sz > UINT32_MAX) {
      npt_log("vtest: create_renderer size %zu exceeds uint32_t", sz);
      p->dead = true;
      return;
   }
   uint8_t stack_buf[256];
   uint32_t h[VTEST_HDR_SIZE];
   h[VTEST_CMD_LEN] = (uint32_t)sz;
   h[VTEST_CMD_ID] = VCMD_CREATE_RENDERER;
   if (sz <= sizeof(stack_buf) - sizeof(h)) {
      memcpy(stack_buf, h, sizeof(h));
      memcpy(stack_buf + sizeof(h), name, sz);
      npt_vtest_proto_write(p, stack_buf, sizeof(h) + sz);
   } else {
      npt_vtest_proto_write(p, h, sizeof(h));
      npt_vtest_proto_write(p, name, sz);
   }
}

bool
npt_vtest_vcmd_ping_protocol_version(struct npt_vtest_protocol *p)
{
   uint32_t pkt[VTEST_HDR_SIZE + VTEST_HDR_SIZE + VCMD_BUSY_WAIT_SIZE];
   pkt[VTEST_CMD_LEN] = VCMD_PING_PROTOCOL_VERSION_SIZE;
   pkt[VTEST_CMD_ID] = VCMD_PING_PROTOCOL_VERSION;
   pkt[VTEST_HDR_SIZE + VTEST_CMD_LEN] = VCMD_BUSY_WAIT_SIZE;
   pkt[VTEST_HDR_SIZE + VTEST_CMD_ID] = VCMD_RESOURCE_BUSY_WAIT;
   pkt[VTEST_HDR_SIZE * 2 + VCMD_BUSY_WAIT_HANDLE] = 0;
   pkt[VTEST_HDR_SIZE * 2 + VCMD_BUSY_WAIT_FLAGS] = 0;
   npt_vtest_proto_write(p, pkt, sizeof(pkt));

   uint32_t h[VTEST_HDR_SIZE];
   npt_vtest_proto_read(p, h, sizeof(h));
   if (h[VTEST_CMD_ID] == VCMD_PING_PROTOCOL_VERSION) {
      npt_vtest_proto_read(p, h, sizeof(h));
      uint32_t dummy;
      for (uint32_t i = 0; i < h[VTEST_CMD_LEN]; i++)
         npt_vtest_proto_read(p, &dummy, sizeof(dummy));
      return true;
   }
   uint32_t dummy;
   for (uint32_t i = 0; i < h[VTEST_CMD_LEN]; i++)
      npt_vtest_proto_read(p, &dummy, sizeof(dummy));
   return false;
}

uint32_t
npt_vtest_vcmd_protocol_version(struct npt_vtest_protocol *p)
{
   uint32_t pkt[VTEST_HDR_SIZE + VCMD_PROTOCOL_VERSION_SIZE];
   pkt[VTEST_CMD_LEN] = VCMD_PROTOCOL_VERSION_SIZE;
   pkt[VTEST_CMD_ID] = VCMD_PROTOCOL_VERSION;
   pkt[VTEST_HDR_SIZE + VCMD_PROTOCOL_VERSION_VERSION] = VTEST_PROTOCOL_VERSION;
   npt_vtest_proto_write(p, pkt, sizeof(pkt));

   uint32_t h[VTEST_HDR_SIZE], d[VCMD_PROTOCOL_VERSION_SIZE];
   npt_vtest_proto_read(p, h, sizeof(h));
   npt_vtest_proto_read(p, d, sizeof(d));
   return d[VCMD_PROTOCOL_VERSION_VERSION];
}

uint32_t
npt_vtest_vcmd_get_param(struct npt_vtest_protocol *p, uint32_t param)
{
   uint32_t pkt[VTEST_HDR_SIZE + VCMD_GET_PARAM_SIZE];
   pkt[VTEST_CMD_LEN] = VCMD_GET_PARAM_SIZE;
   pkt[VTEST_CMD_ID] = VCMD_GET_PARAM;
   pkt[VTEST_HDR_SIZE + VCMD_GET_PARAM_PARAM] = param;
   npt_vtest_proto_write(p, pkt, sizeof(pkt));

   uint32_t h[VTEST_HDR_SIZE];
   npt_vtest_proto_read(p, h, sizeof(h));
   uint32_t resp[2];
   npt_vtest_proto_read(p, resp, sizeof(resp));
   return resp[0] ? resp[1] : 0;
}

bool
npt_vtest_vcmd_get_capset(struct npt_vtest_protocol *p,
                          uint32_t id, uint32_t version,
                          void *capset, size_t capset_size)
{
   uint32_t pkt[VTEST_HDR_SIZE + VCMD_GET_CAPSET_SIZE];
   pkt[VTEST_CMD_LEN] = VCMD_GET_CAPSET_SIZE;
   pkt[VTEST_CMD_ID] = VCMD_GET_CAPSET;
   pkt[VTEST_HDR_SIZE + VCMD_GET_CAPSET_ID] = id;
   pkt[VTEST_HDR_SIZE + VCMD_GET_CAPSET_VERSION] = version;
   npt_vtest_proto_write(p, pkt, sizeof(pkt));

   uint32_t h[VTEST_HDR_SIZE];
   npt_vtest_proto_read(p, h, sizeof(h));

   uint32_t valid;
   npt_vtest_proto_read(p, &valid, sizeof(valid));
   if (p->dead || !h[VTEST_CMD_LEN])
      return false;
   size_t read_size = (h[VTEST_CMD_LEN] - 1) * 4;
   if (!valid) {
      while (read_size > 0) {
         uint32_t dummy;
         size_t n = read_size < sizeof(dummy) ? read_size : sizeof(dummy);
         npt_vtest_proto_read(p, &dummy, n);
         read_size -= n;
      }
      return false;
   }
   if (capset_size >= read_size) {
      npt_vtest_proto_read(p, capset, read_size);
      memset((uint8_t *)capset + read_size, 0, capset_size - read_size);
   } else {
      npt_vtest_proto_read(p, capset, capset_size);
      size_t skip = read_size - capset_size;
      while (skip > 0) {
         uint32_t dummy;
         size_t n = skip < sizeof(dummy) ? skip : sizeof(dummy);
         npt_vtest_proto_read(p, &dummy, n);
         skip -= n;
      }
   }
   return true;
}

void
npt_vtest_vcmd_context_init(struct npt_vtest_protocol *p, uint32_t capset_id)
{
   uint32_t pkt[VTEST_HDR_SIZE + VCMD_CONTEXT_INIT_SIZE];
   pkt[VTEST_CMD_LEN] = VCMD_CONTEXT_INIT_SIZE;
   pkt[VTEST_CMD_ID] = VCMD_CONTEXT_INIT;
   pkt[VTEST_HDR_SIZE + VCMD_CONTEXT_INIT_CAPSET_ID] = capset_id;
   npt_vtest_proto_write(p, pkt, sizeof(pkt));
}

uint32_t
npt_vtest_vcmd_resource_create_blob(struct npt_vtest_protocol *p,
                                    uint32_t blob_type, uint32_t blob_flags,
                                    uint64_t size, uint64_t blob_id,
                                    int *out_fd)
{
   uint32_t pkt[VTEST_HDR_SIZE + VCMD_RES_CREATE_BLOB_SIZE];
   pkt[VTEST_CMD_LEN] = VCMD_RES_CREATE_BLOB_SIZE;
   pkt[VTEST_CMD_ID] = VCMD_RESOURCE_CREATE_BLOB;
   pkt[VTEST_HDR_SIZE + VCMD_RES_CREATE_BLOB_TYPE] = blob_type;
   pkt[VTEST_HDR_SIZE + VCMD_RES_CREATE_BLOB_FLAGS] = blob_flags;
   pkt[VTEST_HDR_SIZE + VCMD_RES_CREATE_BLOB_SIZE_LO] = (uint32_t)size;
   pkt[VTEST_HDR_SIZE + VCMD_RES_CREATE_BLOB_SIZE_HI] = (uint32_t)(size >> 32);
   pkt[VTEST_HDR_SIZE + VCMD_RES_CREATE_BLOB_ID_LO] = (uint32_t)blob_id;
   pkt[VTEST_HDR_SIZE + VCMD_RES_CREATE_BLOB_ID_HI] = (uint32_t)(blob_id >> 32);
   npt_vtest_proto_write(p, pkt, sizeof(pkt));

   uint32_t h[VTEST_HDR_SIZE];
   npt_vtest_proto_read(p, h, sizeof(h));
   uint32_t res_id;
   npt_vtest_proto_read(p, &res_id, sizeof(res_id));
   if (p->dead) {
      *out_fd = -1;
      return 0;
   }

   *out_fd = p->transport->receive_fd(p->transport_ctx);

   return res_id;
}

void
npt_vtest_vcmd_resource_unref(struct npt_vtest_protocol *p, uint32_t res_id)
{
   uint32_t pkt[VTEST_HDR_SIZE + VCMD_RES_UNREF_SIZE];
   pkt[VTEST_CMD_LEN] = VCMD_RES_UNREF_SIZE;
   pkt[VTEST_CMD_ID] = VCMD_RESOURCE_UNREF;
   pkt[VTEST_HDR_SIZE + VCMD_RES_UNREF_RES_HANDLE] = res_id;
   npt_vtest_proto_write(p, pkt, sizeof(pkt));
}

void
npt_vtest_vcmd_submit_cmd(struct npt_vtest_protocol *p, const void *data, size_t sz)
{
   struct vcmd_submit_cmd2_pkt_hdr {
      uint32_t h[VTEST_HDR_SIZE];
      uint32_t batch_count;
      struct vcmd_submit_cmd2_batch b;
   };
   static_assert(sizeof(struct vcmd_submit_cmd2_pkt_hdr) ==
                 sizeof(uint32_t) * (VTEST_HDR_SIZE + 1) +
                 sizeof(struct vcmd_submit_cmd2_batch),
                 "vcmd_submit_cmd2_pkt_hdr must have no padding");

   const uint32_t hw = 1 + 8;
   if ((sz & 3u) != 0 || (sz / 4u) > (size_t)(UINT32_MAX - hw)) {
      npt_log("vtest: submit_cmd invalid size %zu (hw=%u)", sz, hw);
      p->dead = true;
      return;
   }
   const uint32_t cw = (uint32_t)(sz / 4u);
   struct vcmd_submit_cmd2_pkt_hdr hdr;
   memset(&hdr, 0, sizeof(hdr));
   hdr.h[VTEST_CMD_LEN] = hw + cw;
   hdr.h[VTEST_CMD_ID] = VCMD_SUBMIT_CMD2;
   hdr.batch_count = 1;
   hdr.b.flags = VCMD_SUBMIT_CMD2_FLAG_RING_IDX;
   hdr.b.cmd_offset = hw;
   hdr.b.cmd_size = cw;

   uint8_t stack_buf[512];
   if (sz <= sizeof(stack_buf) - sizeof(hdr)) {
      memcpy(stack_buf, &hdr, sizeof(hdr));
      if (sz)
         memcpy(stack_buf + sizeof(hdr), data, sz);
      npt_vtest_proto_write(p, stack_buf, sizeof(hdr) + sz);
      return;
   }

   npt_vtest_proto_write(p, &hdr, sizeof(hdr));
   if (sz)
      npt_vtest_proto_write(p, data, sz);
}
