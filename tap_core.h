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
 * tap_core.h -- config, retry, time and message decisions
 *
 */

/* Decisions the module makes, kept apart from FreeSWITCH and libwebsockets so they can be tested.
 *
 * Threads: no state of its own. A tap_window_t, tap_rx_t or random state belongs to one tap and is
 * used by one thread at a time (the lws service thread).
 * Memory: tap_rx_t owns its buffer until tap_rx_free. Nothing else allocates. */
#ifndef TAP_CORE_H
#define TAP_CORE_H
#include <stddef.h>
#include <stdint.h>

#include "tap_options.h"

#define TAP_FRAME_MS 20
/* A server that accepts and then drops at once would otherwise see a connect every reconnect-min-ms. */
#define TAP_CONNECTS_PER_MIN 20
/* Upper bound for max-taps: the service thread keeps a pointer per tap for its walk. */
#define TAP_MAX_TAPS_LIMIT 10000
#define TAP_PATH_MAX 1024
/* Room for every value plus one byte: a value that fills the buffer may have been cut by the reader. */
#define TAP_NUM_MAX 16
/* HTTP Basic user:password from the config. Its base64 stays below the bearer the handshake has room for. */
#define TAP_CRED_MAX 1024

typedef struct {
	char default_url[TAP_URL_MAX + 2];
	char default_subprotocol[TAP_NUM_MAX * 2];
	char allow_insecure[TAP_NUM_MAX], tls_verify[TAP_NUM_MAX];
	char tls_ca_file[TAP_PATH_MAX + 2], tls_client_cert[TAP_PATH_MAX + 2], tls_client_key[TAP_PATH_MAX + 2];
	char auth_bearer[TAP_BEARER_MAX + 2], cred[TAP_CRED_MAX + 2], auth_scheme[TAP_NUM_MAX];
	char auth_bearer_file[TAP_PATH_MAX + 2], cred_file[TAP_PATH_MAX + 2]; /* read into the two above */
	char connect_timeout_ms[TAP_NUM_MAX], ping_interval_s[TAP_NUM_MAX], ping_timeout_s[TAP_NUM_MAX];
	char buffer_seconds[TAP_NUM_MAX], reconnect_min_ms[TAP_NUM_MAX], reconnect_max_ms[TAP_NUM_MAX];
	char max_taps[TAP_NUM_MAX], max_message_bytes[TAP_NUM_MAX];
} tap_conf_raw_t;

typedef struct {
	char default_url[TAP_URL_MAX + 1]; /* empty: start needs a URL. Not checked here: see tap_url_parse */
	tap_sub_t default_subprotocol;
	int allow_insecure;
	char tls_ca_file[TAP_PATH_MAX + 1]; /* empty: the system store */
	char tls_client_cert[TAP_PATH_MAX + 1], tls_client_key[TAP_PATH_MAX + 1];
	char auth_bearer[TAP_BEARER_MAX + 1]; /* secret */
	char cred[TAP_CRED_MAX + 1];		  /* secret: user:password for HTTP Basic */
	int connect_timeout_ms, ping_interval_s, ping_timeout_s, buffer_seconds;
	int reconnect_min_ms, reconnect_max_ms, max_taps, max_message_bytes;
} tap_conf_t;

/* Empty values take their defaults. Any value out of range, any unknown word, and tls-verify other than
 * true fail with a reason that never quotes a value. 0 or -1. */
int tap_conf_parse(const tap_conf_raw_t *raw, tap_conf_t *out, char *err, size_t errlen);

/* Reads a secret file from fd into buf: the whole file, less one trailing newline, NUL terminated. Text that
 * fills size - 1 bytes counts as too long, so buf can be a raw field and tap_conf_parse still sees a cut
 * value. 0, or -1 with *why ("is too long", "is empty", ...) and buf wiped. Never quotes the content. */
int tap_secret_read(int fd, char *buf, size_t size, const char **why);

/* REFUSED: the server or its certificate said no, so a retry soon cannot succeed. */
typedef enum { TAP_FAIL_NETWORK, TAP_FAIL_REFUSED } tap_fail_t;

/* Classifies the error text that libwebsockets gives LWS_CALLBACK_CLIENT_CONNECTION_ERROR. */
tap_fail_t tap_fail_class(const char *lws_error);
/* Delay before the next connect. failures counts the failed attempts in a row (>= 1). Exponential from
 * min_ms up to max_ms, REFUSED always at max_ms, with the upper half jittered by rnd. */
uint32_t tap_backoff_ms(unsigned failures, tap_fail_t cls, uint32_t min_ms, uint32_t max_ms, uint32_t rnd);

typedef struct {
	uint64_t start_ms;
	unsigned count;
} tap_window_t;

/* Earliest time at or after now_ms for one more connect, at most cap per minute. Counts the connect. */
uint64_t tap_window_admit(tap_window_t *w, uint64_t now_ms, unsigned cap);

/* At most per_sec calls in each second that starts at the first one: 1 allowed, 0 refused. Counts it. */
int tap_rate_allow(tap_window_t *w, uint64_t now_ms, unsigned per_sec);

/* xorshift64*. Seed with any value; 0 is replaced. For jitter only, never for secrets. */
uint32_t tap_rand(uint64_t *state);

/* UTC "2026-12-02T10:00:00.123456Z". 0 or -1. */
int tap_rfc3339(int64_t unix_us, char *out, size_t len);

/* Channels and layout names for a mix. layout gets 1 or 2 entries. */
int tap_mix_layout(tap_mix_t mix, const char *layout[2]);
/* Bytes in one 20 ms frame. */
size_t tap_frame_bytes(int rate, int channels);
/* A digit the protocol allows in a dtmf event. */
int tap_dtmf_digit_ok(char c);

/* One server message reassembled from WebSocket fragments, refused whole when over max. */
typedef struct {
	char *buf; /* max + 1 bytes once used; buf[len] is NUL */
	size_t len, max;
	int refused; /* TAP_RX_TOO_BIG or TAP_RX_NOMEM while the rest of a refused message arrives */
	int done;	 /* buf holds a whole message; the next fragment starts a new one */
} tap_rx_t;

enum { TAP_RX_MORE = 0, TAP_RX_DONE = 1, TAP_RX_TOO_BIG = -1, TAP_RX_NOMEM = -2 };

void tap_rx_init(tap_rx_t *rx, size_t max);
/* Returns TAP_RX_DONE with the whole message in buf/len after the final fragment, TAP_RX_TOO_BIG at the
 * final fragment of a message over max, TAP_RX_NOMEM at the final fragment when no buffer could be had,
 * and TAP_RX_MORE otherwise. Each result other than MORE starts the next message empty. */
int tap_rx_add(tap_rx_t *rx, const void *data, size_t n, int final);
void tap_rx_free(tap_rx_t *rx);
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
