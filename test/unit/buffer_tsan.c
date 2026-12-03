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
 * buffer_tsan.c -- tap_buffer.c shared between two threads
 *
 */

/* One producer and one consumer share a small ring under a mutex, as the media and service threads do.
 * Built with ThreadSanitizer. Checks that the gap flag is set exactly where audio is missing. */
#include "tap_buffer.h"
#include "tap_proto.h"
#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define FRAMES 200000
#define FRAME_BYTES 64

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; /* guards ring and done */
static tap_buffer_t *ring;
static int done;

static void *producer(void *arg)
{
	unsigned char pcm[FRAME_BYTES];
	uint32_t i;

	(void)arg;
	for (i = 0; i < FRAMES; i++) {
		memset(pcm, (int)(i & 0xff), sizeof(pcm));
		pthread_mutex_lock(&lock);
		tap_buffer_push(ring, pcm, sizeof(pcm), i);
		pthread_mutex_unlock(&lock);
	}
	pthread_mutex_lock(&lock);
	done = 1;
	pthread_mutex_unlock(&lock);
	return NULL;
}

int main(void)
{
	_Alignas(max_align_t) static unsigned char mem[8 * (FRAME_BYTES + 32)]; /* static ok: test arena */
	uint64_t popped = 0, next = 0, dropped;
	unsigned char pcm[FRAME_BYTES];
	pthread_t t;
	int finished = 0, got;

	ring = tap_buffer_init(mem, sizeof(mem), FRAME_BYTES, 4);
	assert(ring);
	assert(pthread_create(&t, NULL, producer, NULL) == 0);
	do {
		uint32_t seq = 0;
		uint64_t ts = 0;
		uint8_t flags = 0;

		pthread_mutex_lock(&lock);
		got = tap_buffer_pop(ring, pcm, &seq, &ts, &flags);
		finished = done;
		pthread_mutex_unlock(&lock);
		if (got) {
			assert(seq >= next && ts == seq);
			assert(pcm[0] == (seq & 0xff) && pcm[FRAME_BYTES - 1] == (seq & 0xff));
			assert((flags == TAP_FLAG_GAP) == (seq != next));
			next = (uint64_t)seq + 1;
			popped++;
		}
	} while (got || !finished);
	assert(pthread_join(t, NULL) == 0);
	dropped = tap_buffer_dropped(ring);
	assert(popped + dropped == FRAMES && next == FRAMES);
	printf("buffer thread test passed (%llu popped, %llu dropped)\n", (unsigned long long)popped,
		   (unsigned long long)dropped);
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
