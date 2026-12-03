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
 * reg_tsan.c -- the tap lifetime rule under real threads
 *
 */

/* Plays the module's threads against each other with the lifetime rule of tap_reg.h: media threads wake
 * their tap and then give up the bug hold (the CLOSE callback), API threads look taps up, stop them and
 * put them back, and one service thread drains wake-ups, finishes taps and frees them. Built with
 * ThreadSanitizer for races and with AddressSanitizer for use after free. */
#include "tap_reg.h"
#include <assert.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CALLS 16
#define ROUNDS 40
#define WAKES 200
#define API_THREADS 3

typedef struct {
	tap_node_t node; /* first, so a node is its tap */
	pthread_mutex_t mutex;
	int stop_requested; /* guarded by mutex */
	unsigned long work; /* guarded by mutex */
} tap_t;

static tap_reg_t reg;
static atomic_int media_left = CALLS;
static atomic_int freed;
static atomic_int started;

static void touch(tap_t *t, int stop)
{
	pthread_mutex_lock(&t->mutex);
	t->work++;
	if (stop) { t->stop_requested = 1; }
	pthread_mutex_unlock(&t->mutex);
}

/* One call: start a tap, push frames, hang up; again ROUNDS times. */
static void *media(void *arg)
{
	int call = (int)(intptr_t)arg, round, i;

	for (round = 0; round < ROUNDS; round++) {
		tap_t *t = calloc(1, sizeof(*t));

		assert(t);
		pthread_mutex_init(&t->mutex, NULL);
		(void)snprintf(t->node.uuid, sizeof(t->node.uuid), "call-%d", call);
		(void)snprintf(t->node.name, sizeof(t->node.name), "default");
		/* an older tap of this call may still be live if the service thread has not retired it */
		while (tap_reg_add(&reg, &t->node, CALLS * 4) != 0) { sched_yield(); }
		atomic_fetch_add(&started, 1);
		tap_reg_put(&reg, &t->node);
		for (i = 0; i < WAKES; i++) {
			touch(t, 0);
			tap_reg_wake(&reg, &t->node);
		}
		/* CLOSE callback: request the stop, wake, then give up the hold as the last access */
		touch(t, 1);
		tap_reg_wake(&reg, &t->node);
		tap_reg_release(&t->node, TAP_HOLD_BUG);
	}
	atomic_fetch_sub(&media_left, 1);
	return NULL;
}

static void *api(void *arg)
{
	unsigned seed = (unsigned)(uintptr_t)arg;

	while (atomic_load(&media_left) > 0) {
		char uuid[TAP_UUID_MAX + 1];
		tap_node_t *n;

		seed = seed * 1103515245u + 12345u;
		(void)snprintf(uuid, sizeof(uuid), "call-%u", (seed >> 16) % CALLS);
		n = tap_reg_get(&reg, uuid, "default");
		if (n) {
			/* status, or a stop now and then */
			touch((tap_t *)n, (seed & 7) == 0);
			tap_reg_wake(&reg, n);
			tap_reg_put(&reg, n);
		}
	}
	return NULL;
}

static void service_pass(tap_node_t **snap)
{
	tap_node_t *n = tap_reg_take_wakes(&reg);
	size_t count, i;

	while (n) {
		tap_node_t *next = n->wake_next;

		tap_reg_woken(n);
		touch((tap_t *)n, 0);
		n = next;
	}
	count = tap_reg_snapshot(&reg, snap, CALLS * 4);
	for (i = 0; i < count; i++) {
		tap_t *t = (tap_t *)snap[i];
		int stop;

		pthread_mutex_lock(&t->mutex);
		stop = t->stop_requested;
		pthread_mutex_unlock(&t->mutex);
		if (stop && tap_reg_retire(&reg, &t->node)) { tap_reg_release(&t->node, TAP_HOLD_CONN); }
		if (tap_reg_unlink_if_done(&reg, &t->node)) {
			pthread_mutex_destroy(&t->mutex);
			memset(t, 0xa5, sizeof(*t));
			free(t);
			atomic_fetch_add(&freed, 1);
		}
	}
}

int main(void)
{
	pthread_t m[CALLS], a[API_THREADS];
	tap_node_t *snap[CALLS * 4];
	int i;

	assert(tap_reg_init(&reg) == 0);
	for (i = 0; i < CALLS; i++) { assert(pthread_create(&m[i], NULL, media, (void *)(intptr_t)i) == 0); }
	for (i = 0; i < API_THREADS; i++) { assert(pthread_create(&a[i], NULL, api, (void *)(uintptr_t)(i + 1)) == 0); }
	while (atomic_load(&media_left) > 0) { service_pass(snap); }
	for (i = 0; i < CALLS; i++) { pthread_join(m[i], NULL); }
	for (i = 0; i < API_THREADS; i++) { pthread_join(a[i], NULL); }
	while (tap_reg_count(&reg) > 0) { service_pass(snap); }
	assert(atomic_load(&freed) == CALLS * ROUNDS && atomic_load(&started) == CALLS * ROUNDS);
	tap_reg_destroy(&reg);
	printf("reg_tsan: ok, %d taps\n", atomic_load(&freed));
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
