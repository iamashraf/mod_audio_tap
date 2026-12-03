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
 * server_fuzz.c -- libFuzzer target for server messages and builders
 *
 */

/* Server message parser, plus the builders that take outside text. Run with `make fuzz`. */
#include "tap_json.h"
#include "tap_proto.h"
#include "tap_text.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

/* Anything a builder returns goes out as a text frame, so it must be JSON and UTF-8. */
static void check(char *msg)
{
	cJSON *j;
	size_t i, n, len;

	if (!msg) { return; }
	j = cJSON_Parse(msg);
	assert(cJSON_IsObject(j));
	cJSON_Delete(j);
	for (i = 0, len = strlen(msg); i < len; i += n) {
		n = tap_utf8_len(msg + i, len - i);
		assert(n);
	}
	free(msg);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len)
{
	size_t reason_len = len ? data[0] % 40 : 0;
	char *reason = malloc(reason_len ? reason_len : 1);
	char *text = malloc(len + 1);
	tap_start_t s = {0};

	assert(reason && text);
	if (tap_srv_parse((const char *)data, len, 65536, reason, reason_len) != TAP_SRV_INVALID) { assert(len > 0); }
	assert(!reason_len || strlen(reason) < reason_len);

	memcpy(text, data, len);
	text[len] = '\0';
	s.tap = s.call_uuid = s.sip_call_id = s.caller = s.callee = s.started_at = text;
	s.layout[0] = "caller";
	s.layout[1] = "agent";
	s.rate = 16000;
	s.channels = 2;
	s.last_seq = -1;
	check(tap_msg_start(&s));
	s.metadata_json = text;
	check(tap_msg_start(&s));
	check(tap_msg_event("dtmf", len, text));
	check(tap_msg_event(text, len, NULL));
	check(tap_msg_stop(text, len, 0));

	free(text);
	free(reason);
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
