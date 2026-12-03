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
 * proto_test.c -- tests for tap_proto.c
 *
 */

#include "tap_json.h"
#include "tap_proto.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_header(void)
{
	/* The byte example in docs/PROTOCOL.md. */
	const uint8_t doc[TAP_HDR_LEN] = {1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0x14};
	uint8_t b[TAP_HDR_LEN];
	tap_hdr_t h = {TAP_PROTO_VERSION, 0, 1, 20}, out;

	tap_hdr_encode(b, &h);
	assert(!memcmp(b, doc, sizeof(doc)));

	h.flags = TAP_FLAG_GAP;
	h.seq = 0x01020304u;
	h.ts_ms = 0x05060708090a0b0cull;
	tap_hdr_encode(b, &h);
	assert(b[1] == 1 && b[4] == 1 && b[7] == 4 && b[8] == 5 && b[15] == 0x0c);
	memset(&out, 0, sizeof(out));
	assert(tap_hdr_decode(b, sizeof(b), &out) == 0);
	assert(out.version == 1 && out.flags == TAP_FLAG_GAP && out.seq == h.seq && out.ts_ms == h.ts_ms);

	h.seq = UINT32_MAX;
	h.ts_ms = UINT64_MAX;
	tap_hdr_encode(b, &h);
	assert(tap_hdr_decode(b, sizeof(b), &out) == 0 && out.seq == UINT32_MAX && out.ts_ms == UINT64_MAX);

	assert(tap_hdr_decode(b, TAP_HDR_LEN - 1, &out) == -1);
	assert(tap_hdr_decode(b, 0, &out) == -1);
	b[0] = 2;
	assert(tap_hdr_decode(b, sizeof(b), &out) == -1);
	b[0] = 1;
	b[1] = 0x02; /* unknown flag */
	assert(tap_hdr_decode(b, sizeof(b), &out) == -1);
	b[1] = 0;
	b[2] = 1; /* reserved */
	assert(tap_hdr_decode(b, sizeof(b), &out) == -1);
	b[2] = 0;
	b[3] = 1;
	assert(tap_hdr_decode(b, sizeof(b), &out) == -1);
}

/* Compares the built message with the expected JSON, member order ignored, and frees it. */
static void expect_json(char *got, const char *want)
{
	cJSON *g, *w;

	assert(got);
	g = cJSON_Parse(got);
	w = cJSON_Parse(want);
	assert(g && w);
	if (!cJSON_Compare(g, w, 1)) {
		fprintf(stderr, "got  %s\nwant %s\n", got, want);
		assert(0);
	}
	cJSON_Delete(g);
	cJSON_Delete(w);
	free(got);
}

static void test_start(void)
{
	tap_start_t s = {
		"default",			 "6f1c", "a84b", "1001", "1000", "2026-12-02T10:00:00Z", "{\"k\":[1,{\"x\":true}]}",
		{"caller", "agent"}, 16000,	 2,		 0,		 -1};
	char *m;

	expect_json(tap_msg_start(&s),
				"{\"type\":\"start\",\"version\":1,\"tap\":\"default\",\"call_uuid\":\"6f1c\",\"sip_call_id\":\"a84b\","
				"\"caller\":\"1001\",\"callee\":\"1000\",\"started_at\":\"2026-12-02T10:00:00Z\",\"format\":{"
				"\"encoding\":\"L16\","
				"\"rate\":16000,\"channels\":2,\"layout\":[\"caller\",\"agent\"],\"frame_ms\":20},\"resumed\":false,"
				"\"last_seq\":null,\"metadata\":{\"k\":[1,{\"x\":true}]}}");

	s.resumed = 1;
	s.last_seq = 4294967295LL;
	s.channels = 1;
	s.layout[0] = "mixed";
	s.layout[1] = NULL;
	s.metadata_json = NULL;
	s.sip_call_id = NULL;
	/* SIP caller names are hostile: quotes, control bytes and broken UTF-8 must still give valid JSON text. */
	s.caller = "a\"\\\n\xff\xc0\xaf\xed\xa0\x80z\xc3\xa9\xf0\x9f\x98\x80\xe2\x82";
	m = tap_msg_start(&s);
	assert(m && strstr(m, "\"last_seq\":4294967295"));
	expect_json(
		m,
		"{\"type\":\"start\",\"version\":1,\"tap\":\"default\",\"call_uuid\":\"6f1c\",\"sip_call_id\":\"\","
		"\"caller\":\"a\\\"\\\\\\n\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\\ufffdz\\u00e9\\ud83d\\ude00\\ufffd\\ufffd\","
		"\"callee\":\"1000\",\"started_at\":\"2026-12-02T10:00:00Z\",\"format\":{\"encoding\":\"L16\",\"rate\":16000,"
		"\"channels\":1,\"layout\":[\"mixed\"],\"frame_ms\":20},\"resumed\":true,\"last_seq\":4294967295,\"metadata\":{"
		"}}");

	s.metadata_json = "[1]";
	assert(tap_msg_start(&s) == NULL);
	s.metadata_json = "{} x";
	assert(tap_msg_start(&s) == NULL);
	s.metadata_json = "{\"a\":\"\xff\"}";
	assert(tap_msg_start(&s) == NULL);
	s.metadata_json = "{}";
	s.channels = 3;
	assert(tap_msg_start(&s) == NULL);
	s.channels = 0;
	assert(tap_msg_start(&s) == NULL);
	s.channels = 2; /* layout[1] is NULL */
	assert(tap_msg_start(&s) == NULL);
	s.channels = 1;
	s.rate = 0;
	assert(tap_msg_start(&s) == NULL);
	assert(tap_msg_start(NULL) == NULL);
}

