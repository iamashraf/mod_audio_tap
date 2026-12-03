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

/* Parses text that must be one JSON object. json[len] must be NUL. Refuses broken UTF-8, embedded NUL,
 * the \u0000 escape (cJSON would silently cut the string there) and deep nesting. */
static inline cJSON *tap_json_object(const char *json, size_t len)
{
	size_t i = 0;
	int depth = 0, quoted = 0;
	cJSON *obj;

	if (memchr(json, '\0', len)) { return NULL; }
	while (i < len) {
		size_t n = tap_utf8_len(json + i, len - i);

		if (n == 0) { return NULL; }
		if (quoted) {
			if (json[i] == '\\') {
				if (len - i >= 6 && !memcmp(json + i + 1, "u0000", 5)) { return NULL; }
				/* skip the escaped byte, so an escaped quote does not end the string */
				n = 2;
			} else if (json[i] == '"') {
				quoted = 0;
			}
		} else if (json[i] == '"') {
			quoted = 1;
		} else if (json[i] == '{' || json[i] == '[') {
			if (++depth > TAP_JSON_DEPTH_MAX) { return NULL; }
		} else if (json[i] == '}' || json[i] == ']') {
			depth--;
		}
		i += n;
	}
	obj = cJSON_ParseWithOpts(json, NULL, 1);
	if (obj && !cJSON_IsObject(obj)) {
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
