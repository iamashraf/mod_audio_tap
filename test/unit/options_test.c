/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#define _GNU_SOURCE /* memmem */
#include "tap_json.h"
#include "tap_options.h"
#include <assert.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static tap_options_t o;
static char err[160];

static int parse(const char *json)
{
	tap_options_free(&o);
	memset(err, 0, sizeof(err));
	return tap_options_parse(json, &o, err, sizeof(err));
}

static int all_zero(const void *p, size_t n)
{
	const unsigned char *b = p;

	while (n--) {
		if (*b++) { return 0; }
	}
	return 1;
}

/* A failed parse gives a reason and leaves nothing behind. */
static void bad(const char *json)
{
	if (parse(json) != -1 || !err[0] || !all_zero(&o, sizeof(o))) {
		fprintf(stderr, "accepted or left state: %s\n", json);
		assert(0);
	}
}

static void test_defaults(void)
{
	const char *empty[] = {NULL, "", "{}"};
	size_t i;

	for (i = 0; i < 3; i++) {
		assert(parse(empty[i]) == 0);
		assert(!strcmp(o.name, "default") && o.rate == 16000 && o.mix == TAP_MIX_STEREO);
		assert(o.subprotocol == TAP_SUB_V1 && !o.subprotocol_set && !strcmp(o.metadata_json, "{}"));
		assert(!o.give_up_ms && !o.give_up_on_permanent_error_set);
		assert(o.header_count == 0 && !o.bearer[0] && !err[0]);
	}
}

static void test_fields(void)
{
	assert(parse("{\"name\":\"a_B.9-\",\"rate\":8000,\"mix\":\"mono-caller\",\"subprotocol\":\"audio.drachtio.org\","
				 "\"metadata\":{\"id\":\"x\",\"n\":[1.5,-3]},\"headers\":{\"X-One\":\"v 1\\t2\",\"Cookie\":\"\"},"
				 "\"auth\":{\"bearer\":\"tok.en-123=\"}}") == 0);
	assert(!strcmp(o.name, "a_B.9-") && o.rate == 8000 && o.mix == TAP_MIX_MONO_CALLER);
	assert(o.subprotocol == TAP_SUB_DRACHTIO && o.subprotocol_set);
	assert(!strcmp(o.metadata_json, "{\"id\":\"x\",\"n\":[1.5,-3]}"));
	assert(o.header_count == 2 && !strcmp(o.headers[0].name, "X-One") && !strcmp(o.headers[0].value, "v 1\t2"));
	assert(!strcmp(o.headers[1].name, "Cookie") && !strcmp(o.headers[1].value, ""));
	assert(!strcmp(o.bearer, "tok.en-123="));
	tap_options_free(&o);
	assert(all_zero(&o, sizeof(o)));
	tap_options_free(&o); /* twice is fine */
	tap_options_free(NULL);

	assert(parse("{\"mix\":\"stereo\",\"subprotocol\":\"audio-tap.v1\",\"rate\":16000}") == 0 && o.subprotocol_set);
	assert(parse("{\"give_up_ms\":1000}") == 0 && o.give_up_ms == 1000 && !o.give_up_on_permanent_error_set);
	assert(parse("{\"give_up_ms\":86400000}") == 0 && o.give_up_ms == 86400000);
	assert(parse("{\"give_up_ms\":60000.0}") == 0 && o.give_up_ms == 60000);
	assert(parse("{\"give_up_on_permanent_error\":false}") == 0 && o.give_up_on_permanent_error_set &&
		   !o.give_up_on_permanent_error && !o.give_up_ms);
	assert(parse("{\"give_up_on_permanent_error\":true,\"give_up_ms\":5000}") == 0 && o.give_up_on_permanent_error &&
		   o.give_up_ms == 5000);
	assert(parse("{\"mix\":\"mono-agent\",\"rate\":24000}") == 0 && o.mix == TAP_MIX_MONO_AGENT && o.rate == 24000);
	assert(parse("{\"mix\":\"mixed\",\"rate\":48000,\"auth\":{}}") == 0 && o.mix == TAP_MIX_MIXED && o.rate == 48000);
}

