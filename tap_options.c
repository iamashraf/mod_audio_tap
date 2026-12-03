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
 * tap_options.c -- start options and URL validation
 *
 */

#include "tap_options.h"
#include "tap_text.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

#define DIGITS "0123456789"
#define ALNUM DIGITS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
#define NAME_CHARS ALNUM "_.-"
#define HOST_CHARS NAME_CHARS
#define SCHEME_CHARS ALNUM "+.-"
#define HEADER_NAME_CHARS ALNUM "!#$%&'*+-.^_`|~" /* RFC 9110 token */
/* From this size on, a double no longer holds every integer, so metadata would be re-sent changed. */
#define JSON_NUMBER_LIMIT 9007199254740992.0 /* 2^53 */

_Static_assert(sizeof(((tap_url_t *)0)->host) > INET6_ADDRSTRLEN, "any IPv6 literal must fit");

/* Errors are fixed strings: echoing input could put a token into a log. */
static int fail(char *err, size_t errlen, const char *why)
{
	if (err && errlen) { (void)snprintf(err, errlen, "%s", why); }
	return -1;
}

/* All of s is in lo..hi, or is a tab where tabs are allowed. */
static int in_range(const char *s, unsigned char lo, unsigned char hi, int tab)
{
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;

		if ((c < lo || c > hi) && !(tab && c == '\t')) { return 0; }
	}
	return 1;
}

static int made_of(const char *s, size_t max, const char *chars)
{
	size_t len = strlen(s);

	return len >= 1 && len <= max && strspn(s, chars) == len;
}

/* cJSON holds its own copies of tokens and header values, and frees them without wiping.
 * shortcut: only a tree that parsed can be wiped. When the text is refused (bad JSON, not an object),
 * cJSON has already freed what it built, token included. Wiping that needs wiping allocator hooks,
 * which are process wide and belong to FreeSWITCH. The caller's input is not wiped either. */
static void wipe_tree(cJSON *item)
{
	for (; item; item = item->next) {
		if (item->valuestring) { explicit_bzero(item->valuestring, strlen(item->valuestring)); }
		if (item->string) { explicit_bzero(item->string, strlen(item->string)); }
		wipe_tree(item->child);
	}
}

/* An earlier member of obj has the same key. Quadratic, bounded by TAP_OPTIONS_MAX. */
static int repeated_key(const cJSON *obj, const cJSON *item)
{
	const cJSON *earlier;

	for (earlier = obj->child; earlier != item; earlier = earlier->next) {
		if (!strcmp(earlier->string, item->string)) { return 1; }
	}
	return 0;
}

/* Metadata is sent on as it came: no number may be rounded and no key may appear twice.
 * Recursion is bounded by TAP_JSON_DEPTH_MAX. */
static int metadata_survives(const cJSON *item)
{
	const cJSON *child;

	/* written so that infinity fails too */
	if (cJSON_IsNumber(item) && !(item->valuedouble > -JSON_NUMBER_LIMIT && item->valuedouble < JSON_NUMBER_LIMIT)) {
		return 0;
	}
	cJSON_ArrayForEach(child, item)
	{
		if ((cJSON_IsObject(item) && repeated_key(item, child)) || !metadata_survives(child)) { return 0; }
	}
	return 1;
}

/* Headers the handshake sets itself, or that change how a server or proxy reads it. */
static const char *const reserved_headers[] = {
	"Host", "Authorization", "Upgrade", "Connection", "Content-Length", "Transfer-Encoding", "Origin", "TE", "Expect"};

static int reserved_header(const char *name)
{
	size_t i;

	for (i = 0; i < sizeof(reserved_headers) / sizeof(*reserved_headers); i++) {
		if (!strcasecmp(name, reserved_headers[i])) { return 1; }
	}
	return !strncasecmp(name, "Sec-WebSocket-", strlen("Sec-WebSocket-"));
}

static const char *parse_headers(const cJSON *obj, tap_options_t *o)
{
	const cJSON *item;
	size_t i;

	if (!cJSON_IsObject(obj)) { return "headers must be an object"; }
	cJSON_ArrayForEach(item, obj)
	{
		tap_header_t *h;

		if (o->header_count == TAP_HEADERS_MAX) { return "too many headers"; }
		if (!made_of(item->string, TAP_HNAME_MAX, HEADER_NAME_CHARS)) { return "invalid header name"; }
		if (reserved_header(item->string)) { return "header is set by the module and cannot be overridden"; }
		for (i = 0; i < o->header_count; i++) {
			if (!strcasecmp(o->headers[i].name, item->string)) { return "duplicate header"; }
		}
		/* printable ASCII and tab only: CR or LF would inject another header */
		if (!cJSON_IsString(item) || strlen(item->valuestring) > TAP_HVALUE_MAX ||
			!in_range(item->valuestring, 0x20, 0x7e, 1)) {
			return "invalid header value";
		}
		h = &o->headers[o->header_count++];
		(void)snprintf(h->name, sizeof(h->name), "%s", item->string);
		(void)snprintf(h->value, sizeof(h->value), "%s", item->valuestring);
	}
	return NULL;
}

