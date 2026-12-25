/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "tap_core.h"

#include "tap_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define MINUTE_MS 60000

/* Errors name the parameter, never quote a value. */
static int fail(char *err, size_t errlen, const char *why)
{
	if (err && errlen) { (void)snprintf(err, errlen, "%s", why); }
	return -1;
}

static int fits(const char *value, size_t size) { return strnlen(value, size) < size - 1; }

/* Decimal digits only, in lo..hi. Empty takes def. */
static int number(const char *value, size_t size, int def, long lo, long hi, int *out)
{
	long v = 0;
	size_t i;

	if (!fits(value, size)) { return -1; }
	if (!value[0]) {
		*out = def;
		return 0;
	}
	for (i = 0; value[i]; i++) {
		if (value[i] < '0' || value[i] > '9' || i >= 9) { return -1; }
		v = v * 10 + (value[i] - '0');
	}
	if (v < lo || v > hi) { return -1; }
	*out = (int)v;
	return 0;
}

static const char *const bool_yes[] = {"true", "yes", "on", "enabled", "active", "allow", "1"};
static const char *const bool_no[] = {"false", "no", "off", "disabled", "inactive", "deny", "0"};
_Static_assert(sizeof(bool_yes) == sizeof(bool_no), "one loop walks both");

static int boolean(const char *value, size_t size, int def, int *out)
{
	size_t i;

	if (!fits(value, size)) { return -1; }
	if (!value[0]) {
		*out = def;
		return 0;
	}
	for (i = 0; i < sizeof(bool_yes) / sizeof(*bool_yes); i++) {
		if (!strcasecmp(value, bool_yes[i])) {
			*out = 1;
			return 0;
		}
		if (!strcasecmp(value, bool_no[i])) {
			*out = 0;
			return 0;
		}
	}
	return -1;
}

static int text(const char *value, size_t size, char *out, size_t outlen)
{
	if (!fits(value, size) || strlen(value) >= outlen) { return -1; }
	(void)snprintf(out, outlen, "%s", value);
	return 0;
}

#define NUM(field, key, def, lo, hi)                                                                                   \
	(number(raw->field, sizeof(raw->field), def, lo, hi, &out->field) ? fail(err, errlen, "invalid " key) : 0)