static void test_rejects(void)
{
	bad("{");
	bad("[]");
	bad("null");
	bad("{} x");
	bad("{\"unknown\":1}");
	bad("{\"Name\":\"a\"}");
	bad("{\"name\":\"a\",\"name\":\"b\"}");
	bad("{\"name\":\"\"}");
	bad("{\"name\":\"a b\"}");
	bad("{\"name\":\"a/b\"}");
	bad("{\"name\":\"a\\u0000b\"}");
	bad("{\"name\":\"\xc3\xa9\"}");
	bad("{\"name\":1}");
	bad("{\"rate\":44100}");
	bad("{\"rate\":16000.5}");
	bad("{\"rate\":-8000}");
	bad("{\"rate\":1e999}");
	bad("{\"rate\":4294975296}"); /* 8000 if truncated to 32 bits */
	bad("{\"rate\":\"16000\"}");
	bad("{\"mix\":\"mono\"}");
	bad("{\"mix\":null}");
	bad("{\"subprotocol\":\"audio-tap.v2\"}");
	/* never an unbounded retry: 0 and out-of-range values are refused, with no value echoed */
	bad("{\"give_up_ms\":0}");
	bad("{\"give_up_ms\":999}");
	bad("{\"give_up_ms\":86400001}");
	bad("{\"give_up_ms\":-1000}");
	bad("{\"give_up_ms\":1000.5}");
	bad("{\"give_up_ms\":1e999}");
	bad("{\"give_up_ms\":4294968296}"); /* 1000 if truncated to 32 bits */
	bad("{\"give_up_ms\":\"60000\"}");
	bad("{\"give_up_ms\":true}");
	bad("{\"give_up_ms\":null}");
	bad("{\"give_up_ms\":5000,\"give_up_ms\":6000}");
	bad("{\"give_up_on_permanent_error\":1}");
	bad("{\"give_up_on_permanent_error\":\"true\"}");
	bad("{\"give_up_on_permanent_error\":null}");
	bad("{\"give_up_on_permanent_error\":[]}");
	bad("{\"metadata\":[]}");
	bad("{\"metadata\":\"{}\"}");
	/* numbers that would be re-sent changed */
	bad("{\"metadata\":{\"id\":9007199254740993}}");
	bad("{\"metadata\":{\"a\":[{\"b\":-1e300}]}}");
	bad("{\"metadata\":{\"a\":1e999}}");
	bad("{\"metadata\":{\"a\":\"\xff\"}}");
	/* receivers disagree on which of two equal keys wins */
	bad("{\"metadata\":{\"a\":1,\"a\":2}}");
	bad("{\"metadata\":{\"x\":{\"a\":1,\"b\":2,\"a\":3}}}");
	bad("{\"metadata\":{\"x\":[1,[{\"a\":null,\"a\":null}]]}}");
	bad("{\"metadata\":{\"a\":1,\"\\u0061\":2}}");
	/* the same key in different objects, or differing in case, is not a duplicate */
	assert(parse("{\"metadata\":{\"a\":{\"a\":1},\"A\":[{\"a\":1},{\"a\":2}]}}") == 0);
	bad("{\"headers\":[]}");
	bad("{\"headers\":{\"X\":1}}");
	bad("{\"headers\":{\"\":\"v\"}}");
	bad("{\"headers\":{\"X Y\":\"v\"}}");
	bad("{\"headers\":{\"X:\":\"v\"}}");
	bad("{\"headers\":{\"X\\r\\n\":\"v\"}}");
	bad("{\"headers\":{\"X\":\"a\\r\\nEvil: 1\"}}");
	bad("{\"headers\":{\"X\":\"a\\n\"}}");
	bad("{\"headers\":{\"X\":\"a\\u0000\"}}");
	bad("{\"headers\":{\"X\":\"a\\u007f\"}}");
	bad("{\"headers\":{\"X\":\"\xc3\xa9\"}}");
	bad("{\"headers\":{\"Host\":\"v\"}}");
	bad("{\"headers\":{\"AUTHORIZATION\":\"v\"}}");
	bad("{\"headers\":{\"upgrade\":\"v\"}}");
	bad("{\"headers\":{\"Connection\":\"v\"}}");
	bad("{\"headers\":{\"sec-websocket-key\":\"v\"}}");
	bad("{\"headers\":{\"Sec-WebSocket-\":\"v\"}}");
	/* framing and origin headers would change how a server or proxy reads the handshake */
	bad("{\"headers\":{\"content-length\":\"4\"}}");
	bad("{\"headers\":{\"Transfer-Encoding\":\"chunked\"}}");
	bad("{\"headers\":{\"ORIGIN\":\"v\"}}");
	bad("{\"headers\":{\"te\":\"trailers\"}}");
	bad("{\"headers\":{\"Expect\":\"100-continue\"}}");
	bad("{\"headers\":{\"X\":\"1\",\"x\":\"2\"}}");
	bad("{\"auth\":\"t\"}");
	bad("{\"auth\":{\"bearer\":\"\"}}");
	bad("{\"auth\":{\"bearer\":1}}");
	bad("{\"auth\":{\"bearer\":\"a b\"}}");
	bad("{\"auth\":{\"bearer\":\"a\\r\\n\"}}");
	bad("{\"auth\":{\"basic\":\"x\"}}");
	bad("{\"auth\":{\"bearer\":\"a\",\"bearer\":\"b\"}}");
	/* a secret placed before the bad field is wiped too (checked by all_zero) */
	bad("{\"auth\":{\"bearer\":\"s3cret\"},\"rate\":1}");
}