static const char *parse_auth(const cJSON *obj, tap_options_t *o)
{
	const cJSON *item;

	if (!cJSON_IsObject(obj)) { return "auth must be an object"; }
	cJSON_ArrayForEach(item, obj)
	{
		if (strcmp(item->string, "bearer") != 0 || o->bearer[0]) { return "auth accepts one field, bearer"; }
		if (!cJSON_IsString(item) || !item->valuestring[0] || strlen(item->valuestring) > TAP_BEARER_MAX ||
			!in_range(item->valuestring, 0x21, 0x7e, 0)) {
			return "invalid bearer token";
		}
		(void)snprintf(o->bearer, sizeof(o->bearer), "%s", item->valuestring);
	}
	return NULL;
}

static const char *parse_field(const cJSON *item, tap_options_t *o)
{
	const char *key = item->string;
	const char *str = cJSON_IsString(item) ? item->valuestring : "";

	if (!strcmp(key, "name")) {
		if (!made_of(str, TAP_NAME_MAX, NAME_CHARS)) { return "invalid name"; }
		(void)snprintf(o->name, sizeof(o->name), "%s", str);
	} else if (!strcmp(key, "rate")) {
		double r = cJSON_IsNumber(item) ? item->valuedouble : 0;

		if (r != 8000 && r != 16000 && r != 24000 && r != 48000) { return "rate must be 8000, 16000, 24000 or 48000"; }
		o->rate = (int)r;
	} else if (!strcmp(key, "mix")) {
		if (!strcmp(str, "stereo")) {
			o->mix = TAP_MIX_STEREO;
		} else if (!strcmp(str, "mono-caller")) {
			o->mix = TAP_MIX_MONO_CALLER;
		} else if (!strcmp(str, "mono-agent")) {
			o->mix = TAP_MIX_MONO_AGENT;
		} else if (!strcmp(str, "mixed")) {
			o->mix = TAP_MIX_MIXED;
		} else {
			return "invalid mix";
		}
	} else if (!strcmp(key, "subprotocol")) {
		if (!strcmp(str, "audio-tap.v1")) {
			o->subprotocol = TAP_SUB_V1;
		} else if (!strcmp(str, "audio.drachtio.org")) {
			o->subprotocol = TAP_SUB_DRACHTIO;
		} else {
			return "invalid subprotocol";
		}
		o->subprotocol_set = 1;
	} else if (!strcmp(key, "metadata")) {
		if (!cJSON_IsObject(item) || !metadata_survives(item)) {
			return "metadata must be an object with unique keys and numbers below 2^53";
		}
		o->metadata_json = cJSON_PrintUnformatted(item);
		if (!o->metadata_json) { return "out of memory"; }
	} else if (!strcmp(key, "headers")) {
		return parse_headers(item, o);
	} else if (!strcmp(key, "auth")) {
		return parse_auth(item, o);
	} else {
		return "unknown field";
	}
	return NULL;
}

/* Returns NULL or why the object was refused. */
static const char *parse_object(const cJSON *obj, tap_options_t *o)
{
	const cJSON *item;

	cJSON_ArrayForEach(item, obj)
	{
		/* a repeated field is ambiguous */
		if (repeated_key(obj, item)) { return "duplicate field"; }
		const char *why = parse_field(item, o);
		if (why) { return why; }
	}
	return NULL;
}

int tap_options_parse(const char *json, tap_options_t *out, char *err, size_t errlen)
{
	const char *why = NULL;

	memset(out, 0, sizeof(*out));
	(void)snprintf(out->name, sizeof(out->name), "default");
	out->rate = 16000;

	if (json && *json) {
		size_t len = strnlen(json, TAP_OPTIONS_MAX + 1);
		if (len > TAP_OPTIONS_MAX) {
			why = "options too long";
		} else {
			cJSON *obj = tap_json_object(json, len);
			why = obj ? parse_object(obj, out) : "options must be one valid JSON object";
			wipe_tree(obj);
			cJSON_Delete(obj);
		}
	}
	if (!why && !out->metadata_json) {
		out->metadata_json = strdup("{}");
		if (!out->metadata_json) { why = "out of memory"; }
	}
	if (why) {
		tap_options_free(out);
		return fail(err, errlen, why);
	}
	return 0;
}

void tap_options_free(tap_options_t *o)
{
	if (!o) { return; }
	if (o->metadata_json) {
		explicit_bzero(o->metadata_json, strlen(o->metadata_json));
		free(o->metadata_json);
	}
	/* the whole struct: the bearer and header values (cookies, API keys) are secrets */
	explicit_bzero(o, sizeof(*o));
}

/* Dot separated labels, none empty and none made of hyphens alone. */
static int labels_ok(const char *host)
{
	for (;;) {
		size_t n = strcspn(host, ".");

		if (strspn(host, "-") >= n) { return 0; } /* also true when n is 0 */
		if (!host[n]) { return 1; }
		host += n + 1;
	}
}

