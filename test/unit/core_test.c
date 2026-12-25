/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "tap_core.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SET(raw, field, value) (void)snprintf((raw).field, sizeof((raw).field), "%s", value)

static int parse(const tap_conf_raw_t *raw, tap_conf_t *c)
{
	char err[128] = "";
	int rc = tap_conf_parse(raw, c, err, sizeof(err));

	assert(rc == 0 ? err[0] == '\0' : err[0] != '\0');
	return rc;
}

static void test_conf_defaults(void)
{
	tap_conf_raw_t raw;
	tap_conf_t c;

	memset(&raw, 0, sizeof(raw));
	assert(parse(&raw, &c) == 0);
	assert(c.default_url[0] == '\0' && c.default_subprotocol == TAP_SUB_V1 && !c.allow_insecure);
	assert(c.connect_timeout_ms == 3000 && c.ping_interval_s == 15 && c.ping_timeout_s == 30);
	assert(c.buffer_seconds == 5 && c.reconnect_min_ms == 250 && c.reconnect_max_ms == 4000);
	assert(c.give_up_ms == 60000 && c.max_taps == 200 && c.max_message_bytes == 65536);
	assert(c.give_up_on_permanent_error == 1);
	assert(!c.tls_ca_file[0] && !c.tls_client_cert[0] && !c.auth_bearer[0] && !c.cred[0]);
}

static void test_conf_values(void)
{
	tap_conf_raw_t raw;
	tap_conf_t c;

	memset(&raw, 0, sizeof(raw));
	SET(raw, default_url, "wss://rx.example:9443/tap");
	SET(raw, default_subprotocol, "audio.drachtio.org");
	SET(raw, allow_insecure, "true");
	SET(raw, tls_verify, "true");
	SET(raw, tls_ca_file, "/etc/ca.pem");
	SET(raw, tls_client_cert, "/etc/c.pem");
	SET(raw, tls_client_key, "/etc/c.key");
	SET(raw, auth_bearer, "s3cr3t-token");
	SET(raw, ping_interval_s, "5");
	SET(raw, ping_timeout_s, "6");
	SET(raw, reconnect_min_ms, "100");
	SET(raw, reconnect_max_ms, "100");
	SET(raw, max_taps, "10000");
	SET(raw, give_up_ms, "86400000");
	assert(parse(&raw, &c) == 0 && c.give_up_ms == 86400000);
	SET(raw, give_up_ms, "1000");
	assert(parse(&raw, &c) == 0 && c.give_up_ms == 1000);
	SET(raw, give_up_on_permanent_error, "false");
	assert(parse(&raw, &c) == 0 && c.give_up_on_permanent_error == 0);
	SET(raw, give_up_on_permanent_error, "on");
	assert(parse(&raw, &c) == 0 && c.give_up_on_permanent_error == 1);
	assert(!strcmp(c.default_url, "wss://rx.example:9443/tap") && c.default_subprotocol == TAP_SUB_DRACHTIO);
	assert(c.allow_insecure && !strcmp(c.tls_client_key, "/etc/c.key") && !strcmp(c.auth_bearer, "s3cr3t-token"));
	assert(c.ping_interval_s == 5 && c.ping_timeout_s == 6 && c.reconnect_max_ms == 100 && c.max_taps == 10000);
	assert(!c.cred[0]);
}