static void test_event_stop(void)
{
	char *m;

	expect_json(tap_msg_event("pause", 5120, NULL), "{\"type\":\"event\",\"event\":\"pause\",\"ts_ms\":5120}");
	expect_json(tap_msg_event("dtmf", 7300, "{\"digit\":\"5\",\"duration_ms\":160}"),
				"{\"type\":\"event\",\"event\":\"dtmf\",\"ts_ms\":7300,\"digit\":\"5\",\"duration_ms\":160}");
	/* Above 2^53 a double would round, so the digits must be written exactly. */
	m = tap_msg_event("hold", UINT64_MAX, "");
	assert(m && strstr(m, "\"ts_ms\":18446744073709551615"));
	free(m);
	assert(tap_msg_event(NULL, 0, NULL) == NULL);
	assert(tap_msg_event("dtmf", 0, "[]") == NULL);
	assert(tap_msg_event("dtmf", 0, "{") == NULL);
	/* extra members may not replace the envelope */
	assert(tap_msg_event("dtmf", 0, "{\"type\":\"stop\"}") == NULL);
	assert(tap_msg_event("dtmf", 0, "{\"event\":\"x\"}") == NULL);
	assert(tap_msg_event("dtmf", 0, "{\"ts_ms\":1}") == NULL);

	expect_json(tap_msg_stop("hangup", 1500, 0),
				"{\"type\":\"stop\",\"reason\":\"hangup\",\"frames_sent\":1500,\"frames_dropped\":0}");
	m = tap_msg_stop(NULL, UINT64_MAX, 9007199254740993ull);
	assert(m && strstr(m, "18446744073709551615") && strstr(m, "9007199254740993"));
	free(m);
}

static tap_srv_t srv(const char *in, char *reason, size_t n)
{
	size_t len = strlen(in);
	/* No NUL after the input, so ASan catches a parser that expects one. */
	char *copy = malloc(len ? len : 1);
	tap_srv_t r;

	assert(copy);
	memcpy(copy, in, len);
	r = tap_srv_parse(copy, len, 65536, reason, n);
	free(copy);
	return r;
}

