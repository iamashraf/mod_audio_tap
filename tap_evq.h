/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* The FIFO between the threads that raise audio_tap:: events and the one module thread that fires them, so that
 * a blocked FreeSWITCH event queue never stalls the lws service thread. No FreeSWITCH dependency.
 *
 * Threads: any number of producers push, one consumer pops. mutex guards everything but dropped; it is never held
 * across a call out of this file. Memory: an entry is one malloc block, freed by the consumer. */
#ifndef TAP_EVQ_H
#define TAP_EVQ_H
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>

typedef struct tap_evq_entry {
	struct tap_evq_entry *next;
	const char *what, *uuid, *name, *body; /* in the same block, after the struct */
	const char *reason, *state;			   /* the same, or NULL: the Reason and State headers */
	size_t body_len;
} tap_evq_entry_t;

typedef struct {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	tap_evq_entry_t *head, *tail;
	size_t count, bytes; /* queued entries, and the bytes of their bodies */
	size_t max_count, max_bytes, keep_extra;
	int closed;
	atomic_uint_fast64_t dropped; /* pushes refused: a cap, a closed queue or out of memory */
} tap_evq_t;

/* 0 or -1. Entries over max_count, or bodies over max_bytes together, are refused. "stopped" and "give_up" may
 * exceed those caps by keep_extra entries in all (count only: their bodies are a few dozen bytes). */
int tap_evq_init(tap_evq_t *q, size_t max_count, size_t max_bytes, size_t keep_extra);
/* Frees what is still queued. No other thread may be using q. */
void tap_evq_destroy(tap_evq_t *q);

/* Copies the strings and appends them. reason and state may be NULL (no header). Only the body counts toward
 * max_bytes: the two words are a few bytes, and only stopped and give_up carry them.
 * 0 queued; -1 dropped and counted (a cap, a closed queue, or no memory).
 * "stopped" and "give_up" may go over the caps, up to keep_extra entries: a tap raises at most one of each, so the
 * caller sets keep_extra from the number of taps. Beyond that they are dropped like any other. Never blocks;
 * malloc runs outside the mutex. */
int tap_evq_push(tap_evq_t *q, const char *what, const char *uuid, const char *name, const char *body,
				 const char *reason, const char *state);
/* Oldest entry, waiting for one. NULL once the queue is closed and empty. Free it with free(). */
tap_evq_entry_t *tap_evq_pop(tap_evq_t *q);
/* No later push is accepted. pop still returns what is queued, then NULL. */
void tap_evq_close(tap_evq_t *q);
#endif
