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
 * tap_options.h -- start options and URL validation
 *
 */

/* Validation of start options, URLs and headers. No FreeSWITCH dependency.
 *
 * Threads: no state of its own. A tap_options_t must not be read while another thread parses into
 * it or frees it. These allocate or do string work, so keep them off media threads.
 * Memory: tap_options_t owns metadata_json until tap_options_free. */
#ifndef TAP_OPTIONS_H
#define TAP_OPTIONS_H
#include <stddef.h>

#define TAP_URL_MAX 2048
#define TAP_NAME_MAX 64 /* [A-Za-z0-9_.-] */
#define TAP_HEADERS_MAX 16
#define TAP_HNAME_MAX 64
#define TAP_HVALUE_MAX 1024
#define TAP_BEARER_MAX 4096
#define TAP_OPTIONS_MAX 16384

typedef enum { TAP_MIX_STEREO, TAP_MIX_MONO_CALLER, TAP_MIX_MONO_AGENT, TAP_MIX_MIXED } tap_mix_t;
typedef enum { TAP_SUB_V1, TAP_SUB_DRACHTIO } tap_sub_t;

typedef struct {
	char name[TAP_HNAME_MAX + 1];
	char value[TAP_HVALUE_MAX + 1];
} tap_header_t;

typedef struct {
	char name[TAP_NAME_MAX + 1]; /* "default" */
	int rate;					 /* 8000|16000|24000|48000, default 16000 */
	tap_mix_t mix;
	tap_sub_t subprotocol;
	int subprotocol_set; /* 0: caller applies the config default */
	char *metadata_json; /* object, "{}" by default; owned */
	tap_header_t headers[TAP_HEADERS_MAX];
	size_t header_count;
	char bearer[TAP_BEARER_MAX + 1]; /* secret; empty if unset */
} tap_options_t;

/* json may be NULL/empty (defaults). Unknown fields, wrong types and out-of-range values fail.
 * Header names that collide with Host, Authorization, Upgrade, Connection, Content-Length,
 * Transfer-Encoding, Origin, TE, Expect or Sec-WebSocket-* fail, in any case. So do duplicate keys
 * at any depth. 0 on success; -1 with a reason in err (never containing secret values). */
/* out is overwritten, not freed first: free a used one before parsing into it again. */
int tap_options_parse(const char *json, tap_options_t *out, char *err, size_t errlen);
/* Frees owned memory and wipes secrets. Safe after a failed parse. */
void tap_options_free(tap_options_t *o);

typedef struct {
	int tls;
	char host[256];				/* an IPv6 address is stored without brackets */
	int port;					/* default 80/443 */
	char path[TAP_URL_MAX + 1]; /* includes query, default "/" */
} tap_url_t;

/* Strict ws:// or wss:// parse. Rejects userinfo, fragments, whitespace, control bytes. */
int tap_url_parse(const char *url, tap_url_t *out, char *err, size_t errlen);
/* 1 when both parse and have the same scheme, host (any case) and port (default or explicit); else 0.
 * Hosts are compared as written: 127.1 and 127.0.0.1, or two spellings of one IPv6 address, differ. */
int tap_url_same_origin(const char *a, const char *b);
/* Copy for logs and status: userinfo removed and query replaced by "?...". */
void tap_url_redact(const char *url, char *out, size_t outlen);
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
