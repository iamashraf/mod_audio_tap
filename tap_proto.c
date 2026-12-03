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
 * tap_proto.c -- audio-tap.v1 messages and binary header
 *
 */

#include "tap_proto.h"
#include "tap_text.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

_Static_assert(TAP_HDR_LEN == 1 + 1 + 2 + 4 + 8, "version, flags, reserved, seq, ts_ms");

static void put_be(uint8_t *p, uint64_t v, int n)
{
	while (n--) {
		p[n] = (uint8_t)v;
		v >>= 8;
	}
}

static uint64_t get_be(const uint8_t *p, int n)
{
	uint64_t v = 0;
	int i;

	for (i = 0; i < n; i++) { v = (v << 8) | p[i]; }
	return v;
}

void tap_hdr_encode(uint8_t out[TAP_HDR_LEN], const tap_hdr_t *h)
{
	out[0] = h->version;
	out[1] = h->flags;
	out[2] = out[3] = 0;
	put_be(out + 4, h->seq, 4);
	put_be(out + 8, h->ts_ms, 8);
}

int tap_hdr_decode(const uint8_t *in, size_t len, tap_hdr_t *h)
{
	if (len < TAP_HDR_LEN || in[0] != TAP_PROTO_VERSION || (in[1] & ~TAP_FLAG_GAP) || in[2] || in[3]) { return -1; }
	h->version = in[0];
	h->flags = in[1];
	h->seq = (uint32_t)get_be(in + 4, 4);
	h->ts_ms = get_be(in + 8, 8);
	return 0;
}

/* Adds in as a JSON string. SIP fields are not always UTF-8, and one bad byte in a text frame makes
 * the receiver close the connection, so each bad byte becomes U+FFFD. NULL is sent as "". */
static int add_text(cJSON *obj, const char *key, const char *in)
{
	size_t len = in ? strlen(in) : 0, i = 0, o = 0;
	char *out;
	int ok;

	if (len > (SIZE_MAX - 1) / 3) { return 0; }
	out = malloc(len * 3 + 1);
	if (!out) { return 0; }
	while (i < len) {
		size_t n = tap_utf8_len(in + i, len - i);

		if (n) {
			memcpy(out + o, in + i, n);
			o += n;
			i += n;
		} else {
			memcpy(out + o, "\xef\xbf\xbd", 3);
			o += 3;
			i++;
		}
	}
	out[o] = '\0';
	ok = cJSON_AddStringToObject(obj, key, out) != NULL;
	free(out);
	return ok;
}

/* cJSON keeps numbers as doubles, which round above 2^53, so write the digits ourselves. */
static int add_u64(cJSON *obj, const char *key, uint64_t v)
{
	char num[21]; /* UINT64_MAX has 20 digits */

	(void)snprintf(num, sizeof(num), "%" PRIu64, v);
	return cJSON_AddRawToObject(obj, key, num) != NULL;
}

static cJSON *new_msg(const char *type)
{
	cJSON *m = cJSON_CreateObject();

	if (m && !cJSON_AddStringToObject(m, "type", type)) {
		cJSON_Delete(m);
		return NULL;
	}
	return m;
}

static char *finish(cJSON *m, int ok)
{
	char *out = ok ? cJSON_PrintUnformatted(m) : NULL;

	cJSON_Delete(m);
	return out;
}

char *tap_msg_start(const tap_start_t *s)
{
	cJSON *m, *format, *layout, *meta;
	int i, ok;

	if (!s || s->rate <= 0 || s->channels < 1 || s->channels > 2) { return NULL; }
	m = new_msg("start");
	if (!m) { return NULL; }
	ok = cJSON_AddNumberToObject(m, "version", TAP_PROTO_VERSION) && add_text(m, "tap", s->tap) &&
		 add_text(m, "call_uuid", s->call_uuid) && add_text(m, "sip_call_id", s->sip_call_id) &&
		 add_text(m, "caller", s->caller) && add_text(m, "callee", s->callee) &&
		 add_text(m, "started_at", s->started_at);

	ok = ok && (format = cJSON_AddObjectToObject(m, "format")) && cJSON_AddStringToObject(format, "encoding", "L16") &&
		 cJSON_AddNumberToObject(format, "rate", s->rate) && cJSON_AddNumberToObject(format, "channels", s->channels) &&
		 (layout = cJSON_AddArrayToObject(format, "layout")) && cJSON_AddNumberToObject(format, "frame_ms", 20);
	for (i = 0; ok && i < s->channels; i++) {
		cJSON *name = s->layout[i] ? cJSON_CreateString(s->layout[i]) : NULL;

		if (name) { cJSON_AddItemToArray(layout, name); }
		ok = name != NULL;
	}

	ok = ok && cJSON_AddBoolToObject(m, "resumed", s->resumed != 0) &&
		 (s->last_seq < 0 ? cJSON_AddNullToObject(m, "last_seq") != NULL
						  : add_u64(m, "last_seq", (uint64_t)s->last_seq));
	if (ok) {
		const char *json = s->metadata_json && *s->metadata_json ? s->metadata_json : "{}";

		meta = tap_json_object(json, strlen(json));
		if (meta) { cJSON_AddItemToObject(m, "metadata", meta); }
		/* Older cJSON returns nothing from the add, and drops the item when it cannot copy the key. */
		ok = meta && cJSON_GetObjectItemCaseSensitive(m, "metadata") == meta;
		if (meta && !ok) { cJSON_Delete(meta); }
	}
	return finish(m, ok);
}