static void test_conf_cred(void)
{
	tap_conf_raw_t raw;
	tap_conf_t c;
	char err[128];

	/* split at the first colon: the password may hold colons and spaces, and may be empty */
	memset(&raw, 0, sizeof(raw));
	SET(raw, cred, "u ser:p ss:w~");
	SET(raw, auth_scheme, "Basic");
	assert(parse(&raw, &c) == 0 && !strcmp(c.cred, "u ser:p ss:w~"));
	SET(raw, cred, "u:");
	assert(parse(&raw, &c) == 0 && !strcmp(c.cred, "u:"));

	/* not with auth-bearer: the reason names both and quotes neither */
	SET(raw, auth_bearer, "tok3n");
	assert(tap_conf_parse(&raw, &c, err, sizeof(err)) == -1 && strstr(err, "auth-bearer") && strstr(err, "cred"));
	assert(!strstr(err, "tok3n") && !c.cred[0] && !c.auth_bearer[0]);

	/* a config secret with a ws:// default-url would go out in clear text: refused, wss:// is fine */
	memset(&raw, 0, sizeof(raw));
	SET(raw, default_url, "ws://rx.example/tap");
	assert(parse(&raw, &c) == 0);
	SET(raw, cred, "u:pw");
	assert(tap_conf_parse(&raw, &c, err, sizeof(err)) == -1 && strstr(err, "ws://") && !strstr(err, "pw"));
	memset(&raw, 0, sizeof(raw));
	SET(raw, default_url, "ws://rx.example/tap");
	SET(raw, auth_bearer, "tok3n");
	assert(tap_conf_parse(&raw, &c, err, sizeof(err)) == -1 && strstr(err, "ws://") && !strstr(err, "tok3n"));
	SET(raw, default_url, "wss://rx.example/tap");
	assert(parse(&raw, &c) == 0);

	/* any scheme but basic: the reason says which are not supported */
	memset(&raw, 0, sizeof(raw));
	SET(raw, auth_scheme, "digest");
	assert(tap_conf_parse(&raw, &c, err, sizeof(err)) == -1);
	assert(strstr(err, "auth-scheme") && strstr(err, "digest") && strstr(err, "ntlm") && strstr(err, "gss"));
}

/* Each row breaks one rule. */
#define ROW(field, value) {offsetof(tap_conf_raw_t, field), sizeof(((tap_conf_raw_t *)0)->field), value}
static const struct {
	size_t off, size;
	const char *value;
} refused_rows[] = {
	ROW(tls_verify, "false"),
	ROW(tls_verify, "no"),
	ROW(allow_insecure, "maybe"),
	ROW(default_subprotocol, "audio-tap.v2"),
	ROW(connect_timeout_ms, "0"),
	ROW(connect_timeout_ms, "12x"),
	ROW(connect_timeout_ms, "-5"),
	ROW(connect_timeout_ms, " 300"),
	ROW(ping_interval_s, "30"), /* not below the default timeout */
	ROW(buffer_seconds, "61"),
	ROW(reconnect_min_ms, "5000"), /* above the default max */
	ROW(give_up_ms, "0"),		   /* never retrying forever */
	ROW(give_up_ms, "999"),
	ROW(give_up_ms, "1"),
	ROW(give_up_ms, "86400001"),
	ROW(give_up_ms, "-1000"),
	ROW(give_up_on_permanent_error, "maybe"),
	ROW(give_up_on_permanent_error, "2"),
	ROW(max_taps, "10001"),
	ROW(max_message_bytes, "100"),
	ROW(max_taps, "999999999999999"), /* fills the buffer: may have been cut */
	ROW(auth_bearer, "has space"),
	ROW(tls_client_cert, "/etc/c.pem"), /* without the key */
	ROW(cred, "nocolon"),
	ROW(cred, ":nouser"),
	ROW(cred, "u:p\tw"),
	ROW(cred, "u:p\x7fw"),
	ROW(cred, "u:p\r\nX-Evil: 1"),
	ROW(cred, "u:caf\xc3\xa9"),
	ROW(auth_scheme, "kerberos"),
	ROW(auth_scheme, "any"),
};
#undef ROW

static void test_conf_refused(void)
{
	size_t i;

	for (i = 0; i < sizeof(refused_rows) / sizeof(*refused_rows); i++) {
		tap_conf_raw_t raw;
		tap_conf_t c;
		char err[128] = "";

		memset(&raw, 0, sizeof(raw));
		(void)snprintf((char *)&raw + refused_rows[i].off, refused_rows[i].size, "%s", refused_rows[i].value);
		assert(tap_conf_parse(&raw, &c, err, sizeof(err)) == -1);
		/* the reason names the parameter, never the value */
		assert(err[0] && !strstr(err, refused_rows[i].value));
	}
}