static int conf_parse(const tap_conf_raw_t *raw, tap_conf_t *out, char *err, size_t errlen)
{
	int verify = 1;
	size_t i;

	memset(out, 0, sizeof(*out));
	if (err && errlen) { err[0] = '\0'; }
	if (text(raw->default_url, sizeof(raw->default_url), out->default_url, sizeof(out->default_url))) {
		return fail(err, errlen, "invalid default-url");
	}
	if (!raw->default_subprotocol[0] || !strcmp(raw->default_subprotocol, "audio-tap.v1")) {
		out->default_subprotocol = TAP_SUB_V1;
	} else if (!strcmp(raw->default_subprotocol, "audio.drachtio.org")) {
		out->default_subprotocol = TAP_SUB_DRACHTIO;
	} else {
		return fail(err, errlen, "default-subprotocol must be audio-tap.v1 or audio.drachtio.org");
	}
	if (boolean(raw->allow_insecure, sizeof(raw->allow_insecure), 0, &out->allow_insecure)) {
		return fail(err, errlen, "invalid allow-insecure");
	}
	/* Certificate and hostname checks are always on. */
	if (boolean(raw->tls_verify, sizeof(raw->tls_verify), 1, &verify) || !verify) {
		return fail(err, errlen, "tls-verify must be true");
	}
	if (text(raw->tls_ca_file, sizeof(raw->tls_ca_file), out->tls_ca_file, sizeof(out->tls_ca_file)) ||
		text(raw->tls_client_cert, sizeof(raw->tls_client_cert), out->tls_client_cert, sizeof(out->tls_client_cert)) ||
		text(raw->tls_client_key, sizeof(raw->tls_client_key), out->tls_client_key, sizeof(out->tls_client_key))) {
		return fail(err, errlen, "a tls file path is too long");
	}
	if (!out->tls_client_cert[0] != !out->tls_client_key[0]) {
		return fail(err, errlen, "ssl-cert-path and ssl-key-path go together");
	}
	if (text(raw->auth_bearer, sizeof(raw->auth_bearer), out->auth_bearer, sizeof(out->auth_bearer))) {
		return fail(err, errlen, "auth-bearer is too long");
	}
	for (i = 0; out->auth_bearer[i]; i++) {
		/* A token is header-safe: printable ASCII, no spaces. */
		if ((unsigned char)out->auth_bearer[i] < 0x21 || (unsigned char)out->auth_bearer[i] > 0x7e) {
			return fail(err, errlen, "auth-bearer has a character a header cannot carry");
		}
	}
	if (text(raw->cred, sizeof(raw->cred), out->cred, sizeof(out->cred))) {
		return fail(err, errlen, "cred is too long");
	}
	for (i = 0; out->cred[i]; i++) {
		if ((unsigned char)out->cred[i] < 0x20 || (unsigned char)out->cred[i] > 0x7e) {
			return fail(err, errlen, "cred must be printable ASCII");
		}
	}
	if (out->cred[0] && !strchr(out->cred, ':')) { return fail(err, errlen, "cred must be user:password"); }
	if (out->cred[0] == ':') { return fail(err, errlen, "cred needs a user before the colon"); }
	if (out->cred[0] && out->auth_bearer[0]) { return fail(err, errlen, "cred and auth-bearer cannot both be set"); }
	/* Config secrets only to default-url's origin, only over wss://. */
	if ((out->cred[0] || out->auth_bearer[0]) && !strncmp(out->default_url, "ws://", 5)) {
		return fail(err, errlen, "auth-bearer and cred are never sent over ws://: default-url must be wss://");
	}
	if (!fits(raw->auth_scheme, sizeof(raw->auth_scheme)) ||
		(raw->auth_scheme[0] && strcasecmp(raw->auth_scheme, "basic") != 0)) {
		return fail(err, errlen, "auth-scheme must be basic: digest, ntlm and gss are not supported");
	}
	if (NUM(connect_timeout_ms, "connect-timeout-ms", 3000, 100, 60000) ||
		NUM(ping_interval_s, "ping-interval-s", 15, 1, 3600) || NUM(ping_timeout_s, "ping-timeout-s", 30, 2, 7200) ||
		NUM(buffer_seconds, "buffer-seconds", 5, 1, 60) || NUM(reconnect_min_ms, "reconnect-min-ms", 250, 50, 60000) ||
		NUM(reconnect_max_ms, "reconnect-max-ms", 4000, 50, 600000) ||
		NUM(give_up_ms, "give-up-ms", 60000, 1000, 86400000) || NUM(max_taps, "max-taps", 200, 1, TAP_MAX_TAPS_LIMIT) ||
		NUM(max_message_bytes, "max-message-bytes", 65536, 256, 1048576)) {
		return -1;
	}
	if (out->ping_timeout_s <= out->ping_interval_s) {
		return fail(err, errlen, "ping-timeout-s must be above ping-interval-s");
	}
	if (boolean(raw->give_up_on_permanent_error, sizeof(raw->give_up_on_permanent_error), 1,
				&out->give_up_on_permanent_error)) {
		return fail(err, errlen, "invalid give-up-on-permanent-error");
	}
	if (out->reconnect_min_ms > out->reconnect_max_ms) {
		return fail(err, errlen, "reconnect-min-ms must not be above reconnect-max-ms");
	}
	return 0;
}

int tap_secret_read(int fd, char *buf, size_t size, const char **why)
{
	size_t n = 0;
	ssize_t got = 1;
	char extra;

	*why = NULL;
	while (n + 1 < size && (got = read(fd, buf + n, size - 1 - n)) > 0) { n += (size_t)got; }
	if (got < 0) {
		*why = "cannot be read";
	} else if (n + 1 == size && read(fd, &extra, 1) != 0) {
		*why = "is too long";
	} else {
		if (n && buf[n - 1] == '\n') { n--; }
		buf[n] = '\0';
		if (memchr(buf, '\0', n)) {
			*why = "holds a NUL byte";
		} else if (!n) {
			*why = "is empty";
		} else if (n + 1 == size) {
			*why = "is too long";
		}
	}
	if (*why) {
		explicit_bzero(buf, size);
		return -1;
	}
	return 0;
}

