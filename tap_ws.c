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
 * tap_ws.c -- libwebsockets client, service thread and tap lifetime
 *
 */

/* Everything here except tap_ws_wake, tap_ws_poke, tap_alloc and tap_state_name runs on the one lws
 * service thread, or on the load/unload thread while that thread is not running. lws is built with
 * LWS_MAX_SMP 1: one service thread, and lws_cancel_service is the only call other threads make. */
#include "tap_ws.h"
#include "tap_proto.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <libwebsockets.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define TAP_PROTOCOL "audio-tap" /* our lws protocol entry; the offered subprotocol is set per connect */
#define TICK_US (20 * LWS_US_PER_MS)
#define RELOAD_WAIT_US (5 * 1000000)
/* The client handshake is built in this buffer: request line, path (2 KiB), bearer (4 KiB) and up to
 * 16 headers of 1 KiB. lib/roles/http/client/client-http.c lws_generate_client_handshake. */
#define SERV_BUF 32768
/* Largest single write: a start message with 16 KiB of options and its own fields. */
#define SCRATCH (LWS_PRE + 32768)
/* Socket send buffer: 0.4 s of 16 kHz stereo. The kernel doubles it for its own bookkeeping. */
#define TAP_SNDBUF 32768
/* Host name lookups run here, never on the service thread. Fixed, so a flood of starts cannot make more. */
#define TAP_RESOLVERS 4
/* TLS 1.2: forward secrecy (ECDHE) and an AEAD cipher only */
#define TLS12_CIPHERS                                                                                                  \
	"ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384:"                         \
	"ECDHE-RSA-AES256-GCM-SHA384:ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305"
/* server_message events per tap and second; the rest are counted and dropped */
#define TAP_SERVER_EVENTS_PER_S 20

_Static_assert(TAP_HDR_LEN + 48000 / 50 * 2 * 2 <= SCRATCH - LWS_PRE, "the largest audio frame fits");
_Static_assert(TAP_OPTIONS_MAX + 4 * TAP_TEXT_MAX + 1024 <= SCRATCH - LWS_PRE, "the largest start fits");
_Static_assert(4 * ((TAP_CRED_MAX + 2) / 3) <= TAP_BEARER_MAX,
			   "Basic and its base64 fit where Bearer and its token do");

struct tap_vhost {
	struct lws_vhost *vh;
	SSL_CTX *tls;	/* ours: lws never frees a provided context */
	unsigned users; /* connections bound to it */
	tap_vhost_t *next;
};

/* ASKED: waiting for the service thread. BUSY: it is building the vhost. ABANDONED: the asker gave up while it
 * was BUSY; the service thread then drops the vhost and wipes and frees the config. */
typedef enum { RELOAD_IDLE, RELOAD_ASKED, RELOAD_BUSY, RELOAD_ABANDONED, RELOAD_OK, RELOAD_FAILED } reload_t;

static struct {
	struct lws_context *ctx;
	switch_thread_t *thread;
	atomic_int running;
	/* Service thread only once it runs. The head is the vhost new connections use. */
	tap_vhost_t *vhosts;
	unsigned vhost_seq;
	lws_sorted_usec_list_t tick;
	int module_locked; /* holds a read lock on the module so `unload` without -f is refused */
	int inited;		   /* the reload mutex and cond exist */
	unsigned char scratch[SCRATCH];
	tap_node_t *snap[TAP_MAX_TAPS_LIMIT];
	/* Reload hand-off, guarded by reload_mutex. */
	pthread_mutex_t reload_mutex;
	pthread_cond_t reload_cond;
	tap_conf_t *reload_conf;
	reload_t reload;
	char reload_err[128];
} ws;

/* A lookup. Listed in dns.queue (waiting) or dns.done (answered) under dns.mutex; while a resolver works on it,
 * that resolver owns it. Only the service thread reads or writes t, and frees requests. */
struct tap_dns {
	tap_dns_t *next;
	tap_t *t; /* NULL once its tap stopped waiting: the answer is dropped */
	char host[256];
	int rc; /* getaddrinfo's */
	unsigned naddr;
	char addrs[TAP_DNS_ADDRS][48];
};

static struct {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	tap_dns_t *queue, *done; /* guarded by mutex */
	int stop;				 /* guarded by mutex */
	pthread_t threads[TAP_RESOLVERS];
	int started; /* threads to join; start and stop only */
	int inited;	 /* mutex and cond exist */
} dns;

/* lws's own keepalive is off: the tap sends its own pings, to measure RTT and apply ping-timeout-s.
 * lib/core-net/wsi-timeout.c _lws_validity_confirmed_role: a zero hangup time disables it. The policy
 * is kept by pointer on every wsi, so it lives as long as the module. */
static const lws_retry_bo_t no_validity = {0};

static int ws_callback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len);
static void service_pass(void);
static void conn_end(tap_t *t, struct lws *wsi, const char *why);
static void dns_cancel(tap_t *t);

static const struct lws_protocols protocols[] = {
	{TAP_PROTOCOL, ws_callback, 0, 4096, 0, NULL, 0},
	LWS_PROTOCOL_LIST_TERM,
};

static uint64_t now_ms(void) { return tap_mono_us() / 1000; }

static void lws_log(int level, const char *line)
{
	/* lws lines end in a newline already. Only errors and warnings are enabled: lower levels print
	 * handshake headers, the bearer token among them. */
	switch_log_printf(SWITCH_CHANNEL_LOG, level == LLL_ERR ? SWITCH_LOG_ERROR : SWITCH_LOG_WARNING, "lws: %s", line);
}

/* ------------------------------------------------------------------------------------------------ */
/* Tap memory */

tap_t *tap_alloc(size_t ring_frames, int rate, int channels)
{
	size_t frame_bytes = tap_capture_frame_bytes(rate, channels);
	size_t ring = tap_buffer_mem_size(frame_bytes, ring_frames);
	/* the frame being built goes after the ring, aligned for int16_t */
	size_t off = (ring + 15) & ~(size_t)15;
	tap_t *t;

	if (!frame_bytes || !ring || off < ring) { return NULL; }
	t = calloc(1, sizeof(*t));
	if (!t) { return NULL; }
	/* malloc gives the max_align_t alignment the ring needs */
	t->mem = malloc(off + frame_bytes);
	if (!t->mem || pthread_mutex_init(&t->mutex, NULL)) {
		free(t->mem);
		free(t);
		return NULL;
	}
	t->ring = tap_buffer_init(t->mem, ring, frame_bytes, ring_frames);
	(void)tap_capture_init(&t->cap, rate, channels, (int16_t *)(void *)(t->mem + off), frame_bytes);
	t->frame_bytes = frame_bytes;
	t->channels = channels;
	t->rtt_ms = -1;
	t->last_seq_sent = -1;
	t->state = t->pub_state = TAP_ST_NEW;
	return t;
}

void tap_discard(tap_t *t)
{
	tap_rx_free(&t->rx);
	tap_options_free(&t->opt);
	pthread_mutex_destroy(&t->mutex);
	free(t->mem);
	/* metadata and headers can hold secrets too, and the path may carry a token */
	explicit_bzero(t, sizeof(*t));
	free(t);
}

const char *tap_state_name(const tap_t *t)
{
	switch (t->pub_state) {
	case TAP_ST_NEW:
		return "connecting";
	case TAP_ST_RESOLVING:
	case TAP_ST_CONNECTING:
		return t->pub_connected_once ? "reconnecting" : "connecting";
	case TAP_ST_OPEN:
		return "connected";
	case TAP_ST_BACKOFF:
		return "reconnecting";
	case TAP_ST_DRAINING:
	case TAP_ST_CLOSING:
		return "stopping";
	case TAP_ST_DONE:
	default:
		return "stopped";
	}
}

/* ------------------------------------------------------------------------------------------------ */
/* Small helpers */

static void set_state(tap_t *t, tap_state_t s)
{
	t->state = s;
	pthread_mutex_lock(&t->mutex);
	t->pub_state = s;
	t->pub_connected_once = t->established_once;
	pthread_mutex_unlock(&t->mutex);
}

static void set_error(tap_t *t, const char *why)
{
	pthread_mutex_lock(&t->mutex);
	(void)snprintf(t->last_error, sizeof(t->last_error), "%s", why);
	pthread_mutex_unlock(&t->mutex);
}

