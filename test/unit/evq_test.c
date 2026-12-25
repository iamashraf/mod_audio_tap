/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "tap_evq.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void push(tap_evq_t *q, const char *what, const char *body, int expect)
{
	assert(tap_evq_push(q, what, "uuid-1", "default", body, NULL, NULL) == expect);
}

static void test_fifo_and_copy(void)
{
	tap_evq_t q;
	char body[8] = "first", *name = strdup("default");
	tap_evq_entry_t *e;

	assert(tap_evq_init(&q, 10, 100, 0) == 0);
	assert(tap_evq_push(&q, "connect", "uuid-1", name, body, NULL, NULL) == 0);
	/* the entry holds copies */
	memset(body, 'x', sizeof(body) - 1);
	free(name);
	push(&q, "disconnect", "second", 0);
	push(&q, "stopped", "", 0);
	assert(q.count == 3 && q.bytes == strlen("first") + strlen("second"));
	e = tap_evq_pop(&q);
	assert(!strcmp(e->what, "connect") && !strcmp(e->uuid, "uuid-1") && !strcmp(e->name, "default") &&
		   !strcmp(e->body, "first") && e->body_len == 5);
	free(e);
	e = tap_evq_pop(&q);
	assert(!strcmp(e->what, "disconnect") && !strcmp(e->body, "second"));
	free(e);
	e = tap_evq_pop(&q);
	assert(!strcmp(e->what, "stopped") && !e->body[0]);
	free(e);
	assert(q.count == 0 && q.bytes == 0 && q.head == NULL && q.tail == NULL);
	push(&q, "connect", "again", 0); /* the emptied queue still takes pushes */
	free(tap_evq_pop(&q));
	assert(atomic_load(&q.dropped) == 0);
	tap_evq_destroy(&q);
}

/* Reason and State are copies too, optional, and no part of the byte count. */
static void test_reason_and_state(void)
{
	tap_evq_t q;
	char reason[16] = "receiver_lost", state[16] = "failed";
	tap_evq_entry_t *e;

	assert(tap_evq_init(&q, 4, 20, 2) == 0);
	assert(tap_evq_push(&q, "give_up", "uuid-1", "default", "{\"a\":1}", reason, state) == 0);
	memset(reason, 'x', sizeof(reason) - 1);
	memset(state, 'x', sizeof(state) - 1);
	push(&q, "connect", "{}", 0);
	assert(tap_evq_push(&q, "stopped", "uuid-1", "default", "", "api", NULL) == 0);
	assert(tap_evq_push(&q, "stopped", "uuid-2", "other", "{}", NULL, "stopped") == 0);
	assert(q.count == 4 && q.bytes == strlen("{\"a\":1}") + strlen("{}") + strlen("{}"));
	e = tap_evq_pop(&q);
	assert(!strcmp(e->what, "give_up") && !strcmp(e->body, "{\"a\":1}") && !strcmp(e->reason, "receiver_lost") &&
		   !strcmp(e->state, "failed") && e->body_len == 7);
	free(e);
	e = tap_evq_pop(&q); /* none given: NULL, so no header */
	assert(!strcmp(e->what, "connect") && e->reason == NULL && e->state == NULL && !strcmp(e->body, "{}"));
	free(e);
	e = tap_evq_pop(&q);
	assert(!strcmp(e->reason, "api") && e->state == NULL && !e->body[0] && !strcmp(e->uuid, "uuid-1"));
	free(e);
	e = tap_evq_pop(&q);
	assert(e->reason == NULL && !strcmp(e->state, "stopped") && !strcmp(e->name, "other") && !strcmp(e->body, "{}"));
	free(e);
	assert(q.count == 0 && q.bytes == 0 && atomic_load(&q.dropped) == 0);
	/* a refused push leaves nothing behind */
	assert(tap_evq_push(&q, "connect", "uuid-1", "default", "123456789012345678901", "x", "y") == -1);
	assert(q.count == 0 && q.bytes == 0 && atomic_load(&q.dropped) == 1);
	tap_evq_destroy(&q);
}