char *tap_msg_event(const char *event, uint64_t ts_ms, const char *extra_json)
{
	cJSON *m, *extra = NULL;
	int ok;

	if (!event) { return NULL; }
	m = new_msg("event");
	if (!m) { return NULL; }
	ok = add_text(m, "event", event) && add_u64(m, "ts_ms", ts_ms);
	if (ok && extra_json && *extra_json) {
		extra = tap_json_object(extra_json, strlen(extra_json));
		ok = extra != NULL;
		while (ok && extra->child) {
			cJSON *item;

			if (cJSON_GetObjectItemCaseSensitive(m, extra->child->string)) {
				ok = 0;
				break;
			}
			item = cJSON_DetachItemViaPointer(extra, extra->child);
			/* The item already has its key. Appending it as it is cannot fail, adding by key allocates. */
			cJSON_AddItemToArray(m, item);
		}
		cJSON_Delete(extra);
	}
	return finish(m, ok);
}

char *tap_msg_stop(const char *reason, uint64_t frames_sent, uint64_t frames_dropped)
{
	cJSON *m = new_msg("stop");

	if (!m) { return NULL; }
	return finish(m, add_text(m, "reason", reason) && add_u64(m, "frames_sent", frames_sent) &&
						 add_u64(m, "frames_dropped", frames_dropped));
}

/* Controls (C0, DEL, C1), line separators and bidi controls, any of which can change how a log line
 * reads. c is one valid UTF-8 character of n bytes. */
static int unsafe_in_logs(const char *c, size_t n)
{
	const unsigned char *p = (const unsigned char *)c;
	uint32_t v = n == 1 ? p[0] : p[0] & (0x7fU >> n);
	size_t i;

	for (i = 1; i < n; i++) { v = (v << 6) | (p[i] & 0x3f); }
	return v < 0x20 || (v >= 0x7f && v <= 0x9f) || v == 0x061c || v == 0x200e || v == 0x200f ||
		   (v >= 0x2028 && v <= 0x202e) || (v >= 0x2066 && v <= 0x2069);
}

/* The reason reaches logs and events: replace what is unsafe there, and cut only between characters. */
static void copy_reason(char *out, size_t outlen, const char *in)
{
	size_t len = strlen(in), i = 0, o = 0;

	while (i < len) {
		size_t n = tap_utf8_len(in + i, len - i), put;
		int unsafe;

		if (n == 0) { break; }
		unsafe = unsafe_in_logs(in + i, n);
		put = unsafe ? 1 : n;
		if (o + put >= outlen) { break; }
		if (unsafe) {
			out[o] = '?';
		} else {
			memcpy(out + o, in + i, n);
		}
		o += put;
		i += n;
	}
	if (outlen) { out[o] = '\0'; }
}

tap_srv_t tap_srv_parse(const char *in, size_t len, size_t max_len, char *reason, size_t reason_len)
{
	const cJSON *item, *type = NULL, *why = NULL;
	tap_srv_t result = TAP_SRV_INVALID;
	cJSON *obj;
	char *text;

	if (reason_len) { reason[0] = '\0'; }
	if (!in || len > max_len || len == SIZE_MAX) { return TAP_SRV_INVALID; }
	text = malloc(len + 1);
	if (!text) { return TAP_SRV_INVALID; }
	memcpy(text, in, len);
	text[len] = '\0';
	obj = tap_json_object(text, len);
	free(text);
	if (!obj) { return TAP_SRV_INVALID; }
	/* By hand: cJSON_GetObjectItem ignores case, and a repeated key is ambiguous. */
	cJSON_ArrayForEach(item, obj)
	{
		const cJSON **slot = !strcmp(item->string, "type") ? &type : !strcmp(item->string, "reason") ? &why : NULL;

		if (slot) {
			if (*slot) { goto done; }
			*slot = item;
		}
	}
	if (!type || !cJSON_IsString(type)) { goto done; }
	if (strcmp(type->valuestring, "stop") != 0) {
		result = TAP_SRV_OTHER;
	} else if (!why || cJSON_IsString(why)) {
		if (why) { copy_reason(reason, reason_len, why->valuestring); }
		result = TAP_SRV_STOP;
	}
done:
	cJSON_Delete(obj);
	return result;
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