static void test_conf_too_long(void)
{
	tap_conf_raw_t raw;
	tap_conf_t c;

	memset(&raw, 0, sizeof(raw));
	memset(raw.tls_ca_file, 'a', sizeof(raw.tls_ca_file) - 1);
	assert(parse(&raw, &c) == -1);
	memset(&raw, 0, sizeof(raw));
	memset(raw.auth_bearer, 'a', sizeof(raw.auth_bearer) - 2); /* exactly TAP_BEARER_MAX */
	assert(parse(&raw, &c) == 0 && strlen(c.auth_bearer) == TAP_BEARER_MAX);
	memset(&raw, 0, sizeof(raw));
	memset(raw.cred, 'a', TAP_CRED_MAX);
	raw.cred[1] = ':';
	assert(parse(&raw, &c) == 0 && strlen(c.cred) == TAP_CRED_MAX);
	raw.cred[TAP_CRED_MAX] = 'a';
	assert(parse(&raw, &c) == -1 && !c.cred[0]);
}

static void test_fail_class(void)
{
	assert(tap_fail_class("HS: ws upgrade unauthorized") == TAP_FAIL_REFUSED);
	assert(tap_fail_class("HS: ws upgrade response not 101") == TAP_FAIL_REFUSED);
	assert(tap_fail_class("HS: Rejected by filter cb") == TAP_FAIL_REFUSED);
	assert(tap_fail_class("HS: PROTOCOL malformed") == TAP_FAIL_REFUSED);
	assert(tap_fail_class("tls: error:0A000086:SSL routines::certificate verify failed") == TAP_FAIL_REFUSED);
	assert(tap_fail_class("server's cert didn't look good, tls=invalidca X509_V_ERR = 19") == TAP_FAIL_REFUSED);
	assert(tap_fail_class("connect failed") == TAP_FAIL_NETWORK);
	assert(tap_fail_class("timeout") == TAP_FAIL_NETWORK);
	assert(tap_fail_class("") == TAP_FAIL_NETWORK);
	assert(tap_fail_class(NULL) == TAP_FAIL_NETWORK);
}

/* The strings are the ones libwebsockets passes to LWS_CALLBACK_CLIENT_CONNECTION_ERROR (lws v4.5.8, client-ws.c,
 * openssl-client.c, tls-client.c). */
static void test_fail_permanent(void)
{
	/* a 401 has its own text */
	assert(tap_fail_permanent("HS: ws upgrade unauthorized", 401));
	assert(tap_fail_permanent("HS: ws upgrade unauthorized", 0));
	/* every other refusal shares one text: the status tells them apart */
	assert(tap_fail_permanent("HS: ws upgrade response not 101", 403));
	assert(tap_fail_permanent("HS: ws upgrade response not 101", 401));
	assert(!tap_fail_permanent("HS: ws upgrade response not 101", 404));
	assert(!tap_fail_permanent("HS: ws upgrade response not 101", 503));
	assert(!tap_fail_permanent("HS: ws upgrade response not 101", 200));
	assert(!tap_fail_permanent("HS: ws upgrade response not 101", 0));
	/* no other handshake text is permanent, whatever the status */
	assert(!tap_fail_permanent("HS: Rejected by filter cb", 403));
	assert(!tap_fail_permanent("HS: PROTOCOL malformed", 101));
	assert(!tap_fail_permanent("HS: Cannot match protocol", 101));
	assert(!tap_fail_permanent("HS: Accept hash wrong", 101));
	assert(!tap_fail_permanent("HS: Redirect code but no Location", 301));
	/* the certificate checks */
	assert(
		tap_fail_permanent("server's cert didn't look good, tls=hostname X509_V_ERR = 64: error:00000040:lib(0)\n", 0));
	assert(tap_fail_permanent("server's cert didn't look good, tls=invalidca X509_V_ERR = 19", 0));
	assert(tap_fail_permanent("tls: self-signed certificate in certificate chain", 0));
	assert(tap_fail_permanent("tls: unable to get local issuer certificate", 0));
	assert(tap_fail_permanent("tls: certificate has expired", 0));
	assert(tap_fail_permanent("tls: IP address mismatch", 0));
	assert(tap_fail_permanent("tls: error:0A000086:SSL routines::certificate verify failed", 0));
	/* other TLS failures: no shared cipher, a peer that rejects our certificate, a cut handshake */
	assert(!tap_fail_permanent("tls: error:0A000410:SSL routines::ssl/tls alert handshake failure", 0));
	assert(!tap_fail_permanent("tls: error:0A00010B:SSL routines::wrong version number", 0));
	assert(!tap_fail_permanent("tls: error:0A000418:SSL routines::tlsv1 alert unknown ca", 0));
	assert(!tap_fail_permanent("tls: error:0A000126:SSL routines::unexpected eof while reading", 0));
	assert(!tap_fail_permanent("tls:", 0));
	assert(!tap_fail_permanent("connect SYSCALL 104", 0));
	/* network, DNS, timeouts and closes */
	assert(!tap_fail_permanent("connect failed", 0));
	assert(!tap_fail_permanent("dns timeout", 0));
	assert(!tap_fail_permanent("connect timeout", 0));
	assert(!tap_fail_permanent("closed before established", 0));
	assert(!tap_fail_permanent("Closed before conn", 0));
	assert(!tap_fail_permanent("receiver closed with 1008", 0));
	assert(!tap_fail_permanent("server did not select subprotocol audio-tap.v1", 0));
	assert(!tap_fail_permanent("", 0));
	assert(!tap_fail_permanent(NULL, 401));
}

