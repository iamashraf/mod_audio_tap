/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "tap_proto.h"

static void test_header(void)
{
	/* The byte example in docs/PROTOCOL.md. */
	static const uint8_t doc[TAP_HDR_LEN] = { 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0x14 };
	uint8_t b[TAP_HDR_LEN];
	tap_hdr_t h = { TAP_PROTO_VERSION, 0, 1, 20 }, out;

	tap_hdr_encode(b, &h);
	assert(!memcmp(b, doc, sizeof(doc)));

	h.flags = TAP_FLAG_GAP;
	h.seq = 0x01020304u;
	h.ts_ms = 0x05060708090a0b0cull;
	tap_hdr_encode(b, &h);
	assert(b[1] == 1 && b[4] == 1 && b[7] == 4 && b[8] == 5 && b[15] == 0x0c);
	memset(&out, 0, sizeof(out));
	assert(tap_hdr_decode(b, sizeof(b), &out) == 0);
	assert(out.version == 1 && out.flags == TAP_FLAG_GAP && out.seq == h.seq && out.ts_ms == h.ts_ms);

	h.seq = UINT32_MAX;
	h.ts_ms = UINT64_MAX;
	tap_hdr_encode(b, &h);
	assert(tap_hdr_decode(b, sizeof(b), &out) == 0 && out.seq == UINT32_MAX && out.ts_ms == UINT64_MAX);

	assert(tap_hdr_decode(b, TAP_HDR_LEN - 1, &out) == -1);
	assert(tap_hdr_decode(b, 0, &out) == -1);
	b[0] = 2;
	assert(tap_hdr_decode(b, sizeof(b), &out) == -1);
	b[0] = 1;
	b[1] = 0x02; /* unknown flag */
	assert(tap_hdr_decode(b, sizeof(b), &out) == -1);
	b[1] = 0;
	b[2] = 1; /* reserved */
	assert(tap_hdr_decode(b, sizeof(b), &out) == -1);
	b[2] = 0;
	b[3] = 1;
	assert(tap_hdr_decode(b, sizeof(b), &out) == -1);
}

int main(void)
{
	test_header();
	puts("proto tests passed");
	return 0;
}
