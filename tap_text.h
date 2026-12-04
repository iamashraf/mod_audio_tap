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
 * tap_text.h -- UTF-8 and JSON checks shared by the parsers
 *
 */

/* Checks shared by the parsers in tap_proto.c and tap_options.c. Private, not part of the contract. */
#ifndef TAP_TEXT_H
#define TAP_TEXT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "tap_json.h"

/* cJSON recurses once per level and allows 1000 by default, too deep for a small thread stack.
 * No message or option here needs more than a few levels. */
#define TAP_JSON_DEPTH_MAX 32
_Static_assert(TAP_JSON_DEPTH_MAX < CJSON_NESTING_LIMIT, "our cap must be the one that applies");

/* Length of the valid UTF-8 sequence at s (RFC 3629), or 0. */
static inline size_t tap_utf8_len(const char *s, size_t n)
{
	const unsigned char *p = (const unsigned char *)s;
	size_t len, i;
	uint32_t c, min;

	if (n == 0) { return 0; }
	if (p[0] < 0x80) { return 1; }
	if ((p[0] & 0xe0) == 0xc0) {
		len = 2, c = p[0] & 0x1f, min = 0x80;
	} else if ((p[0] & 0xf0) == 0xe0) {
		len = 3, c = p[0] & 0x0f, min = 0x800;
	} else if ((p[0] & 0xf8) == 0xf0) {
		len = 4, c = p[0] & 0x07, min = 0x10000;
	} else {
		return 0;
	}
	if (len > n) { return 0; }
	for (i = 1; i < len; i++) {
		if ((p[i] & 0xc0) != 0x80) { return 0; }
		c = (c << 6) | (p[i] & 0x3f);
	}
	if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) { return 0; }
	return len;
}

/* A strict RFC 8259 check that allocates nothing, run before cJSON sees the text. cJSON frees what it
 * built without wiping when it refuses text, and the text may hold a token. This check is stricter than
 * cJSON (control characters in strings, lone surrogates, \u0000, numbers over 63 characters, depth), so
 * cJSON parses whatever passes it, unless memory runs out. Recursion is bounded by TAP_JSON_DEPTH_MAX. */
typedef struct {
	const char *p, *end;
} tap_jscan_t;