/* {"<outer>":{"<key>":"<n bytes of x>"}} */
static int sized(const char *outer, const char *key, size_t n)
{
	char json[TAP_OPTIONS_MAX + 64];
	int at = snprintf(json, sizeof(json), "{\"%s\":{\"%s\":\"", outer, key);

	memset(json + at, 'x', n);
	snprintf(json + at + n, sizeof(json) - (size_t)at - n, "\"}}");
	return parse(json);
}

static void test_limits(void)
{
	char json[TAP_OPTIONS_MAX + 64];
	char key[TAP_HNAME_MAX + 2];
	size_t at, i, n;

	assert(sized("headers", "X", TAP_HVALUE_MAX) == 0 && strlen(o.headers[0].value) == TAP_HVALUE_MAX);
	assert(sized("headers", "X", TAP_HVALUE_MAX + 1) == -1);
	assert(sized("auth", "bearer", TAP_BEARER_MAX) == 0 && strlen(o.bearer) == TAP_BEARER_MAX);
	assert(sized("auth", "bearer", TAP_BEARER_MAX + 1) == -1);

	memset(key, 'k', sizeof(key));
	key[TAP_HNAME_MAX] = '\0';
	assert(sized("headers", key, 1) == 0 && strlen(o.headers[0].name) == TAP_HNAME_MAX);
	key[TAP_HNAME_MAX] = 'k';
	key[TAP_HNAME_MAX + 1] = '\0';
	assert(sized("headers", key, 1) == -1);

	snprintf(json, sizeof(json), "{\"name\":\"%.*s\"}", TAP_NAME_MAX,
			 "nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn");
	assert(parse(json) == 0 && strlen(o.name) == TAP_NAME_MAX);
	snprintf(json, sizeof(json), "{\"name\":\"%.*s\"}", TAP_NAME_MAX + 1,
			 "nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn");
	assert(parse(json) == -1);

	for (n = TAP_HEADERS_MAX; n <= TAP_HEADERS_MAX + 1; n++) {
		at = (size_t)snprintf(json, sizeof(json), "{\"headers\":{");
		for (i = 0; i < n; i++) {
			at += (size_t)snprintf(json + at, sizeof(json) - at, "%s\"H%zu\":\"v\"", i ? "," : "", i);
		}
		snprintf(json + at, sizeof(json) - at, "}}");
		assert(parse(json) == (n > TAP_HEADERS_MAX ? -1 : 0));
	}

	memset(json, ' ', sizeof(json));
	memcpy(json, "{}", 2);
	json[TAP_OPTIONS_MAX] = '\0';
	assert(parse(json) == 0);
	json[TAP_OPTIONS_MAX] = ' ';
	json[TAP_OPTIONS_MAX + 1] = '\0';
	assert(parse(json) == -1);
}

/* cJSON reprints 1e14 as 100000000000000, so metadata can grow past the start message buffer. */
static void test_metadata_growth(void)
{
	char json[TAP_OPTIONS_MAX], err[128];
	tap_options_t o;
	size_t n = (size_t)snprintf(json, sizeof(json), "{\"metadata\":{\"a\":[1e14");
	int i;

	for (i = 0; i < 2000; i++) { n += (size_t)snprintf(json + n, sizeof(json) - n, ",1e14"); }
	(void)snprintf(json + n, sizeof(json) - n, "]}}");
	assert(tap_options_parse(json, &o, err, sizeof(err)) == -1);
	assert(strstr(err, "metadata too long"));
}