/* Fires an event whose body is a JSON object built from key/value pairs. */
static void fire_obj(const tap_t *t, const char *what, cJSON *obj)
{
	char *json = obj ? cJSON_PrintUnformatted(obj) : NULL;

	tap_fire(t, what, json ? json : "{}");
	switch_safe_free(json);
	cJSON_Delete(obj);
}

static cJSON *obj_reason(const char *reason)
{
	cJSON *o = cJSON_CreateObject();

	if (o) { cJSON_AddStringToObject(o, "reason", reason); }
	return o;
}

static uint64_t frames_dropped(tap_t *t)
{
	uint64_t n;

	pthread_mutex_lock(&t->mutex);
	n = tap_buffer_dropped(t->ring);
	pthread_mutex_unlock(&t->mutex);
	return n + atomic_load(&t->drain_dropped);
}

static void kill_conn(tap_t *t)
{
	/* LWS_TO_KILL_ASYNC: closed from the event loop, never inside this call.
	 * include/libwebsockets/lws-timeout-timer.h */
	if (t->wsi) { lws_set_timeout(t->wsi, PENDING_TIMEOUT_USER_OK, LWS_TO_KILL_ASYNC); }
}

static void want_write(tap_t *t)
{
	if (t->wsi && (t->state == TAP_ST_OPEN || t->state == TAP_ST_DRAINING || t->state == TAP_ST_CLOSING)) {
		lws_callback_on_writable(t->wsi);
	}
}

/* ------------------------------------------------------------------------------------------------ */
/* Vhosts: one per TLS configuration. A reload makes a new one; the old one goes when unused, because
 * lws_vhost_destroy closes the connections bound to it (lib/core-net/vhost.c lws_vhost_destroy). */

/* The client TLS context. Built here rather than by lws: lws's own OpenSSL set-up comes with
 * LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT, and with it lws_context_destroy calls OPENSSL_cleanup()
 * (lib/tls/openssl/openssl-tls.c lws_context_deinit_ssl_library), which would end TLS for the whole
 * FreeSWITCH process at `unload mod_audio_tap`. lws uses a provided context as it is and never frees it
 * (lib/tls/tls-client.c lws_context_init_client_ssl); it still sets SSL_VERIFY_PEER and the hostname
 * check on every connection (lib/tls/openssl/openssl-client.c lws_ssl_client_bio_create). */
/* An encrypted key would make OpenSSL ask on the console, blocking the thread: refuse it instead. */
/* The signature is OpenSSL's pem_password_cb. */
/* cppcheck-suppress constParameterCallback */
static int no_passphrase(char *buf, int size, int rwflag, void *u) { return 0; }

int tap_open_checked(const char *path, int secret, const char **why)
{
	struct stat st;
	/* O_NONBLOCK: opening a FIFO for reading would otherwise wait for a writer. A regular file reads as usual. */
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);

	*why = NULL;
	if (fd < 0) {
		*why = "cannot be read";
	} else if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		*why = "is not a file";
	} else if (secret && (st.st_mode & S_IRWXO)) {
		*why = "must not be accessible to other users";
	}
	if (*why && fd >= 0) {
		close(fd);
		fd = -1;
	}
	return fd;
}

/* Every TLS file is read from the descriptor that was checked: OpenSSL never opens a path of ours itself, so a
 * file swapped in after the check, or a FIFO, is never read. */
static FILE *open_pem(const char *path, int secret, const char **why)
{
	int fd = tap_open_checked(path, secret, why);
	FILE *f = fd >= 0 ? fdopen(fd, "r") : NULL;

	if (!f && fd >= 0) {
		close(fd);
		*why = "cannot be read";
	}
	/* unbuffered: stdio would keep what it read, the key among it, in a buffer it frees without wiping */
	if (f) { setvbuf(f, NULL, _IONBF, 0); }
	return f;
}

/* ssl-cacert-file: every certificate in it becomes a trust anchor, as SSL_CTX_load_verify_locations does. */
static int use_ca(const SSL_CTX *ctx, const char *path, const char **why)
{
	X509_STORE *store = SSL_CTX_get_cert_store(ctx);
	FILE *f = open_pem(path, 0, why);
	X509 *x;
	int n = 0;

	if (!f) { return 0; }
	while ((x = PEM_read_X509_AUX(f, NULL, no_passphrase, NULL))) {
		n += X509_STORE_add_cert(store, x) == 1;
		X509_free(x);
	}
	fclose(f);
	ERR_clear_error(); /* the end of the file reads as an error */
	if (!n) { *why = "holds no certificate"; }
	return n > 0;
}

/* ssl-cert-path: the leaf, then its chain, as SSL_CTX_use_certificate_chain_file does. */
static int use_chain(SSL_CTX *ctx, const char *path, const char **why)
{
	FILE *f = open_pem(path, 0, why);
	X509 *x;
	int ok;

	if (!f) { return 0; }
	x = PEM_read_X509_AUX(f, NULL, no_passphrase, NULL);
	ok = x && SSL_CTX_use_certificate(ctx, x) == 1 && SSL_CTX_clear_chain_certs(ctx) == 1;
	X509_free(x);
	while (ok && (x = PEM_read_X509(f, NULL, no_passphrase, NULL))) {
		ok = SSL_CTX_add0_chain_cert(ctx, x) == 1;
		if (!ok) { X509_free(x); }
	}
	fclose(f);
	ERR_clear_error();
	if (!ok) { *why = "holds no usable certificate"; }
	return ok;
}

/* The client key, from the checked descriptor. */
static int use_key(SSL_CTX *ctx, const char *path, const char **why)
{
	FILE *f = open_pem(path, 1, why);
	EVP_PKEY *key;
	int ok;

	if (!f) { return 0; }
	key = PEM_read_PrivateKey(f, NULL, no_passphrase, NULL);
	fclose(f);
	ok = key && SSL_CTX_use_PrivateKey(ctx, key) == 1;
	if (!ok) { *why = "cannot be loaded"; }
	EVP_PKEY_free(key);
	return ok;
}

static SSL_CTX *tls_new(const tap_conf_t *c, char *err, size_t errlen)
{
	SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
	const char *why = NULL, *file_why = NULL;
	char file_err[96] = "";

	if (ctx) { SSL_CTX_set_default_passwd_cb(ctx, no_passphrase); }
	if (!ctx) {
		why = "cannot create a TLS context";
	} else if (!SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)) {
		why = "cannot require TLS 1.2";
	} else if (!SSL_CTX_set_cipher_list(ctx, TLS12_CIPHERS)) {
		/* TLS 1.2 only: TLS 1.3 suites are set apart (SSL_CTX_set_ciphersuites) and keep OpenSSL's defaults */
		why = "cannot set the TLS 1.2 cipher suites";
	} else if (c->tls_ca_file[0] ? !use_ca(ctx, c->tls_ca_file, &file_why) : !SSL_CTX_set_default_verify_paths(ctx)) {
		/* a configured CA is the only trust anchor; otherwise the system store */
		(void)snprintf(file_err, sizeof(file_err), "ssl-cacert-file %s", file_why ? file_why : "cannot be loaded");
		why = file_err;
	} else if (c->tls_client_cert[0] && !use_chain(ctx, c->tls_client_cert, &file_why)) {
		(void)snprintf(file_err, sizeof(file_err), "ssl-cert-path %s", file_why);
		why = file_err;
	} else if (c->tls_client_cert[0] && !use_key(ctx, c->tls_client_key, &file_why)) {
		(void)snprintf(file_err, sizeof(file_err), "ssl-key-path %s", file_why);
		why = file_err;
	} else if (c->tls_client_cert[0] && SSL_CTX_check_private_key(ctx) != 1) {
		why = "ssl-cert-path and ssl-key-path do not match";
	}
	if (why) {
		(void)snprintf(err, errlen, "%s", why);
		ERR_clear_error();
		SSL_CTX_free(ctx);
		return NULL;
	}
	SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
	SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
	return ctx;
}

