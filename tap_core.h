/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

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
#define TAP_CONNECTS_PER_MIN 20
/* A connection that stays open this long ends the outage: a receiver that accepts and drops at once does not. */
#define TAP_STABLE_MS 10000
/* max-taps bounds the service thread's array of tap pointers. */
#define TAP_MAX_TAPS_LIMIT 10000
#define TAP_PATH_MAX 1024
#define TAP_NUM_MAX 16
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
	char give_up_ms[TAP_NUM_MAX], give_up_on_permanent_error[TAP_NUM_MAX];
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
	int reconnect_min_ms, reconnect_max_ms, give_up_ms, max_taps, max_message_bytes;
	int give_up_on_permanent_error; /* a 401, a 403 or a bad server certificate ends the tap at the first attempt */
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

/* 1 for an error a retry cannot cure: the receiver answered 401 or 403 to the upgrade, or the server certificate
 * failed its checks. lws_error is the text given to LWS_CALLBACK_CLIENT_CONNECTION_ERROR, http_status the
 * handshake's HTTP status (0 if none): a 403 shares its text with a 404 or a 5xx. Not permanent: a refused
 * subprotocol, other statuses, a peer that rejects our certificate, DNS and network errors. */
int tap_fail_permanent(const char *lws_error, unsigned http_status);

/* 1 when the receiver has been unreachable since down_since_ms for give_up_ms or more. 0 when down_since_ms is 0
 * (reachable). give_up_ms is always set: conf and options allow no value below 1000. */
int tap_give_up(uint64_t down_since_ms, uint64_t now_ms, int give_up_ms);

/* 1 when a connection opened at open_since_ms has stayed open for TAP_STABLE_MS by now_ms. */
int tap_stable(uint64_t open_since_ms, uint64_t now_ms);

/* Start of the outage after an open connection ended at lost_ms: the old down_since_ms (0: none) when the
 * connection was open less than TAP_STABLE_MS, else lost_ms. */
uint64_t tap_outage_start(uint64_t down_since_ms, uint64_t open_since_ms, uint64_t lost_ms);

/* 1 when a tap with start number mine may write the channel variables. current is the number the last writer left
 * (NULL: none, or not a number). A tap never writes over a newer one of its name, running or not. */
int tap_gen_current(const char *current, uint64_t mine);

typedef struct {
	uint64_t start_ms;
	unsigned count;
} tap_window_t;

/* Earliest time at or after now_ms for one more connect, at most cap per minute. Counts it only if now. */
uint64_t tap_window_admit(tap_window_t *w, uint64_t now_ms, unsigned cap);

/* At most per_sec calls in each second that starts at the first one: 1 allowed, 0 refused. Counts it. */
int tap_rate_allow(tap_window_t *w, uint64_t now_ms, unsigned per_sec);

/* xorshift64*; any seed, 0 is replaced. For jitter only, never for secrets. */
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

#define TAP_EVENTS_MAX 64 /* client events waiting to be sent */

typedef enum {
	TAP_EV_PAUSE,
	TAP_EV_RESUME,
	TAP_EV_DTMF,
	TAP_EV_HOLD,
	TAP_EV_UNHOLD,
	TAP_EV_MUTE,
	TAP_EV_UNMUTE
} tap_ev_kind_t;

typedef struct {
	tap_ev_kind_t kind;
	uint64_t ts_ms;
	char digit;
	uint32_t duration_ms;
} tap_ev_t;

/* Appends ev to the ring q of TAP_EVENTS_MAX. When full, only a pause, resume, mute or unmute gets in, by
 * evicting. 0 if ev was dropped. Adds the number of events lost, ev or evicted, to *dropped. */
int tap_ev_push(tap_ev_t *q, size_t head, size_t *count, tap_ev_t ev, unsigned *dropped);

/* Whether a call is muted or held by a conference after one conference::maintenance event: 1 or 0. Any event
 * that says Speak false or Hold true mutes. Only unmute-member, unhold-member, add-member and del-member
 * unmute. *last_seq holds the Event-Sequence of the last event that set the state; older ones are ignored,
 * as event threads can deliver them out of order. */
int tap_mute_next(int muted, uint64_t *last_seq, const char *action, const char *speak, const char *hold, uint64_t seq);

/* Whether mod_conference's json_list text shows member uuid muted or held: 1 or 0. -1 when it does not say:
 * not JSON (an -ERR reply), no such member, or no flags. */
int tap_conf_muted(const char *json, const char *uuid);

/* One frame of n samples per channel as the media bug read it, changed in place: silences the tapped leg's own
 * (caller) audio while muted. TAP_MIX_MIXED takes interleaved caller, agent pairs and mixes them to one
 * channel. Returns the channels left. */
int tap_pcm_own(int16_t *pcm, size_t n, tap_mix_t mix, int muted);
#endif