static void test_errors_hide_values(void)
{
	assert(parse("{\"auth\":{\"bearer\":\"SECRET one\"}}") == -1 && !strstr(err, "SECRET"));
	assert(parse("{\"headers\":{\"Cookie\":\"SECRET\\n\"}}") == -1 && !strstr(err, "SECRET"));
	/* a token typed as a key must not be echoed either */
	assert(parse("{\"SECRET\":1}") == -1 && !strstr(err, "SECRET"));
	assert(parse("{\"auth\":{\"SECRET\":1}}") == -1 && !strstr(err, "SECRET"));
	/* a refused number names the field, not the value */
	assert(parse("{\"give_up_ms\":7777777777}") == -1 && strstr(err, "give_up_ms") && !strstr(err, "7777777777"));
	assert(parse("{\"give_up_on_permanent_error\":\"SECRET\"}") == -1 && strstr(err, "give_up_on_permanent_error") &&
		   !strstr(err, "SECRET"));
	/* tiny or absent error buffers */
	assert(tap_options_parse("{", &o, err, 4) == -1 && strlen(err) == 3);
	assert(tap_options_parse("{", &o, NULL, 0) == -1);
}

static tap_url_t u;

static int url(const char *s)
{
	err[0] = '\0';
	return tap_url_parse(s, &u, err, sizeof(err));
}

static void test_url(void)
{
	const char *good_not[] = {
		"",
		"http://h",
		"WS://h",
		"ws:/h",
		"ws//h",
		"ws://",
		"ws:///p",
		"wss://:443/",
		"ws://h:",
		"ws://h:0",
		"ws://h:65536",
		"ws://h:99999999999999999999",
		"ws://h:+80",
		"ws://h:-1",
		"ws://h:8a",
		"ws://u@h/",
		"ws://u:p@h/",
		"ws://@h/",
		"ws://h/#f",
		"ws://h#f",
		"ws://h /",
		" ws://h",
		"ws://h/a b",
		"ws://h/\r\nX: 1",
		"ws://h/\t",
		"ws://h/\x7f",
		"ws://h/\xc3\xa9",
		"ws://h\\@e/",
		"ws://h%41/",
		"ws://[::1",
		"ws://[]/",
		"ws://[::1]x/",
		"ws://[zz]/",
		"ws://[fe80::1%25eth0]/",
		"ws://::1/",
		"ws://[1.2.3.4]/",
	};
	char long_url[TAP_URL_MAX + 2];
	size_t i;

	assert(url("ws://example.com") == 0 && !u.tls && u.port == 80 && !strcmp(u.host, "example.com") &&
		   !strcmp(u.path, "/"));
	assert(url("wss://10.0.0.1/") == 0 && u.tls && u.port == 443 && !strcmp(u.host, "10.0.0.1"));
	assert(url("wss://a-b_c.d:8443/x/y?t=1&e=a@b") == 0 && u.port == 8443 && !strcmp(u.path, "/x/y?t=1&e=a@b"));
	assert(url("ws://h?q=/") == 0 && !strcmp(u.path, "/?q=/"));
	assert(url("ws://h:65535/p@x") == 0 && u.port == 65535 && !strcmp(u.path, "/p@x"));
	assert(url("ws://[::1]:9000/a") == 0 && !strcmp(u.host, "::1") && u.port == 9000);
	assert(url("wss://[2001:db8::2]") == 0 && !strcmp(u.host, "2001:db8::2") && u.port == 443);

	for (i = 0; i < sizeof(good_not) / sizeof(*good_not); i++) {
		if (url(good_not[i]) != -1 || !err[0]) {
			fprintf(stderr, "accepted: %s\n", good_not[i]);
			assert(0);
		}
	}
	assert(url(NULL) == -1);

	/* no empty label (a trailing dot makes one) and none made of hyphens alone */
	const char *bad_hosts[] = {"ws://./", "ws://../", "ws://.h/",	 "ws://h./",	   "ws://a..b/",
							   "ws://-/", "ws://--/", "ws://a.-.b/", "ws://-.com:80/", "wss://a.--/"};
	for (i = 0; i < sizeof(bad_hosts) / sizeof(*bad_hosts); i++) {
		if (url(bad_hosts[i]) != -1) {
			fprintf(stderr, "accepted: %s\n", bad_hosts[i]);
			assert(0);
		}
	}
	assert(url("ws://a-.b/") == 0 && url("ws://x--y.z_/") == 0);

	/* host buffer: 255 fits, 256 does not */
	memcpy(long_url, "ws://", 5);
	memset(long_url + 5, 'h', 256);
	long_url[5 + 255] = '\0';
	assert(url(long_url) == 0 && strlen(u.host) == 255);
	long_url[5 + 255] = 'h';
	long_url[5 + 256] = '\0';
	assert(url(long_url) == -1);

	memset(long_url, 'a', sizeof(long_url));
	memcpy(long_url, "ws://h/", 7);
	long_url[TAP_URL_MAX] = '\0';
	assert(url(long_url) == 0 && strlen(u.path) == TAP_URL_MAX - 6);
	long_url[TAP_URL_MAX] = 'a';
	long_url[TAP_URL_MAX + 1] = '\0';
	assert(url(long_url) == -1);

	assert(url("ws://u:SECRET@h/?k=SECRET") == -1 && !strstr(err, "SECRET"));
}