static tap_vhost_t *vhost_new(const tap_conf_t *c, char *err, size_t errlen)
{
	struct lws_context_creation_info info;
	char name[32];
	tap_vhost_t *v = calloc(1, sizeof(*v));

	if (!v) {
		(void)snprintf(err, errlen, "out of memory");
		return NULL;
	}
	v->tls = tls_new(c, err, errlen);
	if (!v->tls) {
		free(v);
		return NULL;
	}
	memset(&info, 0, sizeof(info));
	(void)snprintf(name, sizeof(name), "audio_tap-%u", ++ws.vhost_seq);
	info.vhost_name = name; /* copied: lib/core-net/vhost.c lws_create_vhost */
	info.port = CONTEXT_PORT_NO_LISTEN;
	info.protocols = protocols;
	info.provided_client_ssl_ctx = v->tls;
	v->vh = lws_create_vhost(ws.ctx, &info);
	if (!v->vh) {
		(void)snprintf(err, errlen, "cannot create the lws vhost");
		SSL_CTX_free(v->tls);
		free(v);
		return NULL;
	}
	return v;
}

static void vhost_free(tap_vhost_t *v)
{
	lws_vhost_destroy(v->vh);
	SSL_CTX_free(v->tls);
	free(v);
}

/* Destroys vhosts that are no longer current and have no connection. */
static void vhost_gc(void)
{
	tap_vhost_t **pp = &ws.vhosts;

	if (!*pp) { return; }
	pp = &(*pp)->next;
	while (*pp) {
		tap_vhost_t *v = *pp;

		if (v->users) {
			pp = &v->next;
			continue;
		}
		*pp = v->next;
		vhost_free(v);
	}
}

static void reload_service(void)
{
	tap_vhost_t *v;
	tap_conf_t *conf;
	char err[128] = "";

	pthread_mutex_lock(&ws.reload_mutex);
	if (ws.reload != RELOAD_ASKED) {
		pthread_mutex_unlock(&ws.reload_mutex);
		return;
	}
	/* from here the asker may give up, but no longer free conf */
	ws.reload = RELOAD_BUSY;
	conf = ws.reload_conf;
	pthread_mutex_unlock(&ws.reload_mutex);
	v = vhost_new(conf, err, sizeof(err));
	pthread_mutex_lock(&ws.reload_mutex);
	if (ws.reload == RELOAD_ABANDONED) {
		/* the asker answered -ERR: this reload must change nothing, and its secrets go */
		ws.reload_conf = NULL;
		ws.reload = RELOAD_IDLE;
		pthread_cond_broadcast(&ws.reload_cond);
		pthread_mutex_unlock(&ws.reload_mutex);
		if (v) { vhost_free(v); }
		explicit_bzero(conf, sizeof(*conf));
		free(conf);
		return;
	}
	if (v) {
		v->next = ws.vhosts;
		ws.vhosts = v;
	}
	ws.reload = v ? RELOAD_OK : RELOAD_FAILED;
	(void)snprintf(ws.reload_err, sizeof(ws.reload_err), "%s", err);
	pthread_cond_broadcast(&ws.reload_cond);
	pthread_mutex_unlock(&ws.reload_mutex);
}

/* ------------------------------------------------------------------------------------------------ */
/* Connection state */

static void finish(tap_t *t)
{
	char reason[TAP_REASON_MAX];
	size_t left;

	dns_cancel(t);
	set_state(t, TAP_ST_DONE);
	/* the media callback prunes the bug at its next frame; a hangup has closed it already */
	atomic_store(&t->finished, 1);
	tap_reg_retire(&tap_globals.reg, &t->node);
	pthread_mutex_lock(&t->mutex);
	left = tap_buffer_count(t->ring);
	(void)snprintf(reason, sizeof(reason), "%s", t->stop_reason[0] ? t->stop_reason : "stopped");
	pthread_mutex_unlock(&t->mutex);
	/* audio that never left counts as dropped */
	TAP_COUNT(t, drain_dropped, left);
	if (!t->stopped_fired) {
		t->stopped_fired = 1;
		cJSON *o = obj_reason(reason);

		if (o) {
			cJSON_AddNumberToObject(o, "frames_sent", (double)atomic_load(&t->frames_sent));
			cJSON_AddNumberToObject(o, "frames_dropped", (double)frames_dropped(t));
		}
		fire_obj(t, "stopped", o);
		switch_log_printf(SWITCH_CHANNEL_UUID_LOG(t->node.uuid), SWITCH_LOG_INFO, "audio_tap %s stopped: %s\n",
						  t->node.name, reason);
	}
	if (!t->conn_released) {
		t->conn_released = 1;
		tap_reg_release(&t->node, TAP_HOLD_CONN);
	}
}

static int stop_requested(tap_t *t)
{
	int stop;

	pthread_mutex_lock(&t->mutex);
	stop = t->stop_requested;
	pthread_mutex_unlock(&t->mutex);
	/* the bug is gone: the call is over, never connect again */
	return stop || (atomic_load(&t->node.released) & TAP_HOLD_BUG);
}

/* ------------------------------------------------------------------------------------------------ */
/* Host name lookups */

static void *resolver_run(void *arg)
{
	pthread_mutex_lock(&dns.mutex);
	for (;;) {
		struct addrinfo hints, *res = NULL, *ai;
		tap_dns_t *d;

		while (!dns.stop && !dns.queue) { pthread_cond_wait(&dns.cond, &dns.mutex); }
		if (dns.stop) { break; }
		d = dns.queue;
		dns.queue = d->next;
		pthread_mutex_unlock(&dns.mutex);
		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_UNSPEC;
		hints.ai_socktype = SOCK_STREAM;
		d->rc = getaddrinfo(d->host, NULL, &hints, &res);
		for (ai = d->rc ? NULL : res; ai && d->naddr < TAP_DNS_ADDRS; ai = ai->ai_next) {
			const void *a =
				ai->ai_family == AF_INET	? (const void *)&((struct sockaddr_in *)(void *)ai->ai_addr)->sin_addr
				: ai->ai_family == AF_INET6 ? (const void *)&((struct sockaddr_in6 *)(void *)ai->ai_addr)->sin6_addr
											: NULL;

			if (a && inet_ntop(ai->ai_family, a, d->addrs[d->naddr], sizeof(d->addrs[0]))) { d->naddr++; }
		}
		if (res) { freeaddrinfo(res); }
		pthread_mutex_lock(&dns.mutex);
		d->next = dns.done;
		dns.done = d;
		pthread_mutex_unlock(&dns.mutex);
		/* the context outlives this thread: tap_ws_stop joins it first */
		lws_cancel_service(ws.ctx);
		pthread_mutex_lock(&dns.mutex);
	}
	pthread_mutex_unlock(&dns.mutex);
	return arg;
}

/* Service thread: t no longer waits for its lookup. A queued one goes; a running or answered one is dropped
 * when it comes back. */
static void dns_cancel(tap_t *t)
{
	tap_dns_t **pp, *d = t->dns;

	if (!d) { return; }
	t->dns = NULL;
	d->t = NULL;
	pthread_mutex_lock(&dns.mutex);
	for (pp = &dns.queue; *pp && *pp != d; pp = &(*pp)->next) {}
	if (*pp) {
		*pp = d->next;
	} else {
		d = NULL;
	}
	pthread_mutex_unlock(&dns.mutex);
	free(d);
}

static void open_conn(tap_t *t, uint64_t now, const char *address);
static void conn_failed_now(tap_t *t, const char *why);

/* Service thread: asks a resolver for t's host. Every new connection to a name looks it up again. */
static void dns_submit(tap_t *t)
{
	tap_dns_t *d = calloc(1, sizeof(*d)), **pp;

	t->naddr = t->addr_next = 0;
	t->filter_error[0] = '\0';
	t->filter_refused = 0;
	if (!d) {
		conn_failed_now(t, "dns: out of memory");
		return;
	}
	(void)snprintf(d->host, sizeof(d->host), "%s", t->url.host);
	d->t = t;
	t->dns = d;
	t->deadline_ms = now_ms() + (uint64_t)t->connect_timeout_ms;
	set_state(t, TAP_ST_RESOLVING);
	pthread_mutex_lock(&dns.mutex);
	for (pp = &dns.queue; *pp; pp = &(*pp)->next) {}
	*pp = d;
	pthread_cond_signal(&dns.cond);
	pthread_mutex_unlock(&dns.mutex);
}