static void test_backoff(void)
{
	unsigned f;

	/* upper half jittered: base 250 gives 125..250 */
	assert(tap_backoff_ms(1, TAP_FAIL_NETWORK, 250, 4000, 0) == 125);
	assert(tap_backoff_ms(1, TAP_FAIL_NETWORK, 250, 4000, 125) == 250);
	assert(tap_backoff_ms(1, TAP_FAIL_NETWORK, 250, 4000, 126) == 125);
	assert(tap_backoff_ms(2, TAP_FAIL_NETWORK, 250, 4000, 0) == 250);
	assert(tap_backoff_ms(5, TAP_FAIL_NETWORK, 250, 4000, 0) == 2000);
	for (f = 6; f < 200; f++) { assert(tap_backoff_ms(f, TAP_FAIL_NETWORK, 250, 4000, 0xffffffffu) <= 4000); }
	assert(tap_backoff_ms(1000, TAP_FAIL_NETWORK, 250, 4000, 0) == 2000);
	/* refused: max at once */
	assert(tap_backoff_ms(1, TAP_FAIL_REFUSED, 250, 4000, 0) == 2000);
	assert(tap_backoff_ms(0, TAP_FAIL_NETWORK, 250, 4000, 0) == 125);
}

static void test_give_up(void)
{
	/* Nothing down: no. Else the budget counts from down_since. */
	assert(!tap_give_up(0, 999999, 2000));
	assert(!tap_give_up(5000, 6999, 2000));
	assert(tap_give_up(5000, 7000, 2000));
	assert(tap_give_up(5000, 90000, 2000));
	assert(!tap_give_up(5000, 4000, 2000)); /* a clock that went back */
}

static void test_gen_current(void)
{
	assert(tap_gen_current(NULL, 5) && tap_gen_current("", 5) && tap_gen_current("junk", 5));
	assert(tap_gen_current("4", 5) && tap_gen_current("5", 5)); /* itself: every state change writes */
	assert(!tap_gen_current("6", 5));
	assert(!tap_gen_current("6", 0) && tap_gen_current("0", 0));
	assert(tap_gen_current("17000000000000", 17000000000001ULL));
	assert(!tap_gen_current("17000000000002", 17000000000001ULL));
}

