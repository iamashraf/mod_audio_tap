/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* Fails each allocation in turn: a complete result or a clean failure, and no leak. */
#include "tap_core.h"
#include "tap_json.h"
#include "tap_options.h"
#include "tap_proto.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *__real_malloc(size_t n);
char *__real_strdup(const char *s);
void *__wrap_malloc(size_t n);
char *__wrap_strdup(const char *s);

static int fail_at, calls; /* single threaded test */

static int failing(void) { return ++calls == fail_at; }

void *__wrap_malloc(size_t n) { return failing() ? NULL : __real_malloc(n); }

char *__wrap_strdup(const char *s) { return failing() ? NULL : __real_strdup(s); }

/* Runs one case with allocation number 1, 2, ... failing, until a run needs no more allocations. */
static void sweep(int (*run)(void), const char *what)
{
	for (fail_at = 1;; fail_at++) {
		int ok;

		calls = 0;
		ok = run();
		if (calls < fail_at) {
			assert(ok); /* nothing failed, so it must have worked */
			break;
		}
		assert(fail_at < 1000);
	}
	assert(fail_at > 1);
	printf("  %s: %d allocation failures handled\n", what, fail_at - 1);
}

/* 1: complete result, 0: clean failure. Anything half built asserts. */
static int same(char *got, const char *want)
{
	if (!got) { return 0; }
	assert(!strcmp(got, want));
	free(got);
	return 1;
}

static const tap_start_t start = {"default",		   "u",	  "s", "1001", "1000", "t", "{\"k\":[1,\"v\"]}",
								  {"caller", "agent"}, 16000, 2,   1,	   7};
static char *want_start, *want_event, *want_stop;

static int run_start(void) { return same(tap_msg_start(&start), want_start); }

static int run_event(void)
{
	return same(tap_msg_event("dtmf", 1, "{\"digit\":\"5\",\"duration_ms\":160}"), want_event);
}

static int run_stop(void) { return same(tap_msg_stop("hangup", 1, 2), want_stop); }

static int run_srv(void)
{
	const char *in = "{\"type\":\"stop\",\"reason\":\"r\"}";
	char reason[8];
	tap_srv_t r = tap_srv_parse(in, strlen(in), 100, reason, sizeof(reason));

	assert(r == TAP_SRV_INVALID || (r == TAP_SRV_STOP && !strcmp(reason, "r")));
	return r == TAP_SRV_STOP;
}

static int parse_options(const char *json)
{
	tap_options_t o;
	char err[80];
	int r = tap_options_parse(json, &o, err, sizeof(err));

	if (r) {
		assert(!o.metadata_json && !o.bearer[0]);
		return 0;
	}
	assert(o.metadata_json && o.metadata_json[0] == '{');
	tap_options_free(&o);
	return 1;
}

static int run_options(void)
{
	return parse_options(
		"{\"name\":\"n\",\"metadata\":{\"a\":\"b\"},\"headers\":{\"X\":\"y\"},\"auth\":{\"bearer\":\"t\"}}");
}

static int run_options_defaults(void) { return parse_options(NULL); }

/* The conference query at start: an allocation failure leaves the mute state unknown (-1), never wrong. */
static int run_conf_muted(void)
{
	int m = tap_conf_muted("[{\"members\":[{\"uuid\":\"u\",\"flags\":{\"can_speak\":false,\"hold\":false}}]}]", "u");

	assert(m == 1 || m == -1);
	return m == 1;
}

/* A server message whose buffer cannot be had is refused whole, and the next one is read. */
static int run_rx(void)
{
	tap_rx_t rx;
	int r, ok;

	tap_rx_init(&rx, 16);
	r = tap_rx_add(&rx, "{\"a\"", 4, 0);
	assert(r == TAP_RX_MORE);
	r = tap_rx_add(&rx, ":1}", 3, 1);
	assert(r == TAP_RX_DONE || r == TAP_RX_NOMEM);
	ok = r == TAP_RX_DONE && !strcmp(rx.buf, "{\"a\":1}");
	assert(r == TAP_RX_NOMEM || ok);
	tap_rx_free(&rx);
	return ok;
}

/* An event body as tap_ws.c builds one: all its members, or no body at all. */
static int run_body(void)
{
	cJSON *o = cJSON_CreateObject();

	cJSON_AddStringToObject(o, "reason", "hangup");
	cJSON_AddNumberToObject(o, "frames_sent", 1);
	cJSON_AddNumberToObject(o, "frames_dropped", 2);
	return same(tap_json_print(o, 3), "{\"reason\":\"hangup\",\"frames_sent\":1,\"frames_dropped\":2}");
}

int main(void)
{
	cJSON_Hooks hooks = {__wrap_malloc, free};

	cJSON_InitHooks(&hooks);
	want_start = tap_msg_start(&start);
	want_event = tap_msg_event("dtmf", 1, "{\"digit\":\"5\",\"duration_ms\":160}");
	want_stop = tap_msg_stop("hangup", 1, 2);
	assert(want_start && want_event && want_stop);

	sweep(run_start, "tap_msg_start");
	sweep(run_event, "tap_msg_event");
	sweep(run_stop, "tap_msg_stop");
	sweep(run_srv, "tap_srv_parse");
	sweep(run_options, "tap_options_parse");
	sweep(run_options_defaults, "tap_options_parse defaults");
	sweep(run_conf_muted, "tap_conf_muted");
	sweep(run_rx, "tap_rx_add");
	sweep(run_body, "event body");

	free(want_start);
	free(want_event);
	free(want_stop);
	puts("allocation failure tests passed");
	return 0;
}
