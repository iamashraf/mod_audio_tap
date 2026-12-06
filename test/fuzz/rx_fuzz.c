/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* Fragment reassembly of server messages, checked against a model. Run with `make fuzz`. */
#include "tap_core.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

/* Input: the limit, then fragments, each a control byte (top bit final, rest length) and its bytes. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len)
{
	uint8_t whole[255]; /* the model: the message so far, as far as it fits */
	size_t max, total = 0, i = 1;
	tap_rx_t rx;

	if (!len) { return 0; }
	max = data[0];
	tap_rx_init(&rx, max);
	while (i < len) {
		int final = data[i] >> 7, got;
		size_t n = data[i] & 0x7f;

		i++;
		if (n > len - i) { n = len - i; }
		got = tap_rx_add(&rx, data + i, n, final);
		if (total + n <= max) { memcpy(whole + total, data + i, n); }
		total += n;
		i += n;
		if (!final) {
			assert(got == TAP_RX_MORE);
			assert(total > max || rx.len == total);
			continue;
		}
		if (total > max) {
			assert(got == TAP_RX_TOO_BIG && rx.len == 0);
		} else {
			assert(got == TAP_RX_DONE && rx.len == total);
			assert(!memcmp(rx.buf, whole, total) && rx.buf[total] == '\0');
		}
		total = 0;
	}
	tap_rx_free(&rx);
	return 0;
}