static void test_outage_start(void)
{
	/* An open connection counts as stable from TAP_STABLE_MS on. */
	assert(!tap_stable(1000, 1000 + TAP_STABLE_MS - 1));
	assert(tap_stable(1000, 1000 + TAP_STABLE_MS));
	assert(!tap_stable(1000, 500)); /* a clock that went back */
	/* Short flaps keep the outage start. */
	assert(tap_outage_start(5000, 6000, 6001) == 5000);
	assert(tap_outage_start(5000, 6000, 6000 + TAP_STABLE_MS - 1) == 5000);
	/* A connection open for TAP_STABLE_MS or more starts a new outage at the loss time. */
	assert(tap_outage_start(5000, 6000, 6000 + TAP_STABLE_MS) == 6000 + TAP_STABLE_MS);
	assert(tap_outage_start(5000, 6000, 90000) == 90000);
	/* No outage recorded: the loss time starts it. */
	assert(tap_outage_start(0, 6000, 6001) == 6001);
}

static void test_window(void)
{
	tap_window_t w = {0, 0};
	unsigned i;

	for (i = 0; i < 3; i++) { assert(tap_window_admit(&w, 1000 + i, 3) == 1000 + i); }
	/* the fourth waits for the window that started at 1000 to end */
	assert(tap_window_admit(&w, 1010, 3) == 61000);
	assert(tap_window_admit(&w, 61000, 3) == 61000);
	assert(tap_window_admit(&w, 200000, 3) == 200000);
	/* a deferred call takes no slot: the next window still admits the full cap */
	assert(tap_window_admit(&w, 200000, 3) == 200000);
	assert(tap_window_admit(&w, 200000, 3) == 200000);
	assert(tap_window_admit(&w, 200001, 3) == 260000);
	assert(tap_window_admit(&w, 200002, 3) == 260000);
	for (i = 0; i < 3; i++) { assert(tap_window_admit(&w, 260000, 3) == 260000); }
	assert(tap_window_admit(&w, 260000, 3) == 320000);
}

static void test_rand(void)
{
	uint64_t s = 0;
	uint32_t a = tap_rand(&s), b = tap_rand(&s);

	assert(a != b && s != 0);
}

static void test_rfc3339(void)
{
	char out[40];

	assert(tap_rfc3339(0, out, sizeof(out)) == 0 && !strcmp(out, "1970-01-01T00:00:00.000000Z"));
	assert(tap_rfc3339(1796205600123456LL, out, sizeof(out)) == 0 && !strcmp(out, "2026-12-02T10:00:00.123456Z"));
	assert(tap_rfc3339(0, out, 10) == -1);
	assert(tap_rfc3339(-1, out, sizeof(out)) == -1);
}

static void test_layout(void)
{
	const char *l[2] = {NULL, NULL};

	assert(tap_mix_layout(TAP_MIX_STEREO, l) == 2 && !strcmp(l[0], "caller") && !strcmp(l[1], "agent"));
	assert(tap_mix_layout(TAP_MIX_MONO_CALLER, l) == 1 && !strcmp(l[0], "caller"));
	assert(tap_mix_layout(TAP_MIX_MONO_AGENT, l) == 1 && !strcmp(l[0], "agent"));
	assert(tap_mix_layout(TAP_MIX_MIXED, l) == 1 && !strcmp(l[0], "mixed"));
	assert(tap_frame_bytes(16000, 2) == 1280 && tap_frame_bytes(8000, 1) == 320 && tap_frame_bytes(48000, 2) == 3840);
}

static void test_dtmf(void)
{
	const char *ok = "0123456789ABCD*#";

	for (; *ok; ok++) { assert(tap_dtmf_digit_ok(*ok)); }
	assert(!tap_dtmf_digit_ok('a') && !tap_dtmf_digit_ok('w') && !tap_dtmf_digit_ok('\0') && !tap_dtmf_digit_ok('F'));
}

static void test_rx(void)
{
	tap_rx_t rx;

	tap_rx_init(&rx, 8);
	assert(tap_rx_add(&rx, "{\"a\"", 4, 0) == TAP_RX_MORE);
	assert(tap_rx_add(&rx, ":1}", 3, 1) == TAP_RX_DONE && rx.len == 7 && !strcmp(rx.buf, "{\"a\":1}"));
	/* exactly max */
	assert(tap_rx_add(&rx, "12345678", 8, 1) == TAP_RX_DONE && rx.len == 8);
	/* over max across fragments: refused at the final one, and the next message starts clean */
	assert(tap_rx_add(&rx, "12345", 5, 0) == TAP_RX_MORE);
	assert(tap_rx_add(&rx, "6789", 4, 0) == TAP_RX_MORE);
	assert(tap_rx_add(&rx, "x", 1, 1) == TAP_RX_TOO_BIG);
	assert(tap_rx_add(&rx, "ok", 2, 1) == TAP_RX_DONE && !strcmp(rx.buf, "ok"));
	assert(tap_rx_add(&rx, "", 0, 1) == TAP_RX_DONE && rx.len == 0);
	tap_rx_free(&rx);
	tap_rx_free(&rx);
}