int tap_conf_parse(const tap_conf_raw_t *raw, tap_conf_t *out, char *err, size_t errlen)
{
	int rc = conf_parse(raw, out, err, errlen);

	/* Wipe secrets after a failed parse. */
	if (rc) { explicit_bzero(out, sizeof(*out)); }
	return rc;
}

tap_fail_t tap_fail_class(const char *e)
{
	if (!e) { return TAP_FAIL_NETWORK; }
	if (!strncmp(e, "HS: ", 4) || !strncmp(e, "tls: ", 5) || !strncmp(e, "server's cert", 13)) {
		return TAP_FAIL_REFUSED;
	}
	return TAP_FAIL_NETWORK;
}

/* Exact strings from libwebsockets (pinned LWS_COMMIT): lib/roles/ws/client-ws.c for the handshake,
 * lib/tls/openssl/openssl-client.c for the certificate. Anything else is not permanent. */
int tap_fail_permanent(const char *e, unsigned http_status)
{
	if (!e) { return 0; }
	if (!strcmp(e, "HS: ws upgrade unauthorized")) { return 1; } /* 401 */
	/* every other status shares this text: only the status tells a 403 from a 404 */
	if (!strcmp(e, "HS: ws upgrade response not 101")) { return http_status == 401 || http_status == 403; }
	/* lws_tls_client_confirm_peer_cert, after the handshake */
	if (!strncmp(e, "server's cert didn't look good", 30)) { return 1; }
	if (!strncmp(e, "tls: ", 5)) {
		/* SSL_connect failed. lws sets the verify callback's text (X509_verify_cert_error_string) when our check
		 * of the server's certificate failed. Else OpenSSL's own error string follows, which starts "error:". */
		return (e[5] && strncmp(e + 5, "error:", 6) != 0) || strstr(e, "certificate verify failed") != NULL;
	}
	return 0;
}

int tap_give_up(uint64_t down_since_ms, uint64_t now_ms, int give_up_ms)
{
	return down_since_ms && now_ms >= down_since_ms && now_ms - down_since_ms >= (uint64_t)give_up_ms;
}

int tap_stable(uint64_t open_since_ms, uint64_t now_ms)
{
	return now_ms >= open_since_ms && now_ms - open_since_ms >= TAP_STABLE_MS;
}

uint64_t tap_outage_start(uint64_t down_since_ms, uint64_t open_since_ms, uint64_t lost_ms)
{
	return down_since_ms && !tap_stable(open_since_ms, lost_ms) ? down_since_ms : lost_ms;
}

int tap_gen_current(const char *current, uint64_t mine)
{
	char *end;
	unsigned long long seen;

	if (!current || !*current) { return 1; }
	seen = strtoull(current, &end, 10);
	return *end || mine >= seen;
}

uint32_t tap_backoff_ms(unsigned failures, tap_fail_t cls, uint32_t min_ms, uint32_t max_ms, uint32_t rnd)
{
	uint64_t base = min_ms;

	if (cls == TAP_FAIL_REFUSED) {
		base = max_ms;
	} else {
		unsigned i;

		for (i = 1; i < failures && base < max_ms; i++) { base *= 2; }
		if (base > max_ms) { base = max_ms; }
	}
	return (uint32_t)(base / 2 + rnd % (base - base / 2 + 1));
}

uint64_t tap_window_admit(tap_window_t *w, uint64_t now_ms, unsigned cap)
{
	if (w->count == 0 || (now_ms >= w->start_ms && now_ms - w->start_ms >= MINUTE_MS)) {
		w->start_ms = now_ms;
		w->count = 1;
		return now_ms;
	}
	if (w->count < cap) {
		w->count++;
		return now_ms;
	}
	return w->start_ms + MINUTE_MS;
}