static inline void tap_js_ws(tap_jscan_t *s)
{
	while (s->p < s->end && (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r')) { s->p++; }
}

static inline int tap_js_hex4(const char *p, unsigned *u)
{
	int i;

	*u = 0;
	for (i = 0; i < 4; i++) {
		char c = p[i];

		*u <<= 4;
		if (c >= '0' && c <= '9') {
			*u |= (unsigned)(c - '0');
		} else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') {
			*u |= (unsigned)((c | 0x20) - 'a' + 10);
		} else {
			return 0;
		}
	}
	return 1;
}

static inline int tap_js_string(tap_jscan_t *s)
{
	s->p++; /* the opening quote */
	while (s->p < s->end) {
		unsigned char c = (unsigned char)*s->p;
		unsigned u, lo;

		if (c == '"') {
			s->p++;
			return 1;
		}
		if (c < 0x20) { return 0; }
		if (c != '\\') {
			size_t n = tap_utf8_len(s->p, (size_t)(s->end - s->p));

			if (!n) { return 0; }
			s->p += n;
			continue;
		}
		if (s->end - s->p < 2) { return 0; }
		c = (unsigned char)s->p[1];
		if (c && strchr("\"\\/bfnrt", c)) {
			s->p += 2;
			continue;
		}
		/* \u0000 would cut the string in cJSON; a surrogate must come as a high and low pair */
		if (c != 'u' || s->end - s->p < 6 || !tap_js_hex4(s->p + 2, &u) || !u || (u >= 0xdc00 && u <= 0xdfff)) {
			return 0;
		}
		s->p += 6;
		if (u >= 0xd800 && u <= 0xdbff) {
			if (s->end - s->p < 6 || s->p[0] != '\\' || s->p[1] != 'u' || !tap_js_hex4(s->p + 2, &lo) || lo < 0xdc00 ||
				lo > 0xdfff) {
				return 0;
			}
			s->p += 6;
		}
	}
	return 0;
}

static inline int tap_js_digits(tap_jscan_t *s)
{
	const char *b = s->p;

	while (s->p < s->end && *s->p >= '0' && *s->p <= '9') { s->p++; }
	return s->p > b;
}

static inline int tap_js_number(tap_jscan_t *s)
{
	const char *b = s->p;

	if (s->p < s->end && *s->p == '-') { s->p++; }
	if (s->p < s->end && *s->p == '0') {
		s->p++;
	} else if (!(s->p < s->end && *s->p >= '1' && *s->p <= '9') || !tap_js_digits(s)) {
		return 0;
	}
	if (s->p < s->end && *s->p == '.') {
		s->p++;
		if (!tap_js_digits(s)) { return 0; }
	}
	if (s->p < s->end && (*s->p == 'e' || *s->p == 'E')) {
		s->p++;
		if (s->p < s->end && (*s->p == '+' || *s->p == '-')) { s->p++; }
		if (!tap_js_digits(s)) { return 0; }
	}
	/* FreeSWITCH's cJSON 1.7.12 reads at most 63 characters of a number */
	return s->p - b <= 63;
}

static inline int tap_js_word(tap_jscan_t *s, const char *w)
{
	size_t n = strlen(w);

	if ((size_t)(s->end - s->p) < n || memcmp(s->p, w, n) != 0) { return 0; }
	s->p += n;
	return 1;
}

static inline int tap_js_value(tap_jscan_t *s, int depth)
{
	char close;

	tap_js_ws(s);
	if (s->p >= s->end) { return 0; }
	switch (*s->p) {
	case '"':
		return tap_js_string(s);
	case 't':
		return tap_js_word(s, "true");
	case 'f':
		return tap_js_word(s, "false");
	case 'n':
		return tap_js_word(s, "null");
	case '{':
	case '[':
		break;
	default:
		return tap_js_number(s);
	}
	if (depth >= TAP_JSON_DEPTH_MAX) { return 0; }
	close = *s->p == '{' ? '}' : ']';
	s->p++;
	tap_js_ws(s);
	if (s->p < s->end && *s->p == close) {
		s->p++;
		return 1;
	}
	for (;;) {
		if (close == '}') {
			tap_js_ws(s);
			if (s->p >= s->end || *s->p != '"' || !tap_js_string(s)) { return 0; }
			tap_js_ws(s);
			if (s->p >= s->end || *s->p != ':') { return 0; }
			s->p++;
		}
		if (!tap_js_value(s, depth + 1)) { return 0; }
		tap_js_ws(s);
		if (s->p >= s->end) { return 0; }
		if (*s->p == close) {
			s->p++;
			return 1;
		}
		if (*s->p != ',') { return 0; }
		s->p++;
	}
}

/* 1 if json (len bytes, no NUL inside) is one JSON object that cJSON will parse, by tap_js_value. */
static inline int tap_json_object_ok(const char *json, size_t len)
{
	tap_jscan_t s = {json, json + len};

	if (memchr(json, '\0', len)) { return 0; }
	tap_js_ws(&s);
	if (s.p >= s.end || *s.p != '{' || !tap_js_value(&s, 0)) { return 0; }
	tap_js_ws(&s);
	return s.p == s.end;
}

/* Parses text that must be one JSON object. json[len] must be NUL. Refuses what tap_json_object_ok
 * refuses, before cJSON allocates anything. */
static inline cJSON *tap_json_object(const char *json, size_t len)
{
	cJSON *obj;

	if (!tap_json_object_ok(json, len)) { return NULL; }
	obj = cJSON_ParseWithOpts(json, NULL, 1);
	if (obj && !cJSON_IsObject(obj)) {
		/* cannot happen after the check */
		cJSON_Delete(obj);
		return NULL;
	}
	return obj;
}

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