static void test_rate(void)
{
	tap_window_t r = {0, 0};
	int i, allowed = 0;

	for (i = 0; i < 30; i++) { allowed += tap_rate_allow(&r, 1000 + (uint64_t)i, 20); }
	assert(allowed == 20);
	assert(!tap_rate_allow(&r, 1999, 20));
	/* a new second */
	assert(tap_rate_allow(&r, 2000, 20));
}

/* Writes data into a pipe and reads it back as a secret file would be read. */
static int secret(const char *data, size_t n, char *buf, size_t size, const char **why)
{
	int fds[2], rc;

	assert(pipe(fds) == 0);
	assert(write(fds[1], data, n) == (ssize_t)n);
	close(fds[1]);
	rc = tap_secret_read(fds[0], buf, size, why);
	close(fds[0]);
	return rc;
}

static void test_secret_read(void)
{
	char buf[8];
	const char *why;

	assert(secret("tok\n", 4, buf, sizeof(buf), &why) == 0 && !strcmp(buf, "tok") && !why);
	assert(secret("tok", 3, buf, sizeof(buf), &why) == 0 && !strcmp(buf, "tok"));
	/* only one newline goes: the second stays, and the config check then refuses it */
	assert(secret("tok\n\n", 5, buf, sizeof(buf), &why) == 0 && !strcmp(buf, "tok\n"));
	/* the longest that fits leaves the last byte of buf unused, newline or not */
	assert(secret("123456\n", 7, buf, sizeof(buf), &why) == 0 && !strcmp(buf, "123456"));
	assert(secret("1234567", 7, buf, sizeof(buf), &why) == -1 && !strcmp(why, "is too long") && !buf[0]);
	assert(secret("12345678", 8, buf, sizeof(buf), &why) == -1 && !strcmp(why, "is too long") && !buf[0]);
	assert(secret("1234567\n\n", 9, buf, sizeof(buf), &why) == -1 && !strcmp(why, "is too long"));
	assert(secret("to\0k", 4, buf, sizeof(buf), &why) == -1 && strstr(why, "NUL") && !buf[0]);
	assert(secret("", 0, buf, sizeof(buf), &why) == -1 && !strcmp(why, "is empty"));
	assert(secret("\n", 1, buf, sizeof(buf), &why) == -1 && !strcmp(why, "is empty"));
}

/* A full queue at a wrapping head: the kinds of spec (P R D H U M N), then pause and resume alternating. */
static size_t ev_fill(tap_ev_t *q, size_t head, const char *spec)
{
	size_t i, n = strlen(spec);

	for (i = 0; i < TAP_EVENTS_MAX; i++) {
		char c = i < n ? spec[i] : "PR"[i % 2];
		tap_ev_t ev = {(tap_ev_kind_t)(strchr("PRDHUMN", c) - "PRDHUMN"), i, 0, 0};

		q[(head + i) % TAP_EVENTS_MAX] = ev;
	}
	return TAP_EVENTS_MAX;
}

