/* SPDX-License-Identifier: MPL-2.0 */
#include "tap_proto.h"

_Static_assert(TAP_HDR_LEN == 1 + 1 + 2 + 4 + 8, "version, flags, reserved, seq, ts_ms");

static void put_be(uint8_t *p, uint64_t v, int n)
{
	while (n--) {
		p[n] = (uint8_t) v;
		v >>= 8;
	}
}

static uint64_t get_be(const uint8_t *p, int n)
{
	uint64_t v = 0;
	int i;

	for (i = 0; i < n; i++) {
		v = (v << 8) | p[i];
	}
	return v;
}

void tap_hdr_encode(uint8_t out[TAP_HDR_LEN], const tap_hdr_t *h)
{
	out[0] = h->version;
	out[1] = h->flags;
	out[2] = out[3] = 0;
	put_be(out + 4, h->seq, 4);
	put_be(out + 8, h->ts_ms, 8);
}

int tap_hdr_decode(const uint8_t *in, size_t len, tap_hdr_t *h)
{
	if (len < TAP_HDR_LEN || in[0] != TAP_PROTO_VERSION || (in[1] & ~TAP_FLAG_GAP) || in[2] || in[3]) {
		return -1;
	}
	h->version = in[0];
	h->flags = in[1];
	h->seq = (uint32_t) get_be(in + 4, 4);
	h->ts_ms = get_be(in + 8, 8);
	return 0;
}
