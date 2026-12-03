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
 * buffer_test.c -- tests for tap_buffer.c
 *
 */

#include "tap_buffer.h"
#include "tap_proto.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME 5 /* odd, so slot padding is exercised */

static tap_buffer_t *make(void **mem, size_t capacity)
{
	size_t n = tap_buffer_mem_size(FRAME, capacity);
	tap_buffer_t *b;

	assert(n > 0);
	/* Exactly n bytes, so ASan catches any write past the reported size. */
	*mem = malloc(n);
	assert(*mem);
	b = tap_buffer_init(*mem, n, FRAME, capacity);
	assert(b);
	return b;
}

static int push(tap_buffer_t *b, char c, uint64_t ts)
{
	char f[FRAME];

	memset(f, c, FRAME);
	return tap_buffer_push(b, f, FRAME, ts);
}

static void expect(tap_buffer_t *b, char c, uint32_t seq, uint64_t ts, uint8_t flags)
{
	char out[FRAME], want[FRAME];
	uint32_t s;
	uint64_t t;
	uint8_t fl;

	memset(want, c, FRAME);
	assert(tap_buffer_pop(b, out, &s, &t, &fl) == 1);
	assert(!memcmp(out, want, FRAME) && s == seq && t == ts && fl == flags);
}

static void test_sizes(void)
{
	_Alignas(max_align_t) unsigned char mem[512];
	size_t n = tap_buffer_mem_size(FRAME, 3);

	assert(tap_buffer_mem_size(0, 3) == 0);
	assert(tap_buffer_mem_size(FRAME, 0) == 0);
	assert(tap_buffer_mem_size(SIZE_MAX, 1) == 0);
	assert(tap_buffer_mem_size(SIZE_MAX - 20, 1) == 0); /* overflows only after padding */
	assert(tap_buffer_mem_size(FRAME, SIZE_MAX) == 0);
	assert(tap_buffer_mem_size(SIZE_MAX / 2, 3) == 0);

	assert(n > 3 * FRAME && n < sizeof(mem));
	assert(tap_buffer_init(mem, n, FRAME, 3) != NULL);
	assert(tap_buffer_init(mem, n - 1, FRAME, 3) == NULL);
	assert(tap_buffer_init(NULL, n, FRAME, 3) == NULL);
	assert(tap_buffer_init(mem + 1, n, FRAME, 3) == NULL); /* misaligned */
	assert(tap_buffer_init(mem, sizeof(mem), 0, 3) == NULL);
	assert(tap_buffer_init(mem, sizeof(mem), FRAME, 0) == NULL);
}

static void test_fifo_wrap_drop(void)
{
	void *mem;
	tap_buffer_t *b = make(&mem, 3);
	char out[FRAME];
	uint32_t s;
	uint64_t t;
	uint8_t fl;
	int i;

	assert(tap_buffer_count(b) == 0 && tap_buffer_dropped(b) == 0);
	assert(tap_buffer_pop(b, out, &s, &t, &fl) == 0);

	assert(push(b, 'a', 0) == 0);
	assert(tap_buffer_push(b, out, FRAME - 1, 1) == -1);
	assert(tap_buffer_push(b, out, FRAME + 1, 1) == -1);
	assert(push(b, 'b', 20) == 0); /* a rejected push uses no seq */
	assert(tap_buffer_count(b) == 2);
	expect(b, 'a', 0, 0, 0);
	expect(b, 'b', 1, 20, 0);

	/* Fill past capacity several times round the ring: only the newest three stay. */
	for (i = 0; i < 10; i++) { assert(push(b, (char)('A' + i), 100 + (uint64_t)i) == (i >= 3)); }
	assert(tap_buffer_count(b) == 3 && tap_buffer_dropped(b) == 7);
	expect(b, 'H', 9, 107, TAP_FLAG_GAP);
	expect(b, 'I', 10, 108, 0);
	expect(b, 'J', 11, 109, 0);
	assert(tap_buffer_pop(b, out, &s, &t, &fl) == 0);
	free(mem);
}

static void test_mark_gap(void)
{
	void *mem;
	tap_buffer_t *b = make(&mem, 1);
	char out[FRAME];
	uint32_t s;
	uint64_t t;
	uint8_t fl;

	tap_buffer_mark_gap(b);
	assert(tap_buffer_pop(b, out, &s, &t, &fl) == 0); /* an empty pop keeps the mark */
	assert(push(b, 'a', 0) == 0);
	expect(b, 'a', 0, 0, TAP_FLAG_GAP);
	assert(push(b, 'b', 20) == 0);
	assert(push(b, 'c', 40) == 1);
	assert(tap_buffer_count(b) == 1 && tap_buffer_dropped(b) == 1);
	expect(b, 'c', 2, 40, TAP_FLAG_GAP);
	free(mem);
}

static void test_mark_resume(void)
{
	void *mem;
	tap_buffer_t *b = make(&mem, 2);
	char out[FRAME];
	uint32_t s;
	uint64_t t;
	uint8_t fl;

	/* a frame queued before the pause goes out unflagged, the first one after it is flagged */
	assert(push(b, 'a', 0) == 0);
	tap_buffer_mark_resume(b);
	assert(push(b, 'b', 900) == 0);
	expect(b, 'a', 0, 0, 0);
	expect(b, 'b', 1, 900, TAP_FLAG_GAP);
	assert(push(b, 'c', 920) == 0);
	expect(b, 'c', 2, 920, 0);

	/* the mark waits for a push, an empty pop does not use it up */
	tap_buffer_mark_resume(b);
	assert(tap_buffer_pop(b, out, &s, &t, &fl) == 0);
	assert(push(b, 'd', 1000) == 0);
	expect(b, 'd', 3, 1000, TAP_FLAG_GAP);

	/* the flagged frame is dropped: the next one out still says audio is missing */
	tap_buffer_mark_resume(b);
	assert(push(b, 'e', 2000) == 0);
	assert(push(b, 'f', 2020) == 0);
	assert(push(b, 'g', 2040) == 1);
	expect(b, 'f', 5, 2020, TAP_FLAG_GAP);
	expect(b, 'g', 6, 2040, 0);

	/* both marks at once: one on the next popped, one on the next pushed */
	assert(push(b, 'h', 3000) == 0);
	tap_buffer_mark_gap(b);
	tap_buffer_mark_resume(b);
	assert(push(b, 'i', 3020) == 0);
	expect(b, 'h', 7, 3000, TAP_FLAG_GAP);
	expect(b, 'i', 8, 3020, TAP_FLAG_GAP);
	free(mem);
}

int main(void)
{
	test_mark_resume();
	test_sizes();
	test_fifo_wrap_drop();
	test_mark_gap();
	puts("buffer tests passed");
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
