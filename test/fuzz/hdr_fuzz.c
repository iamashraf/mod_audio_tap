/*
 * mod_audio_tap -- streams call audio from FreeSWITCH over WebSocket
 * Copyright (C) 2026, mod_audio_tap contributors
 *
 * Version: MPL 2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 * SPDX-License-Identifier: MPL-2.0
 *
 * Contributor(s):
 *
 * hdr_fuzz.c -- libFuzzer target for the header decoder
 *
 */

/* Binary header decoder. Run with `make fuzz`. */
#include "tap_proto.h"
#include <assert.h>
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

/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4 noet:
 */