/* Service thread: hands answered lookups to their taps. */
static void dns_answers(uint64_t now)
{
	tap_dns_t *d, *next;

	pthread_mutex_lock(&dns.mutex);
	d = dns.done;
	dns.done = NULL;
	pthread_mutex_unlock(&dns.mutex);
	for (; d; d = next) {
		tap_t *t = d->t;

		next = d->next;
		if (t) {
			t->dns = NULL;
			if (d->rc || !d->naddr) {
				char why[TAP_ERROR_MAX];

				(void)snprintf(why, sizeof(why), "dns: %s", d->rc ? gai_strerror(d->rc) : "no address");
				conn_failed_now(t, why);
			} else {
				memcpy(t->addrs, d->addrs, sizeof(t->addrs));
				t->naddr = d->naddr;
				t->addr_next = 0;
				open_conn(t, now, t->addrs[0]);
			}
		}
		free(d);
	}
}

/* Starts the resolvers. Load thread, before the service thread. */
static int dns_start(void)
{
	if (pthread_mutex_init(&dns.mutex, NULL)) { return -1; }
	if (pthread_cond_init(&dns.cond, NULL)) {
		pthread_mutex_destroy(&dns.mutex);
		return -1;
	}
	dns.inited = 1;
	for (dns.started = 0; dns.started < TAP_RESOLVERS; dns.started++) {
		if (pthread_create(&dns.threads[dns.started], NULL, resolver_run, NULL)) { return -1; }
	}
	return 0;
}

/* Ends the resolvers. A lookup in progress is waited for: getaddrinfo cannot be cut short, and its thread
 * runs this module's code. Bounded by the resolver's own timeouts (resolv.conf). */
static void dns_join(void)
{
	int i;

	if (!dns.inited) { return; }
	pthread_mutex_lock(&dns.mutex);
	dns.stop = 1;
	pthread_cond_broadcast(&dns.cond);
	pthread_mutex_unlock(&dns.mutex);
	for (i = 0; i < dns.started; i++) { pthread_join(dns.threads[i], NULL); }
	dns.started = 0;
}

/* Frees what is left. Taps no longer point at any request (finish cancels). */
static void dns_free(void)
{
	tap_dns_t *d;

	if (!dns.inited) { return; }
	dns_join();
	while ((d = dns.queue)) {
		dns.queue = d->next;
		free(d);
	}
	while ((d = dns.done)) {
		dns.done = d->next;
		free(d);
	}
	pthread_cond_destroy(&dns.cond);
	pthread_mutex_destroy(&dns.mutex);
	memset(&dns, 0, sizeof(dns));
}

static int numeric_host(const char *h)
{
	unsigned char b[16];

	return inet_pton(AF_INET, h, b) == 1 || inet_pton(AF_INET6, h, b) == 1;
}

static void connect_now(tap_t *t, uint64_t now)
{
	/* the next address of one attempt is part of that attempt */
	uint64_t at = t->addr_retry ? now : tap_window_admit(&t->window, now, TAP_CONNECTS_PER_MIN);

	t->addr_retry = 0;
	if (at > now) {
		t->next_connect_ms = at;
		set_state(t, TAP_ST_BACKOFF);
		return;
	}
	if (numeric_host(t->url.host)) {
		open_conn(t, now, t->url.host);
	} else if (t->addr_next < t->naddr) {
		/* the next address from the same lookup, after a failed one */
		open_conn(t, now, t->addrs[t->addr_next]);
	} else {
		dns_submit(t);
	}
}

/* Connects t to address, a numeric IPv4 or IPv6 address. The certificate check, SNI and Host header take
 * i.host, the name from the URL (lib/tls/openssl/openssl-client.c lws_ssl_client_bio_create,
 * lib/roles/http/client/client-http.c lws_generate_client_handshake), never the address. */
static void open_conn(tap_t *t, uint64_t now, const char *address)
{
	struct lws_client_connect_info i;
	struct lws *wsi;

	memset(&i, 0, sizeof(i));
	i.context = ws.ctx;
	i.vhost = ws.vhosts->vh;
	i.address = address;
	i.port = t->url.port;
	i.path = t->url.path;
	i.host = t->authority;
	/* Never a flag that skips certificate or hostname checks. A redirect could take the bearer token to
	 * another host, so it is a failure instead. */
	i.ssl_connection = (t->tls ? LCCSCF_USE_SSL : 0) | LCCSCF_HTTP_NO_FOLLOW_REDIRECT;
	i.protocol = t->opt.subprotocol == TAP_SUB_DRACHTIO ? "audio.drachtio.org" : "audio-tap.v1";
	i.local_protocol_name = TAP_PROTOCOL;
	i.retry_and_idle_policy = &no_validity;
	i.opaque_user_data = t;
	t->vh = ws.vhosts;
	t->vh->users++;
	t->conn_live = 1;
	t->filter_error[0] = '\0';
	t->filter_refused = 0;
	t->need_start = t->need_announce = t->ping_due = t->stop_sent = t->close_due = 0;
	t->deadline_ms = now + (uint64_t)t->connect_timeout_ms;
	set_state(t, TAP_ST_CONNECTING);
	wsi = lws_client_connect_via_info(&i);
	/* A failure can be reported from inside the call; the returned pointer then means nothing. */
	if (!t->conn_live) { return; }
	if (wsi) {
		t->wsi = wsi;
		return;
	}
	/* lib/core-net/client/connect.c: NULL without a callback when no wsi could be made */
	conn_end(t, NULL, "connect failed");
}

static void begin_drain(tap_t *t, uint64_t now)
{
	set_state(t, TAP_ST_DRAINING);
	t->deadline_ms = now + TAP_DRAIN_MS;
	/* a receiver that reads nothing never makes the socket writable: cut it off after this */
	t->hard_deadline_ms = t->deadline_ms + TAP_CLOSE_MS;
	/* the receiver asked to stop: no more audio */
	t->drained = t->server_stopped ? TAP_DRAIN_FRAMES : 0;
	want_write(t);
}

/* The end of a connection, reported once whichever callback comes first. */
static void conn_end(tap_t *t, struct lws *wsi, const char *why)
{
	tap_fail_t cls = tap_fail_class(why);
	int was_open =
		t->established_once && (t->state == TAP_ST_OPEN || t->state == TAP_ST_DRAINING || t->state == TAP_ST_CLOSING);
	char reason[TAP_ERROR_MAX];
	uint32_t delay;

	if (!t->conn_live) { return; }
	t->conn_live = 0;
	if (wsi) { lws_set_opaque_user_data(wsi, NULL); }
	t->wsi = NULL;
	if (t->vh) {
		t->vh->users--;
		t->vh = NULL;
	}
	if (t->filter_error[0]) {
		(void)snprintf(reason, sizeof(reason), "%s", t->filter_error);
		cls = t->filter_refused ? TAP_FAIL_REFUSED : TAP_FAIL_NETWORK;
	} else {
		(void)snprintf(reason, sizeof(reason), "%s", why);
	}
	if (t->stop_sent || t->server_stopped || stop_requested(t)) {
		finish(t);
		return;
	}
	if (!was_open && !t->filter_error[0] && cls == TAP_FAIL_NETWORK && t->addr_next + 1 < t->naddr) {
		/* the next address of the same lookup, at once and unreported: lws does the same with a name it
		 * looked up itself (lib/core-net/client/connect3.c, dns_sorted_list) */
		t->addr_next++;
		t->addr_retry = 1;
		t->next_connect_ms = now_ms();
		set_state(t, TAP_ST_BACKOFF);
		return;
	}
	set_error(t, reason);
	t->failures++;
	if (was_open) {
		fire_obj(t, "disconnect", obj_reason(reason));
		switch_log_printf(SWITCH_CHANNEL_UUID_LOG(t->node.uuid), SWITCH_LOG_WARNING,
						  "audio_tap %s disconnected from %s: %s\n", t->node.name, t->url_redacted, reason);
	} else {
		atomic_fetch_add(&tap_globals.connect_failures, 1);
		/* TLS and refused handshakes: logged once per tap, as they will not change on their own */
		if (cls == TAP_FAIL_REFUSED ? !t->refused_logged : !t->network_logged) {
			switch_log_printf(SWITCH_CHANNEL_UUID_LOG(t->node.uuid), SWITCH_LOG_WARNING,
							  "audio_tap %s cannot connect to %s: %s\n", t->node.name, t->url_redacted, reason);
			if (cls == TAP_FAIL_REFUSED) {
				t->refused_logged = 1;
			} else {
				t->network_logged = 1;
			}
		}
	}
	delay = tap_backoff_ms(t->failures, cls, (uint32_t)t->reconnect_min_ms, (uint32_t)t->reconnect_max_ms,
						   tap_rand(&t->rnd));
	/* the next connection looks the name up again */
	t->naddr = t->addr_next = 0;
	if (!was_open) {
		cJSON *o = obj_reason(reason);

		if (o) { cJSON_AddNumberToObject(o, "retry_ms", delay); }
		fire_obj(t, "connect_failed", o);
	}
	t->next_connect_ms = now_ms() + delay;
	set_state(t, TAP_ST_BACKOFF);
}

