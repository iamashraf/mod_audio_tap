/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* Binary header decoder. Run with `make fuzz`. */
#include "tap_proto.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len)
{
	uint8_t again[TAP_HDR_LEN];
	tap_hdr_t h;

	if (tap_hdr_decode(data, len, &h) == 0) {
		/* whatever is accepted must encode back to the same bytes */
		tap_hdr_encode(again, &h);
		assert(len >= TAP_HDR_LEN && !memcmp(again, data, TAP_HDR_LEN));
	}
	return 0;
}