/* host[:port] with no userinfo, n bytes. port is left alone when absent. */
static int parse_authority(const char *a, size_t n, char host[256], int *port)
{
	const char *rest;
	size_t hlen, i;
	long value = 0;

	if (n && a[0] == '[') {
		const char *end = memchr(a, ']', n);
		struct in6_addr addr;

		hlen = end ? (size_t)(end - a - 1) : 0;
		if (hlen == 0 || hlen >= INET6_ADDRSTRLEN) { return -1; }
		memcpy(host, a + 1, hlen);
		host[hlen] = '\0';
		if (inet_pton(AF_INET6, host, &addr) != 1) { return -1; }
		rest = end + 1;
	} else {
		rest = memchr(a, ':', n);
		hlen = rest ? (size_t)(rest - a) : n;
		if (hlen == 0 || hlen >= 256) { return -1; }
		memcpy(host, a, hlen);
		host[hlen] = '\0';
		if (strspn(host, HOST_CHARS) != hlen || !labels_ok(host)) { return -1; }
		rest = a + hlen;
	}

	n -= (size_t)(rest - a);
	if (n == 0) { return 0; }
	/* digits by hand: strtol would also accept spaces and a sign */
	if (rest[0] != ':' || n < 2 || n > 6) { return -1; }
	for (i = 1; i < n; i++) {
		if (rest[i] < '0' || rest[i] > '9') { return -1; }
		value = value * 10 + (rest[i] - '0');
	}
	if (value < 1 || value > 65535) { return -1; }
	*port = (int)value;
	return 0;
}

int tap_url_parse(const char *url, tap_url_t *out, char *err, size_t errlen)
{
	const char *why;

	memset(out, 0, sizeof(*out));
	if (!url || strnlen(url, TAP_URL_MAX + 1) > TAP_URL_MAX) {
		why = "URL missing or too long";
	} else if (!in_range(url, 0x21, 0x7e, 0)) {
		why = "URL has whitespace, control or non-ASCII bytes";
	} else if (strchr(url, '#')) {
		why = "URL must not have a fragment";
	} else if (strncmp(url, "ws://", 5) != 0 && strncmp(url, "wss://", 6) != 0) {
		why = "URL must start with ws:// or wss://";
	} else {
		out->tls = url[2] == 's';
		out->port = out->tls ? 443 : 80;
		const char *p = url + (out->tls ? 6 : 5);
		size_t n = strcspn(p, "/?");

		if (memchr(p, '@', n)) {
			why = "credentials in the URL are not allowed";
		} else if (parse_authority(p, n, out->host, &out->port)) {
			why = "invalid host or port";
		} else {
			(void)snprintf(out->path, sizeof(out->path), "%s%s", p[n] == '/' ? "" : "/", p + n);
			return 0;
		}
	}
	memset(out, 0, sizeof(*out));
	return fail(err, errlen, why);
}

int tap_url_same_origin(const char *a, const char *b)
{
	tap_url_t ua, ub;

	if (tap_url_parse(a, &ua, NULL, 0) || tap_url_parse(b, &ub, NULL, 0)) { return 0; }
	return ua.tls == ub.tls && ua.port == ub.port && !strcasecmp(ua.host, ub.host);
}

void tap_url_redact(const char *url, char *out, size_t outlen)
{
	const char *host, *tail, *at = NULL, *p;
	char name[256];
	size_t scheme, i;
	int port;

	if (!outlen) { return; }
	out[0] = '\0';
	if (!url) { return; }
	if (strnlen(url, TAP_URL_MAX + 1) > TAP_URL_MAX) {
		(void)snprintf(out, outlen, "...");
		return;
	}

	/* Also runs on URLs the parser refused, so anything unclear is hidden. */
	scheme = strspn(url, SCHEME_CHARS);
	scheme = strncmp(url + scheme, "://", 3) ? 0 : scheme + 3;
	host = url + scheme;
	if (!scheme && strchr(url, '@')) {
		(void)snprintf(out, outlen, "...");
		return;
	}
	if (scheme) {
		size_t auth = strcspn(host, "/?#");
		for (p = host; p < host + auth; p++) {
			if (*p == '@') { at = p; }
		}
		p = host + auth;
		if (at) {
			auth -= (size_t)(at + 1 - host);
			host = at + 1;
		}
		/* A later '@' is fine in a path, but it is also what a password holding / ? or # looks like.
		 * Only trust it when what precedes is a real host with no port: "user:123" looks like both. */
		port = 0;
		if (strchr(p, '@') && (parse_authority(host, auth, name, &port) || port)) {
			(void)snprintf(out, outlen, "%.*s...", (int)scheme, url);
			return;
		}
	}
	tail = host + strcspn(host, "?#");
	(void)snprintf(out, outlen, "%.*s%.*s%s", (int)scheme, url, (int)(tail - host), host,
				   *tail == '?'	  ? "?..."
				   : *tail == '#' ? "#..."
								  : "");
	for (i = 0; out[i]; i++) {
		if ((unsigned char)out[i] < 0x21 || (unsigned char)out[i] > 0x7e) { out[i] = '?'; }
	}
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
