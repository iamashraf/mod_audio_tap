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
 * tap_capture.c -- 20 ms framing and the tap clock
 *
 */

#include "tap_capture.h"

#include <string.h>

#define FRAMES_PER_SECOND 50 /* 20 ms frames */

size_t tap_capture_frame_bytes(int rate, int channels)
{
	if (rate <= 0 || rate % FRAMES_PER_SECOND || channels < 1 || channels > 2) { return 0; }
	return (size_t)(rate / FRAMES_PER_SECOND) * (size_t)channels * sizeof(int16_t);
}

int tap_capture_init(tap_capture_t *c, int rate, int channels, int16_t *mem, size_t mem_bytes)
{
	size_t need = tap_capture_frame_bytes(rate, channels);

	memset(c, 0, sizeof(*c));
	if (!need || !mem || mem_bytes < need) { return -1; }
	c->rate = rate;
	c->channels = channels;
	c->frame_samples = (size_t)(rate / FRAMES_PER_SECOND);
	c->frame = mem;
	return 0;
}

static uint64_t to_ms(const tap_capture_t *c, uint64_t samples) { return samples * 1000 / (uint64_t)c->rate; }

void tap_capture_feed(tap_capture_t *c, const int16_t *pcm, size_t n, tap_emit_fn emit, void *ctx)
{
	const size_t ch = (size_t)c->channels;

	if (c->paused) {
		c->pos += n;
		return;
	}
	while (n > 0) {
		size_t take = c->frame_samples - c->fill;

		if (take > n) { take = n; }
		if (c->fill == 0) { c->frame_start = c->pos; }
		memcpy(c->frame + c->fill * ch, pcm, take * ch * sizeof(int16_t));
		c->fill += take;
		c->pos += take;
		pcm += take * ch;
		n -= take;
		if (c->fill == c->frame_samples) {
			c->fill = 0;
			emit(ctx, c->frame, c->frame_samples * ch * sizeof(int16_t), to_ms(c, c->frame_start));
		}
	}
}

uint32_t tap_capture_gen(const tap_capture_t *c) { return c->gen; }

int tap_capture_feed_at(tap_capture_t *c, uint32_t gen, const int16_t *pcm, size_t n, tap_emit_fn emit, void *ctx)
{
	if (gen != c->gen) { return -1; }
	tap_capture_feed(c, pcm, n, emit, ctx);
	return 0;
}

uint64_t tap_capture_ms(const tap_capture_t *c) { return to_ms(c, c->pos); }

void tap_capture_pause(tap_capture_t *c)
{
	c->paused = 1;
	c->fill = 0;
	c->gen++;
}

void tap_capture_resume(tap_capture_t *c)
{
	c->paused = 0;
	c->gen++;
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
