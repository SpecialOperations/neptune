/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../npt_renderer_vtest_protocol.h"
#include "vtest/vtest_protocol.h"

struct mock_transport {
   uint32_t write_calls;
   uint8_t written[4096];
   size_t written_len;
   uint8_t read_buf[256];
   size_t read_pos;
   size_t read_len;
   int next_fd;
};

static long
mock_write(void *ctx, const void *buf, size_t size)
{
   struct mock_transport *m = ctx;
   m->write_calls++;
   assert(m->written_len + size <= sizeof(m->written));
   memcpy(m->written + m->written_len, buf, size);
   m->written_len += size;
   return (long)size;
}

static long
mock_read(void *ctx, void *buf, size_t size)
{
   struct mock_transport *m = ctx;
   if (m->read_pos + size > m->read_len)
      return 0;
   memcpy(buf, m->read_buf + m->read_pos, size);
   m->read_pos += size;
   return (long)size;
}

static int
mock_receive_fd(void *ctx)
{
   struct mock_transport *m = ctx;
   return m->next_fd;
}

static const struct npt_vtest_transport_ops g_mock_ops = {
   .read = mock_read,
   .write = mock_write,
   .receive_fd = mock_receive_fd,
};

static void
reset_mock(struct mock_transport *m, struct npt_vtest_protocol *p)
{
   memset(m, 0, sizeof(*m));
   m->next_fd = 42;
   memset(p, 0, sizeof(*p));
   p->transport = &g_mock_ops;
   p->transport_ctx = m;
}

static void
test_submit_cmd_coalesce(void)
{
   struct mock_transport m;
   struct npt_vtest_protocol p;

   /* Empty payload (sz = 0): 1 write of 44 bytes (hdr + bc + batch). */
   reset_mock(&m, &p);
   npt_vtest_vcmd_submit_cmd(&p, NULL, 0);
   assert(!p.dead);
   assert(m.write_calls == 1);
   assert(m.written_len == 44);
   uint32_t words[16];
   memcpy(words, m.written, 44);
   assert(words[VTEST_CMD_LEN] == 9);
   assert(words[VTEST_CMD_ID] == VCMD_SUBMIT_CMD2);
   assert(words[2] == 1); /* batch_count */
   assert(words[3] == VCMD_SUBMIT_CMD2_FLAG_RING_IDX);
   assert(words[4] == 9); /* cmd_offset */
   assert(words[5] == 0); /* cmd_size */

   /* 16-byte doorbell payload (60B total): MUST be 1 write! */
   reset_mock(&m, &p);
   uint32_t doorbell[4] = { 0x11223344u, 0x55667788u, 0x99aabbcdu, 0xdeadbeefu };
   npt_vtest_vcmd_submit_cmd(&p, doorbell, sizeof(doorbell));
   assert(!p.dead);
   assert(m.write_calls == 1);
   assert(m.written_len == 60);
   memcpy(words, m.written, 60);
   assert(words[VTEST_CMD_LEN] == 9 + 4);
   assert(words[VTEST_CMD_ID] == VCMD_SUBMIT_CMD2);
   assert(words[5] == 4);
   assert(memcmp(m.written + 44, doorbell, sizeof(doorbell)) == 0);

   /* Exact stack-buffer boundary: 512 - 44 = 468 bytes -> 1 write. */
   reset_mock(&m, &p);
   uint8_t boundary[468];
   for (size_t i = 0; i < sizeof(boundary); i++)
      boundary[i] = (uint8_t)(i & 0xffu);
   npt_vtest_vcmd_submit_cmd(&p, boundary, sizeof(boundary));
   assert(m.write_calls == 1);
   assert(m.written_len == 512);
   assert(memcmp(m.written + 44, boundary, sizeof(boundary)) == 0);

   /* Over stack-buffer boundary (472 bytes): 2 writes (header + payload). */
   reset_mock(&m, &p);
   uint8_t large[472];
   for (size_t i = 0; i < sizeof(large); i++)
      large[i] = (uint8_t)((i * 3u) & 0xffu);
   npt_vtest_vcmd_submit_cmd(&p, large, sizeof(large));
   assert(m.write_calls == 2);
   assert(m.written_len == 44 + sizeof(large));
   assert(memcmp(m.written + 44, large, sizeof(large)) == 0);
}

static void
test_other_vcmds_coalesced(void)
{
   struct mock_transport m;
   struct npt_vtest_protocol p;

   /* resource_unref -> 1 write of 12 bytes */
   reset_mock(&m, &p);
   npt_vtest_vcmd_resource_unref(&p, 0x12345678u);
   assert(m.write_calls == 1);
   assert(m.written_len == 12);
   uint32_t unref_words[3];
   memcpy(unref_words, m.written, 12);
   assert(unref_words[VTEST_CMD_LEN] == VCMD_RES_UNREF_SIZE);
   assert(unref_words[VTEST_CMD_ID] == VCMD_RESOURCE_UNREF);
   assert(unref_words[2 + VCMD_RES_UNREF_RES_HANDLE] == 0x12345678u);

   /* resource_create_blob -> 1 write of 32 bytes */
   reset_mock(&m, &p);
   uint32_t reply[3] = { 1, VCMD_RESOURCE_CREATE_BLOB, 99 };
   memcpy(m.read_buf, reply, sizeof(reply));
   m.read_len = sizeof(reply);
   int out_fd = -1;
   uint32_t rid = npt_vtest_vcmd_resource_create_blob(
      &p, VCMD_BLOB_TYPE_HOST3D_GUEST, VCMD_BLOB_FLAG_MAPPABLE,
      0x100000002ull, 0xabcdef0123456789ull, &out_fd);
   assert(rid == 99);
   assert(out_fd == 42);
   assert(m.write_calls == 1);
   assert(m.written_len == 32);
   uint32_t blob_words[8];
   memcpy(blob_words, m.written, 32);
   assert(blob_words[VTEST_CMD_LEN] == VCMD_RES_CREATE_BLOB_SIZE);
   assert(blob_words[VTEST_CMD_ID] == VCMD_RESOURCE_CREATE_BLOB);
   assert(blob_words[2 + VCMD_RES_CREATE_BLOB_SIZE_LO] == 2u);
   assert(blob_words[2 + VCMD_RES_CREATE_BLOB_SIZE_HI] == 1u);
}

static void
test_submit_cmd_bounds_checks(void)
{
   struct mock_transport m;
   struct npt_vtest_protocol p;

   /* Unaligned byte sizes must mark dead and emit zero transport writes. */
   reset_mock(&m, &p);
   uint8_t buf[8] = { 0 };
   npt_vtest_vcmd_submit_cmd(&p, buf, 3);
   assert(p.dead);
   assert(m.write_calls == 0);

   reset_mock(&m, &p);
   npt_vtest_vcmd_submit_cmd(&p, buf, 5);
   assert(p.dead);
   assert(m.write_calls == 0);

   /* 32-bit dword count overflow (hw + sz/4 > UINT32_MAX) must mark dead. */
   reset_mock(&m, &p);
   const size_t overflow_sz = ((size_t)UINT32_MAX - 4u) * 4u;
   npt_vtest_vcmd_submit_cmd(&p, buf, overflow_sz);
   assert(p.dead);
   assert(m.write_calls == 0);
}

int
main(void)
{
   test_submit_cmd_coalesce();
   test_other_vcmds_coalesced();
   test_submit_cmd_bounds_checks();
   printf("test_npt_vtest_coalesce: PASS\n");
   return 0;
}
