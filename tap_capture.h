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
 * tap_capture.h -- 20 ms framing and the tap clock
 *
 */

/* Cuts captured PCM of any packet size into 20 ms wire frames and keeps the tap clock.
 *
 * The clock counts every sample captured since the tap started, paused audio included, so ts_ms never
 * restarts and advances by 20 per frame. Paused audio moves the clock and is otherwise thrown away.
 *
 * Threads: not thread safe. The module calls every function under the tap mutex: the media thread
 * feeds, API threads pause, resume and read the clock. Each call copies at most what it is given.
 * Memory: the frame memory belongs to the caller. Nothing allocates. */
#ifndef TAP_CAPTURE_H
#define TAP_CAPTURE_H
#include <stddef.h>
#include <stdint.h>

typedef void (*tap_emit_fn)(void *ctx, const int16_t *frame, size_t bytes, uint64_t ts_ms);

typedef struct {
	int rate, channels;
	size_t frame_samples; /* per channel */
	uint64_t pos;		  /* samples per channel since the tap started */
	uint64_t frame_start; /* pos of the first sample in frame */
	size_t fill;		  /* samples per channel in frame */
	int paused;
	uint32_t gen; /* moves on at every pause and resume */
	int16_t *frame;
} tap_capture_t;

/* Bytes of frame memory needed, or 0 for a rate that is not a whole number of samples per 20 ms. */
size_t tap_capture_frame_bytes(int rate, int channels);
/* 0, or -1 if mem is too small or the format is unusable. */
int tap_capture_init(tap_capture_t *c, int rate, int channels, int16_t *mem, size_t mem_bytes);
/* n samples per channel of interleaved PCM in. emit runs once per completed frame, with the time of
 * its first sample. Nothing is emitted while paused. */
void tap_capture_feed(tap_capture_t *c, const int16_t *pcm, size_t n, tap_emit_fn emit, void *ctx);
/* The pause generation now. Sample it before reading audio outside the lock. */
uint32_t tap_capture_gen(const tap_capture_t *c);
/* tap_capture_feed for audio read while the generation was gen. -1, and nothing fed or counted, if a
 * pause or resume came in between: that audio may hold paused speech. */
int tap_capture_feed_at(tap_capture_t *c, uint32_t gen, const int16_t *pcm, size_t n, tap_emit_fn emit, void *ctx);
/* The clock, in ms since the tap started. */
uint64_t tap_capture_ms(const tap_capture_t *c);
/* Pause drops the frame being built: it would hold audio from both sides of the pause. */
void tap_capture_pause(tap_capture_t *c);
void tap_capture_resume(tap_capture_t *c);
#endif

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