static void test_server(void)
{
	char r[16] = "junk", deep[200];
	size_t i;

	assert(srv("{\"type\":\"stop\",\"reason\":\"quota\"}", r, sizeof(r)) == TAP_SRV_STOP && !strcmp(r, "quota"));
	assert(srv(" {\"type\":\"stop\"} ", r, sizeof(r)) == TAP_SRV_STOP && !strcmp(r, ""));
	assert(srv("{\"type\":\"hello\",\"reason\":5,\"x\":[1]}", r, sizeof(r)) == TAP_SRV_OTHER && !strcmp(r, ""));
	assert(srv("{\"type\":\"STOP\"}", r, sizeof(r)) == TAP_SRV_OTHER);

	/* reason goes into logs and events: no control bytes, no cut UTF-8 */
	assert(srv("{\"type\":\"stop\",\"reason\":\"a\\r\\nb\\u007f\"}", r, sizeof(r)) == TAP_SRV_STOP &&
		   !strcmp(r, "a??b?"));
	assert(srv("{\"type\":\"stop\",\"reason\":\"ab\\u00e9\"}", r, 4) == TAP_SRV_STOP && !strcmp(r, "ab"));
	assert(srv("{\"type\":\"stop\",\"reason\":\"abcdef\"}", r, 4) == TAP_SRV_STOP && !strcmp(r, "abc"));
	assert(srv("{\"type\":\"stop\",\"reason\":\"abc\"}", NULL, 0) == TAP_SRV_STOP);
	/* C1 controls, line separators and bidi controls could rewrite how a log line reads */
	assert(srv("{\"type\":\"stop\",\"reason\":\"a\\u0080\\u0085\\u009fb\\u061c\\u200e\\u200f\\u2028\\u2029"
			   "\\u202a\\u202e\\u2066\\u2069c\"}",
			   r, sizeof(r)) == TAP_SRV_STOP &&
		   !strcmp(r, "a???b?????????c"));
	/* their neighbours stay: NBSP, ZWJ, U+2027, U+202F, U+2065, U+206A */
	assert(srv("{\"type\":\"stop\",\"reason\":\"\\u00a0\\u200d\\u2027\\u202f\"}", r, sizeof(r)) == TAP_SRV_STOP &&
		   !strcmp(r, "\xc2\xa0\xe2\x80\x8d\xe2\x80\xa7\xe2\x80\xaf"));
	assert(srv("{\"type\":\"stop\",\"reason\":\"\\u2065\\u206a\"}", r, sizeof(r)) == TAP_SRV_STOP &&
		   !strcmp(r, "\xe2\x81\xa5\xe2\x81\xaa"));
	/* a replaced character takes one byte, so more of the reason fits */
	assert(srv("{\"type\":\"stop\",\"reason\":\"\\u202e\\u202eab\"}", r, 4) == TAP_SRV_STOP && !strcmp(r, "??a"));

	assert(srv("", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("null", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("[]", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("\"stop\"", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{}", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"type\":1}", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"Type\":\"stop\"}", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"type\":\"stop\",\"reason\":1}", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"type\":\"stop\",\"reason\":null}", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"type\":\"x\",\"type\":\"stop\"}", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"type\":\"stop\",\"reason\":\"a\",\"reason\":\"b\"}", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"type\":\"stop\"}x", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"type\":\"stop\\u0000x\"}", r, sizeof(r)) == TAP_SRV_INVALID);
	assert(srv("{\"type\":\"stop\",\"reason\":\"\xff\"}", r, sizeof(r)) == TAP_SRV_INVALID);
	/* an escaped backslash followed by u0000 is plain text */
	assert(srv("{\"type\":\"a\\\\u0000\"}", r, sizeof(r)) == TAP_SRV_OTHER);
	/* brackets inside strings do not count as nesting */
	assert(srv("{\"type\":\"[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[\\\"{\"}", r, sizeof(r)) == TAP_SRV_OTHER);

	/* A limit of FreeSWITCH's cJSON 1.7.12, stated in docs/PROTOCOL.md: it reads at most 63 characters
	 * of a number, and what is left over makes the message invalid, even in a member that is ignored.
	 * Newer releases read the whole number. */
	for (i = 63; i <= 64; i++) {
		int cut = i > 63 && CJSON_VERSION_MAJOR == 1 && CJSON_VERSION_MINOR == 7 && CJSON_VERSION_PATCH <= 12;

		(void)snprintf(deep, sizeof(deep), "{\"type\":\"x\",\"n\":1%0*d}", (int)i - 1, 0);
		assert(srv(deep, r, sizeof(r)) == (cut ? TAP_SRV_INVALID : TAP_SRV_OTHER));
	}

	/* nesting is capped: the parser is recursive and runs on a service thread */
	i = (size_t)snprintf(deep, sizeof(deep), "{\"type\":\"x\",\"a\":");
	memset(deep + i, '[', 40);
	memset(deep + i + 40, ']', 40);
	deep[i + 80] = '}';
	deep[i + 81] = '\0';
	assert(srv(deep, r, sizeof(r)) == TAP_SRV_INVALID);

	assert(tap_srv_parse("{\"type\":\"stop\"}", 15, 14, r, sizeof(r)) == TAP_SRV_INVALID);
	assert(tap_srv_parse("{\"type\":\"stop\"}", 15, 15, r, sizeof(r)) == TAP_SRV_STOP);
	assert(tap_srv_parse("{\"type\":\"stop\"}\0", 16, 100, r, sizeof(r)) == TAP_SRV_INVALID);
	assert(tap_srv_parse(NULL, 0, 100, r, sizeof(r)) == TAP_SRV_INVALID);
}

int main(void)
{
	test_header();
	test_start();
	test_event_stop();
	test_server();
	puts("proto tests passed");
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