/* A connection attempt that failed before lws had a wsi for it: reported like any other. */
static void conn_failed_now(tap_t *t, const char *why)
{
	t->conn_live = 1;
	conn_end(t, NULL, why);
}

static void established(tap_t *t, struct lws *wsi)
{
	uint64_t now = now_ms();
	int reconnect = t->established_once, announce;
	size_t i, kept = 0;
	cJSON *o;

	t->wsi = wsi;
	t->established_once = 1;
	t->naddr = t->addr_next = 0; /* a reconnect looks the name up again */
	t->failures = 0;
	t->network_logged = t->refused_logged = 0;
	t->last_pong_ms = now;
	t->next_ping_ms = now + (uint64_t)t->ping_interval_ms;
	t->drained = 0;
	set_state(t, TAP_ST_OPEN);
	pthread_mutex_lock(&t->mutex);
	/* After a start that reached a receiver, what is missing lies before the oldest queued frame. */
	if (t->start_written) { tap_buffer_mark_gap(t->ring); }
	/* Queued pause and resume events are replaced by the latest one, sent right after start. */
	for (i = 0; i < t->ev_count; i++) {
		tap_ev_t ev = t->events[(t->ev_head + i) % TAP_EVENTS_MAX];

		if (ev.kind != TAP_EV_PAUSE && ev.kind != TAP_EV_RESUME) {
			t->events[(t->ev_head + kept) % TAP_EVENTS_MAX] = ev;
			kept++;
		}
	}
	t->ev_count = kept;
	announce = t->ever_paused;
	t->last_error[0] = '\0';
	pthread_mutex_unlock(&t->mutex);
	t->need_start = 1;
	t->need_announce = announce && t->opt.subprotocol == TAP_SUB_V1;
	o = cJSON_CreateObject();
	if (o) {
		cJSON_AddStringToObject(o, "url", t->url_redacted);
		cJSON_AddStringToObject(o, "subprotocol",
								t->opt.subprotocol == TAP_SUB_DRACHTIO ? "audio.drachtio.org" : "audio-tap.v1");
	}
	if (reconnect) {
		TAP_COUNT(t, reconnects, 1);
		fire_obj(t, "reconnect", o);
	} else {
		fire_obj(t, "connect", o);
	}
	lws_callback_on_writable(wsi);
}

/* The server must select the offered subprotocol. libwebsockets accepts a handshake that selects none
 * and keeps the pre-bound protocol: lib/roles/ws/client-ws.c lws_client_ws_upgrade, the
 * WSI_TOKEN_PROTOCOL check. The header table is still attached here (it is detached after this
 * callback). */
static int filter(tap_t *t, struct lws *wsi)
{
	const char *want = t->opt.subprotocol == TAP_SUB_DRACHTIO ? "audio.drachtio.org" : "audio-tap.v1";
	char got[64];
	int n = lws_hdr_copy(wsi, got, sizeof(got), WSI_TOKEN_PROTOCOL);

	if (n <= 0 || strcmp(got, want) != 0) {
		(void)snprintf(t->filter_error, sizeof(t->filter_error), "server did not select subprotocol %s", want);
		t->filter_refused = 1;
		return -1;
	}
	return 0;
}

/* lws checks the certificate against the Host value cut at its first colon (lib/tls/openssl/openssl-client.c
 * lws_ssl_client_bio_create): for "[::1]:8443" that is "[". So for an IPv6 address in the URL, the module
 * checks the leaf itself at depth 0: it must name exactly that address (X509_check_ip_asc), whatever lws's
 * own check said, so a certificate for "[" is refused too. Only then is lws's name mismatch cleared. Chain,
 * signature, time and every other check stay as OpenSSL decided. 1: refuse. lws honours both answers:
 * lib/tls/openssl/openssl-client.c OpenSSL_client_verify_callback. */
static int ipv6_name_check(const tap_t *t, X509_STORE_CTX *x)
{
	int err = X509_STORE_CTX_get_error(x);

	if (!strchr(t->url.host, ':') || X509_STORE_CTX_get_error_depth(x) != 0) { return 0; }
	if (X509_check_ip_asc(X509_STORE_CTX_get0_cert(x), t->url.host, 0) != 1) {
		X509_STORE_CTX_set_error(x, X509_V_ERR_IP_ADDRESS_MISMATCH);
		return 1;
	}
	if (err == X509_V_ERR_HOSTNAME_MISMATCH || err == X509_V_ERR_IP_ADDRESS_MISMATCH) {
		X509_STORE_CTX_set_error(x, X509_V_OK);
	}
	return 0;
}