static void origin(const char *a, const char *b, int want)
{
	if (tap_url_same_origin(a, b) != want || tap_url_same_origin(b, a) != want) {
		fprintf(stderr, "same_origin(%s, %s) != %d\n", a ? a : "NULL", b ? b : "NULL", want);
		assert(0);
	}
}

static void test_same_origin(void)
{
	const char *home = "wss://rx.example:9443/tap";

	origin(home, home, 1);
	origin(home, "wss://rx.example:9443/other?x=1", 1);
	origin(home, "wss://RX.Example:9443", 1);
	origin("wss://rx.example/a", "wss://rx.example:443/b", 1);
	origin("ws://rx.example/a", "ws://rx.example:80/b", 1);
	origin("ws://[2001:DB8::2]:9/", "ws://[2001:db8::2]:9/x", 1);

	origin(home, "ws://rx.example:9443/tap", 0); /* scheme */
	origin(home, "wss://rx.example/tap", 0);	 /* default port is another port */
	origin(home, "wss://rx.example:9444/tap", 0);
	origin("wss://rx.example/", "ws://rx.example:443/", 0); /* default port of the other scheme */
	origin(home, "wss://rx.example.evil:9443/tap", 0);		/* suffix and prefix hosts */
	origin(home, "wss://evilrx.example:9443/tap", 0);
	origin(home, "wss://x.rx.example:9443/tap", 0);
	origin(home, "wss://rx.example.:9443/tap", 0);	/* trailing dot: refused by the parser */
	origin(home, "wss://u@rx.example:9443/tap", 0); /* userinfo: refused by the parser */
	origin(home, "wss://rx.example:9443@evil:9443/tap", 0);
	origin(home, "wss://evil@rx.example:9443/tap", 0);
	origin(home, "wss://rx.example:9443/tap#x", 0);
	/* other spellings of one IPv4 or IPv6 address are not resolved: they withhold */
	origin("ws://127.0.0.1:9/", "ws://127.1:9/", 0);
	origin("ws://127.0.0.1:9/", "ws://2130706433:9/", 0);
	origin("ws://127.0.0.1:9/", "ws://0x7f.0.0.1:9/", 0);
	origin("ws://127.0.0.1:9/", "ws://0127.0.0.1:9/", 0);
	origin("ws://[::1]:9/", "ws://[0:0:0:0:0:0:0:1]:9/", 0);
	origin("ws://[::ffff:127.0.0.1]:9/", "ws://127.0.0.1:9/", 0);
	origin("ws://localhost:9/", "ws://127.0.0.1:9/", 0);
	/* anything that does not parse */
	origin(home, "", 0);
	origin(home, NULL, 0);
	origin("", "", 0);
	origin(NULL, NULL, 0);
	origin("https://rx.example:9443/", "https://rx.example:9443/", 0);
	origin("WSS://rx.example:9443/", home, 0);
}

static void redact(const char *in, const char *want)
{
	char out[128];

	tap_url_redact(in, out, sizeof(out));
	if (strcmp(out, want)) {
		fprintf(stderr, "redact(%s) = %s, want %s\n", in, out, want);
		assert(0);
	}
}