int tap_rate_allow(tap_window_t *w, uint64_t now_ms, unsigned per_sec)
{
	if (w->count == 0 || now_ms < w->start_ms || now_ms - w->start_ms >= 1000) {
		w->start_ms = now_ms;
		w->count = 0;
	}
	if (w->count >= per_sec) { return 0; }
	w->count++;
	return 1;
}

uint32_t tap_rand(uint64_t *state)
{
	uint64_t x = *state ? *state : 0x9e3779b97f4a7c15ULL;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	*state = x;
	return (uint32_t)((x * 0x2545f4914f6cdd1dULL) >> 32);
}

int tap_rfc3339(int64_t unix_us, char *out, size_t len)
{
	time_t secs;
	struct tm tm;
	int n;

	if (unix_us < 0) { return -1; }
	secs = (time_t)(unix_us / 1000000);
	if (!gmtime_r(&secs, &tm)) { return -1; }
	n = snprintf(out, len, "%04d-%02d-%02dT%02d:%02d:%02d.%06dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
				 tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(unix_us % 1000000));
	return n > 0 && (size_t)n < len ? 0 : -1;
}

int tap_mix_layout(tap_mix_t mix, const char *layout[2])
{
	layout[1] = NULL;
	switch (mix) {
	case TAP_MIX_STEREO:
		layout[0] = "caller";
		layout[1] = "agent";
		return 2;
	case TAP_MIX_MONO_CALLER:
		layout[0] = "caller";
		return 1;
	case TAP_MIX_MONO_AGENT:
		layout[0] = "agent";
		return 1;
	case TAP_MIX_MIXED:
	default:
		layout[0] = "mixed";
		return 1;
	}
}

size_t tap_frame_bytes(int rate, int channels)
{
	return rate > 0 && channels > 0 ? (size_t)rate / (1000 / TAP_FRAME_MS) * (size_t)channels * 2 : 0;
}

int tap_dtmf_digit_ok(char c) { return c && strchr("0123456789ABCD*#", c) != NULL; }

void tap_rx_init(tap_rx_t *rx, size_t max)
{
	memset(rx, 0, sizeof(*rx));
	rx->max = max;
}

int tap_rx_add(tap_rx_t *rx, const void *data, size_t n, int final)
{
	int result;

	if (rx->done) {
		rx->len = 0;
		rx->done = 0;
	}
	if (!rx->refused && !rx->buf) {
		rx->buf = malloc(rx->max + 1);
		if (!rx->buf) { rx->refused = TAP_RX_NOMEM; }
	}
	if (!rx->refused) {
		if (n > rx->max - rx->len) {
			rx->refused = TAP_RX_TOO_BIG;
		} else {
			memcpy(rx->buf + rx->len, data, n);
			rx->len += n;
			rx->buf[rx->len] = '\0';
		}
	}
	if (!final) { return TAP_RX_MORE; }
	result = rx->refused ? rx->refused : TAP_RX_DONE;
	rx->refused = 0;
	if (result == TAP_RX_DONE) {
		rx->done = 1;
	} else {
		rx->len = 0;
	}
	return result;
}

void tap_rx_free(tap_rx_t *rx)
{
	free(rx->buf);
	rx->buf = NULL;
	rx->len = 0;
}

/* Removes entries from a full ring: the oldest DTMF; else the two oldest hold or unhold; else the two oldest
 * mute or unmute; else the oldest pause or resume. Each pair alternates, so the receiver's state still ends
 * right, and a lone one stays. */
static void ev_evict(tap_ev_t *q, size_t head, size_t *count)
{
	const size_t none = *count;
	size_t dtmf = none, pr = none, hold[2] = {none, none}, mute[2] = {none, none};
	size_t skip, skip2 = none, i, kept = 0;

	for (i = 0; i < *count; i++) {
		tap_ev_kind_t k = q[(head + i) % TAP_EVENTS_MAX].kind;

		if (k == TAP_EV_DTMF) {
			if (dtmf == none) { dtmf = i; }
		} else if (k == TAP_EV_PAUSE || k == TAP_EV_RESUME) {
			if (pr == none) { pr = i; }
		} else {
			size_t *pair = k == TAP_EV_HOLD || k == TAP_EV_UNHOLD ? hold : mute;

			if (pair[0] == none) {
				pair[0] = i;
			} else if (pair[1] == none) {
				pair[1] = i;
			}
		}
	}
	if (dtmf < none) {
		skip = dtmf;
	} else if (hold[1] < none) {
		skip = hold[0];
		skip2 = hold[1];
	} else if (mute[1] < none) {
		skip = mute[0];
		skip2 = mute[1];
	} else {
		skip = pr;
	}
	for (i = 0; i < *count; i++) {
		if (i == skip || i == skip2) { continue; }
		q[(head + kept++) % TAP_EVENTS_MAX] = q[(head + i) % TAP_EVENTS_MAX];
	}
	*count = kept;
}