static int append_headers(tap_t *t, struct lws *wsi, unsigned char **p, size_t len)
{
	unsigned char *end = *p + len;
	char auth[TAP_BEARER_MAX + 8];
	size_t i;
	int rc = 0;

	if (t->opt.bearer[0]) {
		int n = snprintf(auth, sizeof(auth), "Bearer %s", t->opt.bearer);

		rc = lws_add_http_header_by_name(wsi, (const unsigned char *)"authorization:", (const unsigned char *)auth, n,
										 p, end);
		explicit_bzero(auth, sizeof(auth));
	} else if (t->cred[0]) {
		int n = lws_b64_encode_string(t->cred, (int)strlen(t->cred), auth + 6, (int)sizeof(auth) - 6);

		memcpy(auth, "Basic ", 6);
		rc = n < 0 ? -1
				   : lws_add_http_header_by_name(
						 wsi, (const unsigned char *)"authorization:", (const unsigned char *)auth, n + 6, p, end);
		explicit_bzero(auth, sizeof(auth));
	}
	for (i = 0; !rc && i < t->opt.header_count; i++) {
		char name[TAP_HNAME_MAX + 2];

		(void)snprintf(name, sizeof(name), "%s:", t->opt.headers[i].name);
		rc = lws_add_http_header_by_name(wsi, (const unsigned char *)name,
										 (const unsigned char *)t->opt.headers[i].value,
										 (int)strlen(t->opt.headers[i].value), p, end);
	}
	if (rc) {
		(void)snprintf(t->filter_error, sizeof(t->filter_error), "handshake headers too large");
		t->filter_refused = 1;
	}
	return rc ? -1 : 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* Writing */

static int write_buf(tap_t *t, unsigned char *buf, size_t n, enum lws_write_protocol type)
{
	if (lws_write(t->wsi, buf, n, type) < (int)n) {
		(void)snprintf(t->filter_error, sizeof(t->filter_error), "write failed");
		return -1;
	}
	return 0;
}

static int write_text(tap_t *t, char *json)
{
	size_t n = json ? strlen(json) : 0;
	int rc;

	if (!json || n > SCRATCH - LWS_PRE) {
		switch_safe_free(json);
		(void)snprintf(t->filter_error, sizeof(t->filter_error), "message could not be built");
		return -1;
	}
	memcpy(ws.scratch + LWS_PRE, json, n);
	free(json);
	rc = write_buf(t, ws.scratch + LWS_PRE, n, LWS_WRITE_TEXT);
	if (!rc) { TAP_COUNT(t, bytes_sent, n); }
	return rc;
}

static char *build_start(tap_t *t)
{
	tap_start_t s;

	if (t->opt.subprotocol == TAP_SUB_DRACHTIO) { return strdup(t->opt.metadata_json); }
	memset(&s, 0, sizeof(s));
	s.tap = t->opt.name;
	s.call_uuid = t->node.uuid;
	s.sip_call_id = t->sip_call_id;
	s.caller = t->caller;
	s.callee = t->callee;
	s.started_at = t->started_at;
	s.metadata_json = t->opt.metadata_json;
	s.layout[0] = t->layout[0];
	s.layout[1] = t->layout[1];
	s.rate = t->opt.rate;
	s.channels = t->channels;
	s.resumed = t->start_written;
	s.last_seq = t->start_written ? t->last_seq_sent : -1;
	return tap_msg_start(&s);
}

static char *build_event(const tap_ev_t *ev)
{
	static const char *const names[] = {"pause", "resume", "dtmf", "hold", "unhold"}; /* static ok: constant */
	char extra[64];

	if (ev->kind == TAP_EV_DTMF) {
		(void)snprintf(extra, sizeof(extra), "{\"digit\":\"%c\",\"duration_ms\":%u}", ev->digit, ev->duration_ms);
		return tap_msg_event(names[ev->kind], ev->ts_ms, extra);
	}
	return tap_msg_event(names[ev->kind], ev->ts_ms, NULL);
}

static int on_writeable(tap_t *t)
{
	const int v1 = t->opt.subprotocol == TAP_SUB_V1;
	unsigned char *pcm = ws.scratch + LWS_PRE + TAP_HDR_LEN;
	int have_ev = 0, have_frame = 0, more;
	uint32_t seq = 0;
	uint64_t ts = 0;
	uint8_t flags = 0;
	tap_ev_t ev;

	if (t->close_due) {
		/* stop is out: close with 1000 */
		lws_close_reason(t->wsi, LWS_CLOSE_STATUS_NORMAL, NULL, 0);
		return -1;
	}
	if (t->need_start) {
		t->need_start = 0;
		if (write_text(t, build_start(t))) { return -1; }
		t->start_written = 1;
		goto next;
	}
	if (t->ping_due) {
		t->ping_due = 0;
		t->ping_sent_us = tap_mono_us();
		if (write_buf(t, ws.scratch + LWS_PRE, 0, LWS_WRITE_PING)) { return -1; }
		goto next;
	}
	if (t->need_announce) {
		t->need_announce = 0;
		pthread_mutex_lock(&t->mutex);
		ev = t->latest_pr;
		pthread_mutex_unlock(&t->mutex);
		if (write_text(t, build_event(&ev))) { return -1; }
		goto next;
	}
	/* One critical section decides between an event and a frame, so a resume event queued before the
	 * first frame after it is always sent first. */
	pthread_mutex_lock(&t->mutex);
	if (t->ev_count) {
		ev = t->events[t->ev_head];
		t->ev_head = (t->ev_head + 1) % TAP_EVENTS_MAX;
		t->ev_count--;
		have_ev = v1;
	} else if (t->state != TAP_ST_DRAINING || t->drained < TAP_DRAIN_FRAMES) {
		have_frame = tap_buffer_pop(t->ring, pcm, &seq, &ts, &flags);
	}
	pthread_mutex_unlock(&t->mutex);
	if (have_ev) {
		if (write_text(t, build_event(&ev))) { return -1; }
	} else if (have_frame) {
		unsigned char *buf = pcm;
		size_t n = t->frame_bytes;

		if (v1) {
			tap_hdr_t h = {TAP_PROTO_VERSION, flags, seq, ts};

			buf -= TAP_HDR_LEN;
			n += TAP_HDR_LEN;
			tap_hdr_encode(buf, &h);
		}
		/* lws_write needs LWS_PRE bytes of headroom before buf: both starts leave at least that. */
		if (write_buf(t, buf, n, LWS_WRITE_BINARY)) { return -1; }
		t->last_seq_sent = seq;
		TAP_COUNT(t, frames_sent, 1);
		TAP_COUNT(t, bytes_sent, n);
		if (t->state == TAP_ST_DRAINING) { t->drained++; }
	} else if (t->state == TAP_ST_DRAINING && !t->stop_sent) {
		char reason[TAP_REASON_MAX];

		pthread_mutex_lock(&t->mutex);
		(void)snprintf(reason, sizeof(reason), "%s", t->stop_reason[0] ? t->stop_reason : "api");
		pthread_mutex_unlock(&t->mutex);
		t->stop_sent = 1;
		t->close_due = 1;
		t->deadline_ms = now_ms() + TAP_CLOSE_MS;
		set_state(t, TAP_ST_CLOSING);
		/* frames_dropped includes what the drain could not send */
		if (v1) {
			uint64_t dropped;

			pthread_mutex_lock(&t->mutex);
			dropped = tap_buffer_dropped(t->ring) + tap_buffer_count(t->ring);
			pthread_mutex_unlock(&t->mutex);
			dropped += atomic_load(&t->drain_dropped);
			if (write_text(t, tap_msg_stop(reason, atomic_load(&t->frames_sent), dropped))) { return -1; }
		}
	}
next:
	pthread_mutex_lock(&t->mutex);
	more = t->ev_count || tap_buffer_count(t->ring);
	pthread_mutex_unlock(&t->mutex);
	if (more || t->need_start || t->need_announce || t->ping_due || t->close_due ||
		(t->state == TAP_ST_DRAINING && !t->stop_sent)) {
		lws_callback_on_writable(t->wsi);
	}
	return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* Reading */

static void on_server_text(tap_t *t, const char *msg, size_t len)
{
	char reason[TAP_REASON_MAX];

	switch (tap_srv_parse(msg, len, t->max_message_bytes, reason, sizeof(reason))) {
	case TAP_SRV_STOP:
		if (t->stop_sent || t->server_stopped) { break; }
		t->server_stopped = 1;
		atomic_fetch_add(&tap_globals.server_stops, 1);
		pthread_mutex_lock(&t->mutex);
		t->stop_requested = 1;
		/* the receiver expects its own stop answered with "server" */
		(void)snprintf(t->stop_reason, sizeof(t->stop_reason), "server");
		pthread_mutex_unlock(&t->mutex);
		/* a stopped tap no longer blocks a new one of the same name */
		tap_reg_retire(&tap_globals.reg, &t->node);
		atomic_store(&t->finished, 1);
		switch_log_printf(SWITCH_CHANNEL_UUID_LOG(t->node.uuid), SWITCH_LOG_INFO,
						  "audio_tap %s: receiver sent stop (%s)\n", t->node.name, reason[0] ? reason : "no reason");
		begin_drain(t, now_ms());
		break;
	case TAP_SRV_OTHER:
		TAP_COUNT(t, server_messages, 1);
		/* validated JSON, passed on whole for ESL listeners; never acted on. Capped per tap, so a receiver
		 * cannot flood FreeSWITCH's event queue. */
		if (tap_rate_allow(&t->msg_rate, now_ms(), TAP_SERVER_EVENTS_PER_S)) {
			tap_fire(t, "server_message", msg);
		} else {
			TAP_COUNT(t, server_events_dropped, 1);
		}
		break;
	case TAP_SRV_INVALID:
	default:
		TAP_COUNT(t, invalid_server_messages, 1);
		break;
	}
}

static void on_receive(tap_t *t, struct lws *wsi, const void *in, size_t len)
{
	if (lws_frame_is_binary(wsi)) {
		/* v1 is listen only. Counted, logged once, never acted on. */
		if (lws_is_final_fragment(wsi)) { TAP_COUNT(t, binary_rejected, 1); }
		if (!t->binary_logged) {
			t->binary_logged = 1;
			switch_log_printf(SWITCH_CHANNEL_UUID_LOG(t->node.uuid), SWITCH_LOG_WARNING,
							  "audio_tap %s: receiver sent binary data, ignored\n", t->node.name);
		}
		return;
	}
	switch (tap_rx_add(&t->rx, in, len, lws_is_final_fragment(wsi))) {
	case TAP_RX_DONE:
		on_server_text(t, t->rx.buf, t->rx.len);
		break;
	case TAP_RX_TOO_BIG:
	case TAP_RX_NOMEM:
		TAP_COUNT(t, invalid_server_messages, 1);
		break;
	default:
		break;
	}
}

static int ws_callback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len)
{
	tap_t *t;

	if (reason == LWS_CALLBACK_EVENT_WAIT_CANCELLED) {
		/* broadcast once per vhost and protocol: the work below is safe to repeat */
		service_pass();
		return 0;
	}
	t = wsi ? lws_get_opaque_user_data(wsi) : NULL;
	if (!t) { return 0; }
	switch (reason) {
	case LWS_CALLBACK_CONNECTING: {
		/* A small send buffer keeps backlog in the tap's ring, where it is bounded, dropped oldest first
		 * and counted, instead of seconds of audio hidden in the kernel. Setting it also stops autotuning. */
		int fd = (int)(intptr_t)in, size = TAP_SNDBUF;

		(void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
		return 0;
	}
	case LWS_CALLBACK_OPENSSL_PERFORM_SERVER_CERT_VERIFICATION:
		/* user is the X509_STORE_CTX; 0 keeps OpenSSL's verdict, non-zero refuses */
		return ipv6_name_check(t, user);
	case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER:
		return append_headers(t, wsi, in, len);
	case LWS_CALLBACK_CLIENT_FILTER_PRE_ESTABLISH:
		return filter(t, wsi);
	case LWS_CALLBACK_CLIENT_ESTABLISHED:
		established(t, wsi);
		return 0;
	case LWS_CALLBACK_CLIENT_WRITEABLE:
		return t->wsi == wsi ? on_writeable(t) : 0;
	case LWS_CALLBACK_CLIENT_RECEIVE:
		on_receive(t, wsi, in, len);
		return 0;
	case LWS_CALLBACK_CLIENT_RECEIVE_PONG:
		if (t->ping_sent_us) {
			pthread_mutex_lock(&t->mutex);
			t->rtt_ms = (int64_t)((tap_mono_us() - t->ping_sent_us) / 1000);
			pthread_mutex_unlock(&t->mutex);
		}
		t->last_pong_ms = now_ms();
		return 0;
	case LWS_CALLBACK_WS_PEER_INITIATED_CLOSE:
		if (len >= 2 && !t->filter_error[0]) {
			const unsigned char *c = in;

			(void)snprintf(t->filter_error, sizeof(t->filter_error), "receiver closed with %u",
						   (unsigned)((c[0] << 8) | c[1]));
		}
		return 0;
	case LWS_CALLBACK_CLIENT_CONNECTION_ERROR: {
		char why[TAP_ERROR_MAX];

		/* in is the error text, len its length (lib/core-net/close.c lws_inform_client_conn_fail) */
		(void)snprintf(why, sizeof(why), "%.*s", in ? (int)(len < sizeof(why) ? len : sizeof(why) - 1) : 0,
					   in ? (const char *)in : "");
		conn_end(t, wsi, why[0] ? why : "connection error");
		return 0;
	}
	case LWS_CALLBACK_CLIENT_CLOSED:
	case LWS_CALLBACK_WSI_DESTROY:
		conn_end(t, wsi, "connection closed");
		return 0;
	default:
		return 0;
	}
}

/* ------------------------------------------------------------------------------------------------ */
/* Service thread */

/* One look at a tap: start it, time it out, ping it, stop it or free it. */
static void step(tap_t *t, uint64_t now)
{
	int stop = stop_requested(t), more;
	uint64_t dropped;

	switch (t->state) {
	case TAP_ST_NEW:
	case TAP_ST_BACKOFF:
		if (stop) {
			finish(t);
		} else if (t->state == TAP_ST_NEW || now >= t->next_connect_ms) {
			connect_now(t, now);
		}
		break;
	case TAP_ST_RESOLVING:
		if (stop) {
			finish(t);
		} else if (now >= t->deadline_ms) {
			/* connect-timeout-ms covers the lookup too: a hung name never keeps a tap waiting longer. The lookup
			 * itself runs on until the resolver gives up, and keeps its thread until then. */
			dns_cancel(t);
			conn_failed_now(t, "dns timeout");
		}
		break;
	case TAP_ST_CONNECTING:
		if (stop) {
			kill_conn(t);
		} else if (now >= t->deadline_ms && !t->filter_error[0]) {
			(void)snprintf(t->filter_error, sizeof(t->filter_error), "connect timeout");
			kill_conn(t);
		}
		break;
	case TAP_ST_OPEN:
		if (stop) {
			begin_drain(t, now);
			break;
		}
		if (now - t->last_pong_ms > (uint64_t)t->ping_timeout_ms) {
			if (!t->filter_error[0]) {
				(void)snprintf(t->filter_error, sizeof(t->filter_error), "ping timeout");
				atomic_fetch_add(&tap_globals.ping_timeouts, 1);
				kill_conn(t);
			}
			break;
		}
		if (now >= t->next_ping_ms) {
			t->ping_due = 1;
			t->next_ping_ms = now + (uint64_t)t->ping_interval_ms;
		}
		pthread_mutex_lock(&t->mutex);
		more = t->ev_count || tap_buffer_count(t->ring);
		pthread_mutex_unlock(&t->mutex);
		if (more || t->ping_due) { want_write(t); }
		break;
	case TAP_ST_DRAINING:
		if (now >= t->hard_deadline_ms || now - t->last_pong_ms > (uint64_t)t->ping_timeout_ms) {
			/* never writable again: no stop can be sent, the call is over for this connection */
			if (!t->filter_error[0]) { (void)snprintf(t->filter_error, sizeof(t->filter_error), "drain timeout"); }
			kill_conn(t);
			break;
		}
		/* a receiver too slow to take the drain still gets its stop */
		if (now >= t->deadline_ms) { t->drained = TAP_DRAIN_FRAMES; }
		want_write(t);
		break;
	case TAP_ST_CLOSING:
		if (now >= t->deadline_ms) { kill_conn(t); }
		break;
	case TAP_ST_DONE:
	default:
		break;
	}

	/* overrun: at most once per second per tap, from here and never from the media thread */
	if (t->state == TAP_ST_DONE) { return; }
	dropped = frames_dropped(t);
	if (dropped > t->overrun_reported && now - t->last_overrun_ms >= 1000) {
		cJSON *o = cJSON_CreateObject();

		if (o) {
			cJSON_AddNumberToObject(o, "frames_dropped", (double)dropped);
			cJSON_AddNumberToObject(o, "new", (double)(dropped - t->overrun_reported));
		}
		t->overrun_reported = dropped;
		t->last_overrun_ms = now;
		fire_obj(t, "overrun", o);
	}
}

static void wakes(uint64_t now)
{
	tap_node_t *n = tap_reg_take_wakes(&tap_globals.reg);

	while (n) {
		tap_node_t *next = n->wake_next;

		tap_reg_woken(n);
		step((tap_t *)n, now);
		n = next;
	}
}

static void service_pass(void)
{
	reload_service();
	dns_answers(now_ms());
	wakes(now_ms());
}

/* A read lock on the module while taps exist: `unload` without -f then fails with "Module in use"
 * (src/switch_loadable_module.c do_shutdown, fail_if_busy). Taken and dropped on this thread only. */
static void module_lock(size_t taps)
{
	switch_thread_rwlock_t *rw = tap_globals.module ? tap_globals.module->rwlock : NULL;

	if (!rw) { return; }
	if (taps && !ws.module_locked && switch_thread_rwlock_tryrdlock(rw) == SWITCH_STATUS_SUCCESS) {
		ws.module_locked = 1;
	} else if (!taps && ws.module_locked) {
		switch_thread_rwlock_unlock(rw);
		ws.module_locked = 0;
	}
}

static void tick(lws_sorted_usec_list_t *sul)
{
	uint64_t now = now_ms();
	size_t count, i;

	service_pass();
	count = tap_reg_snapshot(&tap_globals.reg, ws.snap, TAP_MAX_TAPS_LIMIT);
	for (i = 0; i < count; i++) {
		tap_t *t = (tap_t *)ws.snap[i];

		step(t, now);
		if (t->state == TAP_ST_DONE && tap_reg_unlink_if_done(&tap_globals.reg, &t->node)) { tap_discard(t); }
	}
	vhost_gc();
	module_lock(tap_reg_count(&tap_globals.reg));
	if (atomic_load(&ws.running)) { lws_sul_schedule(ws.ctx, 0, &ws.tick, tick, TICK_US); }
}

static void *SWITCH_THREAD_FUNC service_run(switch_thread_t *thread, void *obj)
{
	lws_sul_schedule(ws.ctx, 0, &ws.tick, tick, TICK_US);
	while (atomic_load(&ws.running)) {
		if (lws_service(ws.ctx, 0) < 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
							  "audio_tap: lws_service failed: the service thread ends and taps no longer send\n");
			break;
		}
	}
	lws_sul_cancel(&ws.tick);
	module_lock(0);
	return NULL;
}

/* ------------------------------------------------------------------------------------------------ */
/* Other threads */

void tap_ws_poke(void)
{
	/* NULL until started and after stop; the media and API paths that call this end before stop */
	if (atomic_load(&ws.running)) { lws_cancel_service(ws.ctx); }
}

void tap_ws_wake(tap_t *t)
{
	if (tap_reg_wake(&tap_globals.reg, &t->node)) { tap_ws_poke(); }
}

switch_status_t tap_ws_reload(tap_conf_t *conf, char *err, size_t errlen)
{
	struct timespec until;
	int64_t ns;
	reload_t r;

	if (!atomic_load(&ws.running)) {
		(void)snprintf(err, errlen, "not running");
		return SWITCH_STATUS_FALSE;
	}
	/* the cond waits on CLOCK_MONOTONIC (tap_ws_start), so a wall clock step does not change the bound */
	clock_gettime(CLOCK_MONOTONIC, &until);
	ns = (int64_t)until.tv_nsec + (int64_t)RELOAD_WAIT_US * 1000;
	until.tv_sec += (time_t)(ns / 1000000000);
	until.tv_nsec = (long)(ns % 1000000000);
	pthread_mutex_lock(&ws.reload_mutex);
	/* one reload at a time, including one given up on that the service thread still builds */
	while (ws.reload != RELOAD_IDLE) {
		if (pthread_cond_timedwait(&ws.reload_cond, &ws.reload_mutex, &until)) { break; }
	}
	if (ws.reload != RELOAD_IDLE) {
		pthread_mutex_unlock(&ws.reload_mutex);
		(void)snprintf(err, errlen, "another reload is running");
		return SWITCH_STATUS_FALSE;
	}
	ws.reload_conf = conf;
	ws.reload = RELOAD_ASKED;
	lws_cancel_service(ws.ctx);
	while (ws.reload == RELOAD_ASKED || ws.reload == RELOAD_BUSY) {
		if (pthread_cond_timedwait(&ws.reload_cond, &ws.reload_mutex, &until)) { break; }
	}
	r = ws.reload;
	if (r == RELOAD_ASKED) {
		/* never taken: withdrawn, and the caller keeps conf */
		ws.reload = RELOAD_IDLE;
		ws.reload_conf = NULL;
		r = RELOAD_FAILED;
		(void)snprintf(err, errlen, "the service thread did not answer in time");
	} else if (r == RELOAD_BUSY) {
		/* taken: the service thread drops what it builds, and wipes and frees conf */
		ws.reload = RELOAD_ABANDONED;
		(void)snprintf(err, errlen, "the service thread did not answer in time");
	} else {
		(void)snprintf(err, errlen, "%s", ws.reload_err);
		ws.reload = RELOAD_IDLE;
		ws.reload_conf = NULL;
	}
	pthread_mutex_unlock(&ws.reload_mutex);
	return r == RELOAD_OK ? SWITCH_STATUS_SUCCESS : r == RELOAD_BUSY ? SWITCH_STATUS_TIMEOUT : SWITCH_STATUS_FALSE;
}

/* Frees whatever tap_ws_start made. The service thread must have ended. */
static void teardown(void)
{
	if (ws.ctx) {
		/* Closes what is still open. Its callbacks run here: conn_end marks those taps finished. */
		lws_context_destroy(ws.ctx);
		ws.ctx = NULL;
	}
	while (ws.vhosts) {
		tap_vhost_t *v = ws.vhosts;

		ws.vhosts = v->next;
		/* the context destroyed the vhosts; their TLS contexts are ours */
		SSL_CTX_free(v->tls);
		free(v);
	}
	dns_free();
	/* lws keeps the log function process wide: it must not point into unloaded code */
	lws_set_log_level(LLL_ERR | LLL_WARN, lwsl_emit_stderr);
	if (ws.inited) {
		pthread_cond_destroy(&ws.reload_cond);
		pthread_mutex_destroy(&ws.reload_mutex);
		ws.inited = 0;
	}
}

switch_status_t tap_ws_start(const tap_conf_t *conf)
{
	struct lws_context_creation_info info;
	switch_threadattr_t *attr = NULL;
	char err[128] = "";

	memset(&ws, 0, sizeof(ws));
	if (pthread_mutex_init(&ws.reload_mutex, NULL)) { return SWITCH_STATUS_FALSE; }
	{
		pthread_condattr_t ca;
		int bad = pthread_condattr_init(&ca);

		if (!bad) {
			bad = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) || pthread_cond_init(&ws.reload_cond, &ca);
			pthread_condattr_destroy(&ca);
		}
		if (bad) {
			pthread_mutex_destroy(&ws.reload_mutex);
			return SWITCH_STATUS_FALSE;
		}
	}
	ws.inited = 1;
	/* process wide, like every lws setting of this kind; restored by teardown */
	lws_set_log_level(LLL_ERR | LLL_WARN, lws_log);
	memset(&info, 0, sizeof(info));
	/* No LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT: see tls_new. FreeSWITCH has initialised OpenSSL. */
	info.options = LWS_SERVER_OPTION_EXPLICIT_VHOSTS;
	info.port = CONTEXT_PORT_NO_LISTEN;
	info.count_threads = 1;
	info.pt_serv_buf_size = SERV_BUF;
	ws.ctx = lws_create_context(&info);
	if (!ws.ctx) {
		(void)snprintf(err, sizeof(err), "cannot create the lws context");
	} else if (!(ws.vhosts = vhost_new(conf, err, sizeof(err)))) {
		/* err is set */
	} else if (dns_start()) {
		(void)snprintf(err, sizeof(err), "cannot start the resolver threads");
	} else {
		atomic_store(&ws.running, 1);
		switch_threadattr_create(&attr, tap_globals.pool);
		switch_threadattr_stacksize_set(attr, SWITCH_THREAD_STACKSIZE);
		if (switch_thread_create(&ws.thread, attr, service_run, NULL, tap_globals.pool) == SWITCH_STATUS_SUCCESS) {
			return SWITCH_STATUS_SUCCESS;
		}
		atomic_store(&ws.running, 0);
		ws.thread = NULL;
		(void)snprintf(err, sizeof(err), "cannot start the service thread");
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "audio_tap: %s\n", err);
	teardown();
	return SWITCH_STATUS_FALSE;
}

void tap_ws_stop(void)
{
	switch_status_t st;
	size_t count, i;
	tap_node_t *n;

	if (!ws.inited) { return; }
	if (ws.thread) {
		atomic_store(&ws.running, 0);
		lws_cancel_service(ws.ctx);
		switch_thread_join(&st, ws.thread);
		ws.thread = NULL;
	}
	/* resolvers call lws_cancel_service: they end before the context */
	dns_join();
	if (ws.ctx) {
		lws_context_destroy(ws.ctx);
		ws.ctx = NULL;
	}
	/* wake-ups nobody will serve: a queued tap is never unlinked */
	for (n = tap_reg_take_wakes(&tap_globals.reg); n;) {
		tap_node_t *next = n->wake_next;

		tap_reg_woken(n);
		n = next;
	}
	count = tap_reg_snapshot(&tap_globals.reg, ws.snap, TAP_MAX_TAPS_LIMIT);
	for (i = 0; i < count; i++) {
		tap_t *t = (tap_t *)ws.snap[i];

		if (t->state != TAP_ST_DONE) { finish(t); }
		if (tap_reg_unlink_if_done(&tap_globals.reg, &t->node)) { tap_discard(t); }
	}
	teardown();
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