/* Pushes kind onto that queue and checks which of the first entries are gone: bit i is spec[i]. */
static void ev_case(const char *spec, tap_ev_kind_t kind, unsigned gone)
{
	tap_ev_t q[TAP_EVENTS_MAX], ev = {kind, 1000, 0, 0};
	const size_t head = 61;
	size_t count = ev_fill(q, head, spec), i, at = 0;
	unsigned dropped = 0, lost = 0;
	const int full_drop = kind == TAP_EV_DTMF || kind == TAP_EV_HOLD || kind == TAP_EV_UNHOLD;

	assert(tap_ev_push(q, head, &count, ev, &dropped) == !full_drop);
	for (i = 0; i < TAP_EVENTS_MAX; i++) {
		if (i < 32 && (gone >> i & 1)) {
			lost++;
		} else {
			assert(q[(head + at++) % TAP_EVENTS_MAX].ts_ms == i);
		}
	}
	if (full_drop) {
		assert(dropped == 1 && count == TAP_EVENTS_MAX);
	} else {
		assert(dropped == lost && count == at + 1 && q[(head + at) % TAP_EVENTS_MAX].ts_ms == 1000);
	}
}

static void test_ev_push(void)
{
	tap_ev_t q[TAP_EVENTS_MAX], ev = {TAP_EV_HOLD, 7, 0, 0};
	size_t count = 0;
	unsigned dropped = 0;

	assert(tap_ev_push(q, 63, &count, ev, &dropped) == 1 && count == 1 && dropped == 0 && q[63].ts_ms == 7);
	ev_case("HUDHD", TAP_EV_PAUSE, 1U << 2);			/* the oldest DTMF, not an older hold or unhold */
	ev_case("PHRUH", TAP_EV_RESUME, 1U << 1 | 1U << 3); /* no DTMF: the oldest hold with its unhold */
	ev_case("PUPH", TAP_EV_PAUSE, 1U << 1 | 1U << 3);	/* or unhold with the next hold */
	ev_case("PRH", TAP_EV_PAUSE, 1U << 0);				/* a lone hold stays */
	ev_case("U", TAP_EV_RESUME, 1U << 1);				/* a lone unhold stays */
	ev_case("", TAP_EV_PAUSE, 1U << 0);
	ev_case("D", TAP_EV_DTMF, 0);
	ev_case("D", TAP_EV_UNHOLD, 0);
	/* mute and unmute always get in, so the receiver never ends with the wrong state */
	ev_case("D", TAP_EV_MUTE, 1U << 0);
	ev_case("", TAP_EV_UNMUTE, 1U << 0);
	ev_case("PMRN", TAP_EV_PAUSE, 1U << 1 | 1U << 3); /* a mute with its unmute */
	ev_case("MHNU", TAP_EV_PAUSE, 1U << 1 | 1U << 3); /* hold events go first, never paired with a mute */
	ev_case("PHMR", TAP_EV_UNMUTE, 1U << 0);		  /* a lone hold and a lone mute stay */
}

/* One conference event after another on one call: state and which sequence counts. */
static void test_mute_next(void)
{
	uint64_t seq = 0;
	int m = 0;

#define EV(action, speak, hold, n) (m = tap_mute_next(m, &seq, action, speak, hold, n))
	assert(EV("add-member", "true", "false", 1) == 0);
	assert(EV("mute-member", "false", "false", 2) == 1);
	/* only unmute-member, unhold-member, add-member and del-member unmute */
	assert(EV("start-talking", "true", "false", 3) == 1);
	assert(EV("unmute-member", "true", "false", 4) == 0);
	/* held counts as muted; unhold of a muted member stays muted */
	assert(EV("hold-member", "true", "true", 5) == 1);
	assert(EV("unmute-member", "true", "true", 6) == 1);
	assert(EV("unhold-member", "false", "false", 7) == 1);
	assert(EV("unhold-member", "true", "false", 8) == 0);
	/* any event that says muted mutes: join muted, mute-detect */
	assert(EV("mute-detect", "false", "false", 9) == 1);
	assert(EV("del-member", "false", "false", 10) == 0);
	assert(EV("add-member", "false", "false", 11) == 1);
	/* delivered out of order: an older event is ignored */
	assert(EV("unmute-member", "true", "false", 20) == 0);
	assert(EV("mute-member", "false", "false", 19) == 0);
	/* an event that changes nothing does not make an earlier mute stale */
	assert(EV("start-talking", "true", "false", 30) == 0);
	assert(EV("mute-member", "false", "false", 29) == 1);
	/* events without both headers say nothing */
	assert(EV("unmute-member", NULL, "false", 40) == 1);
	assert(EV("unmute-member", "true", NULL, 41) == 1);
	assert(EV(NULL, "true", "false", 42) == 1);
#undef EV
}

