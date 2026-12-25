/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "tap_evq.h"

#include <stdlib.h>
#include <string.h>

int tap_evq_init(tap_evq_t *q, size_t max_count, size_t max_bytes, size_t keep_extra)
{
	memset(q, 0, sizeof(*q));
	q->max_count = max_count;
	q->max_bytes = max_bytes;
	q->keep_extra = keep_extra;
	atomic_init(&q->dropped, 0);
	if (pthread_mutex_init(&q->mutex, NULL)) { return -1; }
	if (pthread_cond_init(&q->cond, NULL)) {
		pthread_mutex_destroy(&q->mutex);
		return -1;
	}
	return 0;
}

void tap_evq_destroy(tap_evq_t *q)
{
	while (q->head) {
		tap_evq_entry_t *e = q->head;

		q->head = e->next;
		free(e);
	}
	pthread_cond_destroy(&q->cond);
	pthread_mutex_destroy(&q->mutex);
}

/* Appends s to the block at *p and returns where it starts. */
static const char *put(char **p, const char *s, size_t len)
{
	char *at = *p;

	memcpy(at, s, len + 1);
	*p += len + 1;
	return at;
}

int tap_evq_push(tap_evq_t *q, const char *what, const char *uuid, const char *name, const char *body,
				 const char *reason, const char *state)
{
	int keep = !strcmp(what, "stopped") || !strcmp(what, "give_up");
	size_t wl = strlen(what), ul = strlen(uuid), nl = strlen(name), bl = strlen(body);
	size_t rl = reason ? strlen(reason) : 0, sl = state ? strlen(state) : 0;
	tap_evq_entry_t *e;
	char *p;
	int full;

	/* Reserve the room first, so a refused push costs no malloc. */
	pthread_mutex_lock(&q->mutex);
	if (keep) {
		full = q->closed || q->count >= q->max_count + q->keep_extra;
	} else {
		/* bytes may sit above the cap, by kept entries: compare without subtracting a larger from a smaller. */
		full = q->closed || q->count >= q->max_count || bl > q->max_bytes || q->bytes > q->max_bytes - bl;
	}
	if (!full) {
		q->count++;
		q->bytes += bl;
	}
	pthread_mutex_unlock(&q->mutex);
	if (full) {
		atomic_fetch_add(&q->dropped, 1);
		return -1;
	}
	e = malloc(sizeof(*e) + wl + ul + nl + bl + rl + sl + 6);
	if (e) {
		p = (char *)(e + 1);
		e->next = NULL;
		e->what = put(&p, what, wl);
		e->uuid = put(&p, uuid, ul);
		e->name = put(&p, name, nl);
		e->body = put(&p, body, bl);
		e->reason = reason ? put(&p, reason, rl) : NULL;
		e->state = state ? put(&p, state, sl) : NULL;
		e->body_len = bl;
	}
	pthread_mutex_lock(&q->mutex);
	if (!e || q->closed) {
		q->count--;
		q->bytes -= bl;
		pthread_mutex_unlock(&q->mutex);
		free(e);
		atomic_fetch_add(&q->dropped, 1);
		return -1;
	}
	if (q->tail) {
		q->tail->next = e;
	} else {
		q->head = e;
	}
	q->tail = e;
	pthread_cond_signal(&q->cond);
	pthread_mutex_unlock(&q->mutex);
	/* cppcheck-suppress memleak */
	return 0;
}

tap_evq_entry_t *tap_evq_pop(tap_evq_t *q)
{
	tap_evq_entry_t *e;

	pthread_mutex_lock(&q->mutex);
	while (!q->head && !q->closed) { pthread_cond_wait(&q->cond, &q->mutex); }
	e = q->head;
	if (e) {
		q->head = e->next;
		if (!q->head) { q->tail = NULL; }
		q->count--;
		q->bytes -= e->body_len;
	}
	pthread_mutex_unlock(&q->mutex);
	return e;
}

void tap_evq_close(tap_evq_t *q)
{
	pthread_mutex_lock(&q->mutex);
	q->closed = 1;
	pthread_cond_broadcast(&q->cond);
	pthread_mutex_unlock(&q->mutex);
}