static void test_count_cap(void)
{
	tap_evq_t q;
	int i;

	assert(tap_evq_init(&q, 3, 1000, 0) == 0);
	for (i = 0; i < 3; i++) { push(&q, "overrun", "b", 0); }
	push(&q, "overrun", "b", -1);
	push(&q, "overrun", "b", -1);
	assert(q.count == 3 && atomic_load(&q.dropped) == 2);
	free(tap_evq_pop(&q)); /* room again */
	push(&q, "overrun", "b", 0);
	assert(q.count == 3 && atomic_load(&q.dropped) == 2);
	tap_evq_destroy(&q);
}

static void test_byte_cap(void)
{
	tap_evq_t q;

	assert(tap_evq_init(&q, 100, 10, 0) == 0);
	push(&q, "server_message", "123456", 0);
	push(&q, "server_message", "12345", -1); /* 11 bytes */
	push(&q, "server_message", "1234", 0);	 /* exactly 10 */
	assert(q.bytes == 10 && q.count == 2 && atomic_load(&q.dropped) == 1);
	push(&q, "server_message", "", 0); /* an empty body adds no bytes */
	free(tap_evq_pop(&q));
	assert(q.bytes == 4);
	push(&q, "server_message", "12345678901", -1); /* one body over the whole cap */
	assert(q.bytes == 4 && atomic_load(&q.dropped) == 2);
	tap_evq_destroy(&q);
}

/* stopped and give_up are queued over both caps, up to keep_extra entries, and the accounting stays exact. */
static void test_keep(void)
{
	tap_evq_t q;
	size_t i;
	tap_evq_entry_t *e;

	assert(tap_evq_init(&q, 2, 8, 2) == 0);
	push(&q, "connect", "1", 0);
	push(&q, "connect", "2", 0);
	push(&q, "connect", "3", -1);
	push(&q, "stopped", "{\"reason\":\"hangup\"}", 0); /* over both caps */
	push(&q, "give_up", "{}", 0);
	push(&q, "connect", "4", -1);	   /* still full */
	push(&q, "stopped_late", "5", -1); /* only those two names get in */
	push(&q, "stopped", "{}", -1);	   /* max_count + keep_extra entries: the extra is used up */
	push(&q, "give_up", "{}", -1);
	assert(q.count == 4 && q.bytes == 2 + strlen("{\"reason\":\"hangup\"}") + 2 && atomic_load(&q.dropped) == 5);
	for (i = 0; i < 4; i++) {
		e = tap_evq_pop(&q);
		assert(e && !strcmp(e->what, i == 0 ? "connect" : i == 1 ? "connect" : i == 2 ? "stopped" : "give_up"));
		free(e);
	}
	assert(q.count == 0 && q.bytes == 0);
	push(&q, "stopped", "{}", 0); /* the extra is free again */
	free(tap_evq_pop(&q));
	push(&q, "connect", "5", 0); /* the caps apply again */
	tap_evq_destroy(&q);
}

static void test_close(void)
{
	tap_evq_t q;
	tap_evq_entry_t *e;

	assert(tap_evq_init(&q, 5, 100, 0) == 0);
	push(&q, "connect", "1", 0);
	tap_evq_close(&q);
	push(&q, "connect", "2", -1); /* a closed queue takes nothing, kept or not */
	push(&q, "stopped", "{}", -1);
	assert(atomic_load(&q.dropped) == 2);
	e = tap_evq_pop(&q); /* what was queued still comes out */
	assert(e && !strcmp(e->body, "1"));
	free(e);
	assert(tap_evq_pop(&q) == NULL && tap_evq_pop(&q) == NULL);
	tap_evq_destroy(&q);
}

/* Entries left in the queue are freed by destroy: the sanitizers report a leak otherwise. */
static void test_destroy_with_entries(void)
{
	tap_evq_t q;

	assert(tap_evq_init(&q, 5, 100, 0) == 0);
	push(&q, "connect", "1", 0);
	push(&q, "stopped", "2", 0);
	tap_evq_destroy(&q);
}

int main(void)
{
	test_fifo_and_copy();
	test_reason_and_state();
	test_count_cap();
	test_byte_cap();
	test_keep();
	test_close();
	test_destroy_with_entries();
	printf("evq_test: ok\n");
	return 0;
}