/* mod_conference's json_list: muted or held, not, or no answer. */
static void test_conf_muted(void)
{
	const char *list = "[{\"members\":[{\"type\":\"recording_node\"},"
					   "{\"uuid\":\"u1\",\"flags\":{\"can_speak\":true,\"hold\":false}}]},"
					   "{\"members\":[{\"uuid\":\"u2\",\"flags\":{\"can_speak\":false,\"hold\":false}},"
					   "{\"uuid\":\"u3\",\"flags\":{\"can_speak\":false,\"hold\":true}},"
					   "{\"uuid\":\"u4\",\"flags\":{\"can_speak\":true,\"hold\":true}},"
					   "{\"uuid\":\"u5\",\"flags\":{\"can_speak\":1,\"hold\":false}},"
					   "{\"uuid\":\"u6\"}]}]";

	assert(tap_conf_muted(list, "u1") == 0);
	assert(tap_conf_muted(list, "u2") == 1);
	assert(tap_conf_muted(list, "u3") == 1);
	assert(tap_conf_muted(list, "u4") == 1);
	assert(tap_conf_muted(list, "u5") == -1);
	assert(tap_conf_muted(list, "u6") == -1);
	assert(tap_conf_muted(list, "u") == -1);
	assert(tap_conf_muted("-ERR Conference a not found\n", "u1") == -1);
	assert(tap_conf_muted("[{\"members\":[", "u1") == -1);
	assert(tap_conf_muted("", "u1") == -1);
	assert(tap_conf_muted(NULL, "u1") == -1);
}

/* The tapped leg's own audio in each mix. */
static void test_pcm_own(void)
{
	const int16_t in[4] = {100, 200, -300, 400};
	int16_t pcm[4];

#define RUN(mix, muted) (memcpy(pcm, in, sizeof(in)), tap_pcm_own(pcm, 2, mix, muted))
#define IS(a, b, c, d) (pcm[0] == (a) && pcm[1] == (b) && pcm[2] == (c) && pcm[3] == (d))
	assert(RUN(TAP_MIX_STEREO, 0) == 2 && IS(100, 200, -300, 400));
	assert(RUN(TAP_MIX_STEREO, 1) == 2 && IS(0, 200, 0, 400)); /* caller is left */
	assert(RUN(TAP_MIX_MONO_CALLER, 0) == 1 && pcm[0] == 100 && pcm[1] == 200);
	assert(RUN(TAP_MIX_MONO_CALLER, 1) == 1 && pcm[0] == 0 && pcm[1] == 0);
	assert(RUN(TAP_MIX_MONO_AGENT, 1) == 1 && pcm[0] == 100 && pcm[1] == 200);
	/* mixed comes in as caller, agent pairs and leaves as one channel */
	assert(RUN(TAP_MIX_MIXED, 0) == 1 && pcm[0] == 300 && pcm[1] == 100);
	assert(RUN(TAP_MIX_MIXED, 1) == 1 && pcm[0] == 200 && pcm[1] == 400);
#undef RUN
#undef IS
	/* loud sums are clipped as switch_core_media_bug_read clips them */
	pcm[0] = 30000, pcm[1] = 30000, pcm[2] = -30000, pcm[3] = -30000;
	assert(tap_pcm_own(pcm, 2, TAP_MIX_MIXED, 0) == 1 && pcm[0] == 32767 && pcm[1] == -32768);
}

int main(void)
{
	test_ev_push();
	test_mute_next();
	test_conf_muted();
	test_pcm_own();
	test_secret_read();
	test_rate();
	test_conf_defaults();
	test_conf_values();
	test_conf_refused();
	test_conf_too_long();
	test_conf_cred();
	test_fail_class();
	test_backoff();
	test_fail_permanent();
	test_give_up();
	test_outage_start();
	test_gen_current();
	test_window();
	test_rand();
	test_rfc3339();
	test_layout();
	test_dtmf();
	test_rx();
	puts("core_test: ok");
	return 0;
}