int tap_ev_push(tap_ev_t *q, size_t head, size_t *count, tap_ev_t ev, unsigned *dropped)
{
	if (*count == TAP_EVENTS_MAX) {
		if (ev.kind == TAP_EV_DTMF || ev.kind == TAP_EV_HOLD || ev.kind == TAP_EV_UNHOLD) {
			(*dropped)++;
			return 0;
		}
		ev_evict(q, head, count);
		*dropped += (unsigned)(TAP_EVENTS_MAX - *count);
	}
	q[(head + *count) % TAP_EVENTS_MAX] = ev;
	(*count)++;
	return 1;
}

int tap_mute_next(int muted, uint64_t *last_seq, const char *action, const char *speak, const char *hold, uint64_t seq)
{
	int next, left;

	if (!action || !speak || !hold || seq < *last_seq) { return muted; }
	left = !strcmp(action, "del-member");
	if (!left && (!strcmp(speak, "false") || !strcmp(hold, "true"))) {
		next = 1;
	} else if (left || !strcmp(action, "unmute-member") || !strcmp(action, "unhold-member") ||
			   !strcmp(action, "add-member")) {
		next = 0;
	} else {
		return muted;
	}
	*last_seq = seq;
	return next;
}

int tap_conf_muted(const char *json, const char *uuid)
{
	cJSON *root = json ? cJSON_Parse(json) : NULL;
	const cJSON *conference, *member;
	int muted = -1;

	cJSON_ArrayForEach(conference, root)
	{
		cJSON_ArrayForEach(member, cJSON_GetObjectItemCaseSensitive(conference, "members"))
		{
			const cJSON *id = cJSON_GetObjectItemCaseSensitive(member, "uuid");
			const cJSON *flags = cJSON_GetObjectItemCaseSensitive(member, "flags");
			const cJSON *speak = cJSON_GetObjectItemCaseSensitive(flags, "can_speak");
			const cJSON *hold = cJSON_GetObjectItemCaseSensitive(flags, "hold");

			if (cJSON_IsString(id) && !strcmp(id->valuestring, uuid) && cJSON_IsBool(speak) && cJSON_IsBool(hold)) {
				muted = cJSON_IsFalse(speak) || cJSON_IsTrue(hold);
			}
		}
	}
	cJSON_Delete(root);
	return muted;
}

/* The same sum as switch_core_media_bug_read makes of a bug without SMBF_STEREO. */
static int16_t mix_sample(int32_t r, int32_t w)
{
	int32_t z = r + w;

	if (z > INT16_MAX || z < INT16_MIN) {
		z += r / 2;
		z += w / 2;
	}
	if (z > INT16_MAX) { return INT16_MAX; }
	return (int16_t)(z < INT16_MIN ? INT16_MIN : z);
}

int tap_pcm_own(int16_t *pcm, size_t n, tap_mix_t mix, int muted)
{
	size_t i;

	switch (mix) {
	case TAP_MIX_MIXED:
		for (i = 0; i < n; i++) { pcm[i] = mix_sample(muted ? 0 : pcm[2 * i], pcm[2 * i + 1]); }
		return 1;
	case TAP_MIX_STEREO:
		if (muted) {
			for (i = 0; i < n; i++) { pcm[2 * i] = 0; }
		}
		return 2;
	case TAP_MIX_MONO_CALLER:
		if (muted) { memset(pcm, 0, n * sizeof(*pcm)); }
		return 1;
	default:
		return 1;
	}
}
