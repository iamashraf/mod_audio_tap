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
 * capture_test.c -- tests for tap_capture.c
 *
 */

#include "tap_capture.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FRAMES 64

typedef struct {
	size_t count;
	uint64_t ts[MAX_FRAMES];
	int16_t first[MAX_FRAMES], last[MAX_FRAMES];
	size_t bytes;
} sink_t;

static void emit(void *ctx, const int16_t *frame, size_t bytes, uint64_t ts_ms)
{
	sink_t *s = ctx;

	assert(s->count < MAX_FRAMES);
	s->ts[s->count] = ts_ms;
	s->first[s->count] = frame[0];
	s->last[s->count] = frame[bytes / 2 - 1];
	s->bytes = bytes;
	s->count++;
}

/* n samples per channel whose value is their position, so a frame's first sample tells where it began. */
static void feed(tap_capture_t *c, sink_t *s, size_t n, int16_t *next)
{
	int16_t *pcm = malloc(n * (size_t)c->channels * sizeof(*pcm) + 1);
	size_t i;
	int ch;

	assert(pcm);
	for (i = 0; i < n; i++) {
		for (ch = 0; ch < c->channels; ch++) { pcm[i * (size_t)c->channels + (size_t)ch] = (int16_t)(*next + ch); }
		(*next)++;
	}
	tap_capture_feed(c, pcm, n, emit, s);
	free(pcm);
}

static void test_sizes(void)
{
	assert(tap_capture_frame_bytes(16000, 2) == 1280);
	assert(tap_capture_frame_bytes(8000, 1) == 320);
	assert(tap_capture_frame_bytes(48000, 2) == 3840);
	assert(tap_capture_frame_bytes(44100, 1) == 1764);
	assert(tap_capture_frame_bytes(16001, 1) == 0); /* 320.02 samples per frame */
	assert(tap_capture_frame_bytes(0, 1) == 0 && tap_capture_frame_bytes(16000, 3) == 0);
}

static void test_reframe(void)
{
	int16_t mem[640], next = 0;
	tap_capture_t c;
	sink_t s = {0};

	assert(tap_capture_init(&c, 16000, 2, mem, sizeof(mem) - 1) == -1);
	assert(tap_capture_init(&c, 16000, 2, mem, sizeof(mem)) == 0);
	/* 30 ms packets: 480 samples each; three of them make four frames and a half */
	feed(&c, &s, 480, &next);
	assert(s.count == 1 && s.ts[0] == 0 && s.first[0] == 0 && s.bytes == 1280);
	assert(s.last[0] == 319 + 1); /* right channel of sample 319 */
	feed(&c, &s, 480, &next);
	feed(&c, &s, 480, &next);
	assert(s.count == 4 && s.ts[1] == 20 && s.ts[2] == 40 && s.ts[3] == 60 && s.first[3] == 960);
	assert(tap_capture_ms(&c) == 90);
	/* 10 ms packets */
	feed(&c, &s, 160, &next);
	assert(s.count == 5 && s.ts[4] == 80 && s.first[4] == 1280);
}

static void test_pause(void)
{
	int16_t mem[320], next = 0;
	tap_capture_t c;
	sink_t s = {0};

	assert(tap_capture_init(&c, 16000, 1, mem, sizeof(mem)) == 0);
	feed(&c, &s, 480, &next); /* one frame at 0, half of the next built */
	assert(s.count == 1);
	tap_capture_pause(&c);
	assert(tap_capture_ms(&c) == 30);
	feed(&c, &s, 1600, &next); /* 100 ms while paused: clock runs, nothing out */
	assert(s.count == 1 && tap_capture_ms(&c) == 130);
	tap_capture_resume(&c);
	feed(&c, &s, 320, &next);
	/* the half frame from before the pause is gone; the first frame starts at the resume */
	assert(s.count == 2 && s.ts[1] == 130 && s.first[1] == 2080);
	assert(s.ts[1] - s.ts[0] >= 20);
	/* pause and resume with nothing in between changes nothing but the partial frame */
	feed(&c, &s, 100, &next);
	tap_capture_pause(&c);
	tap_capture_resume(&c);
	feed(&c, &s, 320, &next);
	assert(s.count == 3 && s.ts[2] == 156 && s.ts[2] - s.ts[1] >= 20);
}

static void test_odd_rate(void)
{
	int16_t mem[441], next = 0;
	tap_capture_t c;
	sink_t s = {0};
	int i;

	/* 22050 Hz: 441 samples per 20 ms; ts must stay exact across many frames */
	assert(tap_capture_init(&c, 22050, 1, mem, sizeof(mem)) == 0);
	for (i = 0; i < 50; i++) { feed(&c, &s, 441, &next); }
	assert(s.count == 50 && s.ts[49] == 980);
}

/* A frame read from the bug before a pause and resume, fed after them, belongs to the pause. */
static void test_stale_generation(void)
{
	int16_t mem[320], next = 0;
	tap_capture_t c;
	sink_t s = {0};
	int16_t pcm[320] = {0};
	uint32_t gen;

	assert(tap_capture_init(&c, 16000, 1, mem, sizeof(mem)) == 0);
	gen = tap_capture_gen(&c);
	assert(tap_capture_feed_at(&c, gen, pcm, 320, emit, &s) == 0 && s.count == 1);
	gen = tap_capture_gen(&c);
	tap_capture_pause(&c);
	tap_capture_resume(&c);
	assert(tap_capture_gen(&c) != gen);
	/* read before the pause, fed after the resume: refused, clock untouched */
	assert(tap_capture_feed_at(&c, gen, pcm, 320, emit, &s) == -1 && s.count == 1 && tap_capture_ms(&c) == 20);
	feed(&c, &s, 320, &next);
	assert(s.count == 2 && s.ts[1] == 20);
}

int main(void)
{
	test_stale_generation();
	test_sizes();
	test_reframe();
	test_pause();
	test_odd_rate();
	puts("capture_test: ok");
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
