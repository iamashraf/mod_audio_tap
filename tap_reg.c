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
 * tap_reg.c -- tap registry, lifetime and wake-ups
 *
 */

#include "tap_reg.h"

#include <string.h>

int tap_reg_init(tap_reg_t *r)
{
	memset(r, 0, sizeof(*r));
	atomic_init(&r->wakes, NULL);
	return pthread_mutex_init(&r->mutex, NULL) ? -1 : 0;
}

void tap_reg_destroy(tap_reg_t *r) { pthread_mutex_destroy(&r->mutex); }

static int live(const tap_node_t *n, const char *uuid, const char *name)
{
	return !n->retired && !strcmp(n->uuid, uuid) && (!name || !strcmp(n->name, name));
}

int tap_reg_add(tap_reg_t *r, tap_node_t *n, size_t max)
{
	const tap_node_t *p;
	int rc = 0;

	pthread_mutex_lock(&r->mutex);
	for (p = r->head; p; p = p->next) {
		if (live(p, n->uuid, n->name)) {
			rc = -1;
			break;
		}
	}
	if (!rc && r->count >= max) { rc = -2; }
	if (!rc) {
		atomic_init(&n->queued, 0);
		atomic_init(&n->released, 0);
		n->api_refs = 1;
		n->retired = 0;
		n->prev = NULL;
		n->next = r->head;
		if (r->head) { r->head->prev = n; }
		r->head = n;
		r->count++;
	}
	pthread_mutex_unlock(&r->mutex);
	return rc;
}

tap_node_t *tap_reg_get(tap_reg_t *r, const char *uuid, const char *name)
{
	tap_node_t *n;

	pthread_mutex_lock(&r->mutex);
	for (n = r->head; n && !live(n, uuid, name); n = n->next) {}
	if (n) { n->api_refs++; }
	pthread_mutex_unlock(&r->mutex);
	return n;
}

size_t tap_reg_get_call(tap_reg_t *r, const char *uuid, tap_node_t **out, size_t max)
{
	tap_node_t *n;
	size_t count = 0;

	pthread_mutex_lock(&r->mutex);
	for (n = r->head; n && count < max; n = n->next) {
		if (live(n, uuid, NULL)) {
			n->api_refs++;
			out[count++] = n;
		}
	}
	pthread_mutex_unlock(&r->mutex);
	return count;
}

size_t tap_reg_get_all(tap_reg_t *r, tap_node_t **out, size_t max)
{
	tap_node_t *n;
	size_t count = 0;

	pthread_mutex_lock(&r->mutex);
	for (n = r->head; n && count < max; n = n->next) {
		n->api_refs++;
		out[count++] = n;
	}
	pthread_mutex_unlock(&r->mutex);
	return count;
}

void tap_reg_put(tap_reg_t *r, tap_node_t *n)
{
	pthread_mutex_lock(&r->mutex);
	n->api_refs--;
	pthread_mutex_unlock(&r->mutex);
}

int tap_reg_retire(tap_reg_t *r, tap_node_t *n)
{
	int first;

	pthread_mutex_lock(&r->mutex);
	first = !n->retired;
	n->retired = 1;
	pthread_mutex_unlock(&r->mutex);
	return first;
}

/* Release order: whatever the holder did to the tap happens before the service thread sees the bit. */
void tap_reg_release(tap_node_t *n, unsigned hold)
{
	atomic_fetch_or_explicit(&n->released, hold, memory_order_release);
}

int tap_reg_wake(tap_reg_t *r, tap_node_t *n)
{
	tap_node_t *head;

	if (atomic_exchange_explicit(&n->queued, 1, memory_order_acq_rel)) { return 0; }
	head = atomic_load_explicit(&r->wakes, memory_order_relaxed);
	do {
		n->wake_next = head;
	} while (!atomic_compare_exchange_weak_explicit(&r->wakes, &head, n, memory_order_release, memory_order_relaxed));
	return 1;
}

tap_node_t *tap_reg_take_wakes(tap_reg_t *r) { return atomic_exchange_explicit(&r->wakes, NULL, memory_order_acquire); }

void tap_reg_woken(tap_node_t *n) { atomic_store_explicit(&n->queued, 0, memory_order_release); }

int tap_reg_unlink_if_done(tap_reg_t *r, tap_node_t *n)
{
	int done;

	pthread_mutex_lock(&r->mutex);
	/* Acquire pairs with the release in tap_reg_release and tap_reg_woken. */
	done = n->api_refs == 0 && atomic_load_explicit(&n->released, memory_order_acquire) == TAP_HOLD_ALL &&
		   !atomic_load_explicit(&n->queued, memory_order_acquire);
	if (done) {
		if (n->prev) {
			n->prev->next = n->next;
		} else {
			r->head = n->next;
		}
		if (n->next) { n->next->prev = n->prev; }
		r->count--;
	}
	pthread_mutex_unlock(&r->mutex);
	return done;
}

size_t tap_reg_snapshot(tap_reg_t *r, tap_node_t **out, size_t max)
{
	tap_node_t *n;
	size_t count = 0;

	pthread_mutex_lock(&r->mutex);
	for (n = r->head; n && count < max; n = n->next) { out[count++] = n; }
	pthread_mutex_unlock(&r->mutex);
	return count;
}

size_t tap_reg_count(tap_reg_t *r)
{
	size_t count;

	pthread_mutex_lock(&r->mutex);
	count = r->count;
	pthread_mutex_unlock(&r->mutex);
	return count;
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
