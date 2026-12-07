/*
 * SPDX-License-Identifier: MIT
 *
 * RESOURCE_UPDATE decoding on the host.  An update over the cap the guest
 * keeps to (NPT_MAX_RESOURCE_UPDATE_BYTES) is skipped and the stream goes
 * on with the next command; a payload that runs past the stream is still
 * fatal, since nothing marks where the next command would start.  Neither
 * path reaches the D3D backend, so the transport dispatcher runs on a
 * plain buffer stream with no context.
 */

#include "config.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "neptune/npt_cs.h"
#include "neptune/npt_dispatch.h"
#include "neptune/npt_transport_defs.h"

static int tests_run = 0;
static int tests_failed = 0;

#define RUN_TEST(fn)                                     \
   do {                                                  \
      tests_run++;                                       \
      printf("  %-50s ", #fn);                           \
      fflush(stdout);                                    \
      if (fn()) {                                        \
         printf("PASS\n");                               \
      } else {                                           \
         printf("FAIL\n");                               \
         tests_failed++;                                 \
      }                                                  \
   } while (0)

#define EXPECT(cond)                                     \
   do {                                                  \
      if (!(cond)) {                                     \
         fprintf(stderr, "    EXPECT failed: %s:%d: %s\n", \
                 __FILE__, __LINE__, #cond);             \
         return 0;                                       \
      }                                                  \
   } while (0)

/* What follows the update in the stream, so a test can see where the
 * decoder stopped. */
#define NEXT_COMMAND_MARK 0x4e455854u

struct update_stream {
   uint8_t *bytes;
   size_t size;
   /* Offset just past the update: the payload padded to 8 ends here. */
   size_t next;
};

/* A RESOURCE_UPDATE declaring byte_size, followed by payload_room bytes
 * of (zero) payload and then, when it fits, the next-command mark.  The
 * buffer is calloc'ed, so the payload pages of a huge update are never
 * touched. */
static bool
update_stream_make(struct update_stream *s, uint32_t byte_size,
                   size_t payload_room, bool with_next)
{
   const size_t body = sizeof(struct npt_cmd_resource_update);
   s->next = body + payload_room;
   s->size = s->next + (with_next ? sizeof(uint32_t) : 0);
   s->bytes = calloc(1, s->size);
   if (!s->bytes)
      return false;

   struct npt_cmd_resource_update cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE,
                             NPT_TRANSPORT_RESOURCE_UPDATE);
   cmd.header.cmd_size = (uint32_t)s->next;
   cmd.header.object_id = 0x1234;
   cmd.byte_size = byte_size;
   memcpy(s->bytes, &cmd, sizeof(cmd));
   if (with_next) {
      const uint32_t mark = NEXT_COMMAND_MARK;
      memcpy(s->bytes + s->next, &mark, sizeof(mark));
   }
   return true;
}

/* Reads the header the way npt_context_dispatch_one_command does, then
 * hands the rest to the transport dispatcher.  *fatal reports whether
 * the decoder was marked fatal. */
static bool
dispatch_update(const struct update_stream *s, struct npt_cs_decoder *dec,
                bool *fatal)
{
   *fatal = false;
   if (npt_cs_decoder_init(dec, fatal) != thrd_success)
      return false;
   npt_cs_decoder_set_buffer_stream(dec, s->bytes, s->size);

   struct npt_command_header header;
   npt_cs_decoder_read(dec, sizeof(header), &header, sizeof(header));
   if (*fatal)
      return false;
   return npt_transport_dispatch(NULL, NULL, dec, NULL, &header);
}

/* The cap covers the largest single update seen from a game (256 MiB),
 * and header + padded payload still fit the 32-bit wire sizes. */
static int
test_cap_fits_wire_sizes(void)
{
   EXPECT(NPT_MAX_RESOURCE_UPDATE_BYTES >= (256u << 20));
   EXPECT((uint64_t)NPT_MAX_RESOURCE_UPDATE_BYTES + 7u +
             sizeof(struct npt_cmd_resource_update) <= UINT32_MAX);
   return 1;
}

static int
test_oversized_update_is_skipped(void)
{
   const uint32_t byte_size = NPT_MAX_RESOURCE_UPDATE_BYTES + 1u;
   const size_t padded = ((size_t)byte_size + 7u) & ~(size_t)7u;
   struct update_stream s;
   EXPECT(update_stream_make(&s, byte_size, padded, true));

   struct npt_cs_decoder dec;
   bool fatal = false;
   const bool matched = dispatch_update(&s, &dec, &fatal);

   uint32_t mark = 0;
   const bool at_next = dec.cur == s.bytes + s.next;
   if (at_next)
      memcpy(&mark, dec.cur, sizeof(mark));
   npt_cs_decoder_fini(&dec);
   free(s.bytes);

   EXPECT(matched);
   EXPECT(!fatal);
   EXPECT(at_next);
   EXPECT(mark == NEXT_COMMAND_MARK);
   return 1;
}

static int
test_payload_overrun_is_fatal(void)
{
   struct update_stream s;
   EXPECT(update_stream_make(&s, 64, 32, false));

   struct npt_cs_decoder dec;
   bool fatal = false;
   (void)dispatch_update(&s, &dec, &fatal);
   npt_cs_decoder_fini(&dec);
   free(s.bytes);

   EXPECT(fatal);
   return 1;
}

/* 0xffffffff padded in 32 bits wraps to 0, which would "fit" and leave
 * the decoder inside the payload.  Padded in 64 bits it overruns. */
static int
test_wrapping_byte_size_is_fatal(void)
{
   struct update_stream s;
   EXPECT(update_stream_make(&s, UINT32_MAX, 64, true));

   struct npt_cs_decoder dec;
   bool fatal = false;
   (void)dispatch_update(&s, &dec, &fatal);
   npt_cs_decoder_fini(&dec);
   free(s.bytes);

   EXPECT(fatal);
   return 1;
}

int
main(void)
{
   printf("Neptune RESOURCE_UPDATE decoding tests:\n");

   RUN_TEST(test_cap_fits_wire_sizes);
   RUN_TEST(test_oversized_update_is_skipped);
   RUN_TEST(test_payload_overrun_is_fatal);
   RUN_TEST(test_wrapping_byte_size_is_fatal);

   printf("\n%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