static void test_redact(void)
{
	char out[8];

	redact("ws://h/p", "ws://h/p");
	redact("wss://h:9/p?token=SECRET", "wss://h:9/p?...");
	redact("ws://h?SECRET", "ws://h?...");
	redact("ws://u:SECRET@h/p?SECRET", "ws://h/p?...");
	redact("ws://a@SECRET@h/", "ws://h/");
	redact("ws://h/p#SECRET", "ws://h/p#...");
	redact("ws://h/a@b", "ws://h/a@b");
	redact("ws://h/p?e=SECRET@x", "ws://h/p?...");
	redact("http://u:SECRET@h/", "http://h/");
	/* passwords holding / ? or # end the authority early: hide everything */
	redact("ws://u:SEC/RET@h/", "ws://...");
	redact("ws://u:SEC?RET@h/", "ws://...");
	redact("ws://u:SEC#RET@h/", "ws://...");
	/* a password of digits looks like a port, so a port followed by a later @ is hidden too */
	redact("ws://u:123?SECRET@h/", "ws://...");
	redact("ws://u:123/SECRET@h/", "ws://...");
	redact("ws://u:123#SECRET@h/", "ws://...");
	redact("ws://u:80?SECRET@h/", "ws://...");
	redact("ws://a@u:12?SECRET@h/", "ws://...");
	redact("ws://[::1]:9/a@b", "ws://...");
	redact("ws://[::1]/a@b", "ws://[::1]/a@b");
	redact("ws://h:9/p", "ws://h:9/p");
	redact("u:SECRET@h", "...");
	redact("ws:/u:SECRET@h", "...");
	redact("u:SECRET@ws://h", "...");
	redact("garbage?SECRET", "garbage?...");
	redact("ws://h/a\r\nb\x01", "ws://h/a??b?");
	redact("", "");
	redact(NULL, "");

	tap_url_redact("ws://hostname/path", out, sizeof(out));
	assert(!strcmp(out, "ws://ho"));
	out[0] = 'z';
	tap_url_redact("ws://h", out, 0);
	assert(out[0] == 'z');
}

/* cJSON's own allocations, watched through its hooks (process wide, but this is a test process): a block
 * freed while it still holds the secret is a copy of the token left in freed memory. */
static int leaked;

static void *watch_malloc(size_t n) { return malloc(n); }

static void watch_free(void *p)
{
	if (p && memmem(p, malloc_usable_size(p), "SECRETTOKEN", 11)) { leaked++; }
	free(p);
}

static void test_refused_text_wiped(void)
{
	const char *refused[] = {
		"{\"auth\":{\"bearer\":\"SECRETTOKEN\"}, broken",			 /* bad JSON after the token */
		"{\"auth\":{\"bearer\":\"SECRETTOKEN\"}} trailing",			 /* trailing text after the object */
		"[\"SECRETTOKEN\"]",										 /* valid JSON, not an object */
		"{\"auth\":{\"bearer\":\"SECRETTOKEN\"},\"x\":\"\\ud800\"}", /* lone surrogate: cJSON fails late */
		"{\"auth\":{\"bearer\":\"SECRETTOKEN\"},\"n\":1e}",			 /* bad number after the token */
		"{\"auth\":{\"bearer\":\"SECRETTOKEN\"},\"bogus\":1}",		 /* valid object, unknown field */
	};
	cJSON_Hooks hooks = {watch_malloc, watch_free};
	size_t i;

	cJSON_InitHooks(&hooks);
	for (i = 0; i < sizeof(refused) / sizeof(*refused); i++) {
		leaked = 0;
		bad(refused[i]);
		if (leaked) {
			fprintf(stderr, "token left in freed memory: %s\n", refused[i]);
			assert(0);
		}
	}
	leaked = 0;
	assert(parse("{\"auth\":{\"bearer\":\"SECRETTOKEN\"}}") == 0);
	tap_options_free(&o);
	assert(!leaked);
	cJSON_InitHooks(NULL);
}

int main(void)
{
	test_defaults();
	test_fields();
	test_rejects();
	test_limits();
	test_metadata_growth();
	test_errors_hide_values();
	test_url();
	test_same_origin();
	test_redact();
	test_refused_text_wiped();
	tap_options_free(&o);
	puts("options tests passed");
	return 0;
}
