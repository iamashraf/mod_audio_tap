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
 * options_fuzz.c -- libFuzzer target for options and URLs
 *
 */

/* Options JSON, URL parser and URL redaction. Run with `make fuzz`. */
#include "tap_options.h"
#include "tap_text.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len)
{
	char *in = malloc(len + 1), *out, err[64];
	size_t outlen = len ? data[len - 1] : 0, i;
	tap_options_t o;
	tap_url_t u;

	assert(in);
	memcpy(in, data, len);
	in[len] = '\0';

	/* what the strict check passes, cJSON parses: a refusal by cJSON would leave the text unwiped */
	if (tap_json_object_ok(in, len)) {
		cJSON *obj = cJSON_ParseWithOpts(in, NULL, 1);

		assert(cJSON_IsObject(obj));
		cJSON_Delete(obj);
	}
	if (tap_options_parse(in, &o, err, sizeof(err)) == 0) {
		assert(o.metadata_json && o.metadata_json[0] == '{' && o.header_count <= TAP_HEADERS_MAX);
		assert(o.rate == 8000 || o.rate == 16000 || o.rate == 24000 || o.rate == 48000);
		assert(o.name[0] && strlen(o.name) <= TAP_NAME_MAX);
		for (i = 0; i < o.header_count; i++) {
			assert(o.headers[i].name[0] && !strpbrk(o.headers[i].name, "\r\n:"));
			assert(!strpbrk(o.headers[i].value, "\r\n"));
		}
		assert(!strpbrk(o.bearer, "\r\n "));
	} else {
		assert(!o.metadata_json && !o.bearer[0] && !o.header_count);
	}
	tap_options_free(&o);

	if (tap_url_parse(in, &u, err, sizeof(err)) == 0) {
		assert(u.host[0] && u.path[0] == '/' && u.port > 0 && u.port <= 65535);
	}

	/* an exact allocation, so any overrun of the caller's size is caught */
	out = malloc(outlen ? outlen : 1);
	assert(out);
	tap_url_redact(in, out, outlen);
	assert(!outlen || strlen(out) < outlen);
	free(out);
	free(in);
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
