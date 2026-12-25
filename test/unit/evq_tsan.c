/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* The queue under real threads: producers that push at the same time, one consumer. Built with TSan and with ASan. */
#include "tap_evq.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PRODUCERS 4
#define PER_PRODUCER 20000
#define KEPT_EVERY 50

static tap_evq_t q;
static pthread_t prod[PRODUCERS];
static atomic_uint_fast64_t pushed, kept;

static void *producer(void *arg)
{
	int id = (int)(intptr_t)arg, i;
	char uuid[16], body[16];

	(void)snprintf(uuid, sizeof(uuid), "p%d", id);
	for (i = 0; i < PER_PRODUCER; i++) {
		int keep = i % KEPT_EVERY == 0;

		(void)snprintf(body, sizeof(body), "%d", i);
		if (tap_evq_push(&q, keep ? "stopped" : "connect", uuid, "default", body, keep ? "api" : NULL,
						 keep ? "stopped" : NULL) == 0) {
			atomic_fetch_add(&pushed, 1);
			if (keep) { atomic_fetch_add(&kept, 1); }
		}
	}
	return NULL;
}

/* Closes the queue once every producer is done, as the unload does. */
static void *closer(void *arg)
{
	int i;

	for (i = 0; i < PRODUCERS; i++) { pthread_join(prod[i], NULL); }
	tap_evq_close(&q);
	return arg;
}

int main(void)
{
	pthread_t c;
	int last[PRODUCERS], i;
	uint64_t popped = 0, kept_popped = 0, dropped;
	tap_evq_entry_t *e;

	/* Small caps: the producers outrun the consumer, so pushes are dropped. */
	assert(tap_evq_init(&q, 64, 400, 2000) == 0);
	for (i = 0; i < PRODUCERS; i++) {
		last[i] = -1;
		assert(pthread_create(&prod[i], NULL, producer, (void *)(intptr_t)i) == 0);
	}
	assert(pthread_create(&c, NULL, closer, NULL) == 0);
	while ((e = tap_evq_pop(&q))) {
		int id = (int)strtol(e->uuid + 1, NULL, 10), n = (int)strtol(e->body, NULL, 10);

		/* one producer's events come out in the order it pushed them */
		assert(id >= 0 && id < PRODUCERS && n > last[id]);
		last[id] = n;
		popped++;
		kept_popped += !strcmp(e->what, "stopped");
		free(e);
	}
	pthread_join(c, NULL);
	dropped = atomic_load(&q.dropped);
	assert(popped == atomic_load(&pushed) && kept_popped == atomic_load(&kept));
	/* every push either queued or was counted as dropped; the kept ones all got in */
	assert(popped + dropped == (uint64_t)PRODUCERS * PER_PRODUCER);
	assert(kept_popped == (uint64_t)PRODUCERS * (PER_PRODUCER / KEPT_EVERY));
	assert(q.count == 0 && q.bytes == 0);
	tap_evq_destroy(&q);
	printf("evq_tsan: ok, %llu queued, %llu dropped\n", (unsigned long long)popped, (unsigned long long)dropped);
	return 0;
}
