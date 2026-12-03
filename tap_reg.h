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
 * tap_reg.h -- tap registry, lifetime and wake-ups
 *
 */

/* Every tap is listed here from start until the service thread frees it. No FreeSWITCH dependency.
 *
 * Lifetime rule. Three kinds of holder keep a tap alive:
 *  - the media bug, from start until its CLOSE callback ends (TAP_HOLD_BUG);
 *  - the service thread's connection state, until the tap is finished (TAP_HOLD_CONN);
 *  - any number of API, dialplan or event threads that looked it up (api_refs).
 * Each holder gives up its hold as its very last access to the tap. Only the service thread frees,
 * and only a tap that tap_reg_unlink_if_done unlinked: both holds given up, no API reference, not
 * queued for a wake-up.
 *
 * Retired taps stay listed (and counted against the limit) while they drain, but lookups and the
 * one-name-per-call check no longer see them, so a new tap of the same name can start at once.
 *
 * Threads: the list, api_refs and retired are guarded by reg->mutex, which is never held across a
 * call out of this file. The wake stack is lock free with one consumer, the service thread, which
 * takes the whole stack at once, so there is no ABA. Lock order: reg->mutex before any tap mutex.
 * Memory: nodes belong to the caller (embedded in the tap). Nothing allocates. */
#ifndef TAP_REG_H
#define TAP_REG_H
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>

#define TAP_UUID_MAX 36 /* SWITCH_UUID_FORMATTED_LENGTH */
#define TAP_KEY_NAME_MAX 64
#define TAP_HOLD_BUG 1u
#define TAP_HOLD_CONN 2u
#define TAP_HOLD_ALL (TAP_HOLD_BUG | TAP_HOLD_CONN)

typedef struct tap_node tap_node_t;

struct tap_node {
	tap_node_t *prev, *next; /* guarded by reg mutex */
	tap_node_t *wake_next;	 /* owned by the wake stack while queued */
	atomic_int queued;
	atomic_uint released; /* TAP_HOLD_* bits given up */
	unsigned api_refs;	  /* guarded by reg mutex */
	int retired;		  /* guarded by reg mutex */
	char uuid[TAP_UUID_MAX + 1], name[TAP_KEY_NAME_MAX + 1];
};

typedef struct {
	pthread_mutex_t mutex;
	tap_node_t *head; /* guarded by mutex */
	size_t count;	  /* guarded by mutex */
	_Atomic(tap_node_t *) wakes;
} tap_reg_t;

int tap_reg_init(tap_reg_t *r);
void tap_reg_destroy(tap_reg_t *r);

/* n must be zeroed apart from uuid and name. 0 listed; -1 a live tap of that uuid and name exists;
 * -2 max taps are listed. On success the caller holds one API reference. */
int tap_reg_add(tap_reg_t *r, tap_node_t *n, size_t max);
/* A live tap with an API reference, or NULL. */
tap_node_t *tap_reg_get(tap_reg_t *r, const char *uuid, const char *name);
/* Up to max live taps of a call, each with an API reference. */
size_t tap_reg_get_call(tap_reg_t *r, const char *uuid, tap_node_t **out, size_t max);
/* Up to max listed taps, live or retired, each with an API reference. For shutdown and stats. */
size_t tap_reg_get_all(tap_reg_t *r, tap_node_t **out, size_t max);
/* Ends an API reference. The node may be freed as soon as this returns. */
void tap_reg_put(tap_reg_t *r, tap_node_t *n);
/* Hides the tap from lookups. 1 the first time. */
int tap_reg_retire(tap_reg_t *r, tap_node_t *n);
/* Gives up a hold. The node may be freed as soon as this returns. */
void tap_reg_release(tap_node_t *n, unsigned hold);
/* Queues n for the service thread. 1 if it was not queued yet: the caller then signals the service
 * thread. The caller must hold the tap alive (a hold or a reference) during the call. */
int tap_reg_wake(tap_reg_t *r, tap_node_t *n);
/* Service thread: takes every queued node, linked through wake_next. For each, read wake_next first,
 * then call tap_reg_woken before reading its state, so a later wake queues it again (and may rewrite
 * wake_next). */
tap_node_t *tap_reg_take_wakes(tap_reg_t *r);
void tap_reg_woken(tap_node_t *n);
/* Service thread: unlinks n if nothing holds it. 1 if unlinked; the caller then frees it. */
int tap_reg_unlink_if_done(tap_reg_t *r, tap_node_t *n);
/* Copies up to max listed nodes, live or retired, into out. Only the service thread may use the result
 * without a reference, because only it frees. */
size_t tap_reg_snapshot(tap_reg_t *r, tap_node_t **out, size_t max);
size_t tap_reg_count(tap_reg_t *r);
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
