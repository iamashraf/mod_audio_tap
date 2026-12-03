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
 * reg_test.c -- tests for tap_reg.c
 *
 */

#include "tap_reg.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static tap_node_t *node(const char *uuid, const char *name)
{
	tap_node_t *n = calloc(1, sizeof(*n));

	assert(n);
	(void)snprintf(n->uuid, sizeof(n->uuid), "%s", uuid);
	(void)snprintf(n->name, sizeof(n->name), "%s", name);
	return n;
}

static void test_add_get(void)
{
	tap_reg_t r;
	tap_node_t *a = node("u1", "default"), *b = node("u1", "default"), *c = node("u1", "ai"), *d = node("u2", "x");
	tap_node_t *got[5];

	assert(tap_reg_init(&r) == 0);
	assert(tap_reg_add(&r, a, 3) == 0);
	assert(tap_reg_add(&r, b, 3) == -1); /* same call and name */
	assert(tap_reg_add(&r, c, 3) == 0);
	assert(tap_reg_add(&r, d, 2) == -2); /* full */
	assert(tap_reg_count(&r) == 2 && a->api_refs == 1);
	assert(tap_reg_get(&r, "u1", "default") == a && a->api_refs == 2);
	assert(tap_reg_get(&r, "u1", "nope") == NULL && tap_reg_get(&r, "u9", "default") == NULL);
	assert(tap_reg_get_call(&r, "u1", got, 4) == 2 && a->api_refs == 3 && c->api_refs == 2);
	assert(tap_reg_get_call(&r, "u1", got, 1) == 1);
	tap_reg_put(&r, got[0]);

	/* retired: invisible to lookups and the name check, still listed and counted */
	assert(tap_reg_retire(&r, a) == 1 && tap_reg_retire(&r, a) == 0);
	assert(tap_reg_get(&r, "u1", "default") == NULL);
	assert(tap_reg_add(&r, b, 3) == 0);
	assert(tap_reg_count(&r) == 3);
	assert(tap_reg_get_call(&r, "u1", got, 4) == 2);
	tap_reg_put(&r, got[0]);
	tap_reg_put(&r, got[1]);
	/* every listed tap, retired ones too */
	assert(tap_reg_get_all(&r, got, 4) == 3 && a->api_refs == 4);
	assert(tap_reg_get_all(&r, got + 3, 1) == 1);
	tap_reg_put(&r, got[0]);
	tap_reg_put(&r, got[1]);
	tap_reg_put(&r, got[2]);
	tap_reg_put(&r, got[3]);
	tap_reg_destroy(&r);
	free(a);
	free(b);
	free(c);
	free(d);
}

static void test_unlink_rule(void)
{
	tap_reg_t r;
	tap_node_t *a = node("u1", "default"), *snap[4];

	assert(tap_reg_init(&r) == 0);
	assert(tap_reg_add(&r, a, 10) == 0);
	assert(tap_reg_unlink_if_done(&r, a) == 0); /* both holds and a reference */
	tap_reg_release(a, TAP_HOLD_BUG);
	tap_reg_release(a, TAP_HOLD_CONN);
	assert(tap_reg_unlink_if_done(&r, a) == 0); /* the reference from add */
	assert(tap_reg_wake(&r, a) == 1 && tap_reg_wake(&r, a) == 0);
	tap_reg_put(&r, a);
	assert(tap_reg_unlink_if_done(&r, a) == 0); /* queued */
	assert(tap_reg_take_wakes(&r) == a && a->wake_next == NULL && tap_reg_take_wakes(&r) == NULL);
	tap_reg_woken(a);
	assert(tap_reg_snapshot(&r, snap, 4) == 1 && snap[0] == a);
	assert(tap_reg_unlink_if_done(&r, a) == 1);
	assert(tap_reg_count(&r) == 0 && tap_reg_snapshot(&r, snap, 4) == 0);
	tap_reg_destroy(&r);
	free(a);
}

static void test_wake_order(void)
{
	tap_reg_t r;
	tap_node_t *a = node("u1", "a"), *b = node("u1", "b"), *n;
	int seen = 0;

	assert(tap_reg_init(&r) == 0);
	assert(tap_reg_add(&r, a, 10) == 0 && tap_reg_add(&r, b, 10) == 0);
	assert(tap_reg_wake(&r, a) == 1 && tap_reg_wake(&r, b) == 1);
	for (n = tap_reg_take_wakes(&r); n;) {
		tap_node_t *next = n->wake_next;

		tap_reg_woken(n);
		seen |= n == a ? 1 : 2;
		n = next;
	}
	assert(seen == 3);
	/* woken: may queue again */
	assert(tap_reg_wake(&r, a) == 1);
	assert(tap_reg_take_wakes(&r) == a);
	tap_reg_woken(a);
	tap_reg_put(&r, a);
	tap_reg_put(&r, b);
	tap_reg_release(a, TAP_HOLD_ALL);
	tap_reg_release(b, TAP_HOLD_ALL);
	assert(tap_reg_unlink_if_done(&r, a) == 1 && tap_reg_unlink_if_done(&r, b) == 1);
	tap_reg_destroy(&r);
	free(a);
	free(b);
}

int main(void)
{
	test_add_get();
	test_unlink_rule();
	test_wake_order();
	puts("reg_test: ok");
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
