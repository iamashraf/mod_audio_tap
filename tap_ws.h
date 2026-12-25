/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* One tap is one media bug streaming to one WebSocket receiver.
 *
 * Threads:
 *  - media thread (the session's read path): the bug callback copies frames in under t->mutex;
 *  - API, dialplan and event threads: start, stop, pause, resume, status, under t->mutex;
 *  - one lws service thread: every connection, write, timer and free. Only it calls lws, except
 *    lws_cancel_service, which any thread may call. In tap_ws.c everything runs on it except: tap_ws_wake,
 *    tap_ws_poke, tap_ws_reload, tap_alloc, tap_discard, tap_state_name and tap_open_checked (caller's thread),
 *    tap_ws_start and tap_ws_stop (load and unload thread) and resolver_run (resolver threads).
 *  - one event thread (mod_audio_tap.c, tap_evq.h): fires every audio_tap:: event. tap_fire, called from any thread
 *    and never with a lock held, only copies the event into a bounded queue, so a blocked FreeSWITCH event queue
 *    stops this thread, never the service thread. Started before tap_ws_start and stopped after tap_ws_stop,
 *    because lws_context_destroy on the unload thread still fires stopped events.
 *  - TAP_RESOLVERS resolver threads (tap_ws.c): getaddrinfo for host names, so a slow lookup never holds up
 *    the service thread. A tap waits for its lookup at most connect-timeout-ms. A hung lookup keeps its thread
 *    until the resolver gives up, so with every thread hung, other names wait (and time out) too. They never touch a
 * tap: only their request, under the dns mutex while it is listed, and lws_cancel_service with no lock held. Lock
 * order: reg mutex, then t->mutex, then conf_mutex. Channel variables are written only on the service thread (or
 * tap_ws_stop, once that thread has ended), in order, so they need no lock of their own. Their writes take FreeSWITCH's
 * session locks (switch_core_session_locate and the channel's) with no module lock held. No reg, tap or conf lock is
 * held across a call into lws or FreeSWITCH, logging or event firing. The queue mutex (tap_evq.h) is a leaf: nothing is
 * called under it, and the event thread holds no module lock while it fires. The media thread only copies under
 * t->mutex. Lifetime: tap_reg.h. The tap is heap memory: the session pool would end with the session, while the
 * service thread may still be closing the connection. */
#ifndef TAP_WS_H
#define TAP_WS_H
#include <switch.h>

#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

#include "tap_buffer.h"
#include "tap_capture.h"
#include "tap_core.h"
#include "tap_options.h"
#include "tap_reg.h"

#define TAP_DRAIN_FRAMES 50 /* audio sent after stop: 1 s */
#define TAP_DRAIN_MS 2000
#define TAP_CLOSE_MS 2000
#define TAP_REASON_MAX 64 /* stop reasons and event names */
#define TAP_ERROR_MAX 160 /* last_error in status */
#define TAP_TEXT_MAX 256
#define TAP_RAW_BYTES (SWITCH_RECOMMENDED_BUFFER_SIZE * 2) /* see the bug callback */

typedef enum {
	TAP_ST_NEW,		   /* not connected yet */
	TAP_ST_RESOLVING,  /* a resolver thread looks the host name up */
	TAP_ST_CONNECTING, /* wsi exists, not established */
	TAP_ST_OPEN,
	TAP_ST_BACKOFF,	 /* waiting to connect again */
	TAP_ST_DRAINING, /* stopping: last audio, then stop */
	TAP_ST_CLOSING,	 /* stop sent, close under way */
	TAP_ST_DONE		 /* nothing left to send; waits for the holds to end */
} tap_state_t;

typedef struct tap_vhost tap_vhost_t;
typedef struct tap_dns tap_dns_t;
#define TAP_DNS_ADDRS 4 /* addresses kept from one lookup, tried in order */

/* Whether a conference holds a call muted or on hold, kept on the channel: it is freed with the call.
 * epoch and seq are guarded by the module's mute mutex; muted is also read by the media thread. */
typedef struct {
	uint64_t epoch; /* the module load that made it */
	uint64_t seq;	/* tap_mute_next */
	atomic_int muted;
} tap_mute_t;

typedef struct tap_s {
	tap_node_t node; /* first: a node is its tap */
	pthread_mutex_t mutex;

	/* Set at start, read only afterwards. */
	tap_options_t opt;			 /* secrets inside: wiped at free */
	char cred[TAP_CRED_MAX + 1]; /* secret: the config cred, set only when it goes to this URL */
	tap_url_t url;
	char url_redacted[TAP_URL_MAX + 1];
	char authority[300]; /* Host header: host[:port], brackets for IPv6 */
	int tls, channels;
	const char *layout[2];
	size_t frame_bytes;
	char started_at[40];
	char sip_call_id[TAP_TEXT_MAX], caller[TAP_TEXT_MAX], callee[TAP_TEXT_MAX];
	int ping_interval_ms, ping_timeout_ms, connect_timeout_ms, reconnect_min_ms, reconnect_max_ms, give_up_ms;
	size_t max_message_bytes;
	tap_mute_t *mute; /* the call's, in the session pool: only the media thread may follow it */

	/* Guarded by mutex. */
	tap_buffer_t *ring;
	tap_capture_t cap;
	int paused, held, ever_paused;
	tap_ev_t latest_pr; /* The latest pause or resume, sent again after a reconnect. */
	int muted, ever_muted;
	tap_ev_t latest_mute; /* The latest mute or unmute, sent again after a reconnect. */
	tap_ev_t events[TAP_EVENTS_MAX];
	size_t ev_head, ev_count;
	int stop_requested;
	char stop_reason[TAP_REASON_MAX]; /* hangup, api, server, shutdown, receiver_lost or error: variable and Reason
										 header */
	char stop_text[TAP_REASON_MAX];	  /* the reason an API stop gave: only the receiver and the event body see it */
	switch_media_bug_t *bug;		  /* NULL once closed */
	int bug_closed;					  /* CLOSE ran, or the bug was never added */
	int refused;					  /* the bug could not be added: the start failed, so no stopped event */
	int flush_bug;					  /* resumed: the media thread empties the bug before reading */
	tap_state_t pub_state;			  /* copy of state for status */
	int pub_connected_once;
	char last_error[TAP_ERROR_MAX];
	int64_t rtt_ms; /* -1 until a pong */

	/* Read by the media thread without the lock: once set it stays set. */
	atomic_int finished; /* the bug callback answers SWITCH_FALSE so the core prunes it */

	/* Counters: any thread reads, the owner adds. */
	atomic_uint_fast64_t frames_sent, bytes_sent, reconnects, events_dropped, dtmf_suppressed;
	atomic_uint_fast64_t server_messages, invalid_server_messages, binary_rejected, drain_dropped;
	atomic_uint_fast64_t server_events_dropped;

	/* Media thread only (the bug callback; CLOSE is its last use). */
	switch_audio_resampler_t *resampler;
	int resampler_from;
	int16_t raw[TAP_RAW_BYTES / sizeof(int16_t)];
	unsigned char *mem; /* ring and frame memory, one block */

	/* Service thread only. */
	tap_state_t state;
	struct lws *wsi;
	tap_vhost_t *vh;
	tap_dns_t *dns;				   /* the lookup this tap waits for, or NULL */
	char addrs[TAP_DNS_ADDRS][48]; /* from the last lookup: numeric, as lws takes them */
	unsigned naddr, addr_next;	   /* addr_next: the one to try next; naddr 0: look up again */
	int addr_retry;				   /* the next connect tries addr_next, as part of the same attempt */
	int conn_live;				   /* the current wsi has not reported its end yet */
	int established_once, start_written, need_start, need_announce, need_mute_announce;
	int ping_due, stop_sent, close_due;
	int server_stopped, conn_released, stopped_fired, refused_logged, network_logged, binary_logged;
	/* failed attempts and short connections in this outage; zero after one lasts TAP_STABLE_MS */
	unsigned failures;
	int gave_up;		   /* the tap gave up (budget or permanent error): finish reports failed, not stopped */
	int give_up_permanent; /* a 401, a 403 or a bad server certificate gives up at the first attempt */
	unsigned http_status;  /* of the handshake that just failed: set by the error callback, read by conn_end */
	int vars_started;	   /* the connecting variable is written */
	uint64_t gen;		   /* start number from tap_globals.next_gen, set before the tap is listed */
	tap_window_t window;
	uint64_t rnd;
	uint64_t down_since_ms; /* 0: reachable. Else when the receiver was lost, or the tap began for one never reached.
							 * An open connection clears it only after TAP_STABLE_MS open. */
	uint64_t open_since_ms; /* when the current or last connection opened */
	uint64_t next_connect_ms, deadline_ms, next_ping_ms, last_pong_ms, ping_sent_us, last_overrun_ms;
	uint64_t overrun_reported;
	uint64_t hard_deadline_ms; /* DRAINING: the connection is cut after this */
	tap_window_t msg_rate;	   /* server_message events this second */
	int64_t last_seq_sent;	   /* -1 before the first frame */
	unsigned drained;
	tap_rx_t rx;
	char filter_error[TAP_ERROR_MAX]; /* why we ended or refused a connection ourselves */
	int filter_refused;				  /* the server's answer was wrong: retry slowly */
	tap_ev_t announce_ev;			  /* latest_pr as it was when the connection opened */
	tap_ev_t announce_mute;			  /* latest_mute likewise */
} tap_t;

typedef struct {
	tap_reg_t reg;
	atomic_int accepting; /* new taps allowed */
	atomic_int dead;	  /* the service thread failed: no new taps */
	pthread_mutex_t conf_mutex;
	tap_conf_t conf; /* guarded by conf_mutex */
	switch_memory_pool_t *pool;
	switch_loadable_module_interface_t *module;

	/* Module totals, added to at the same time as each tap's own counter. */
	atomic_uint_fast64_t started, refused, frames_sent, frames_dropped, bytes_sent, reconnects, connect_failures;
	atomic_uint_fast64_t server_stops, server_messages, invalid_server_messages, binary_rejected, events_dropped;
	atomic_uint_fast64_t server_events_dropped;
	atomic_uint_fast64_t dtmf_suppressed, ping_timeouts, drain_dropped;
	atomic_uint_fast64_t format_errors; /* frames the media thread could not convert, dropped */
	atomic_uint_fast64_t media_calls, media_us_total, media_us_max; /* time in the media bug callback */
	atomic_uint_fast64_t mutes_applied, unmutes_applied, frames_silenced, disconnects, give_ups;
	atomic_int connected_taps;			 /* taps in TAP_ST_OPEN */
	atomic_int_fast64_t last_started_us; /* keeps started_at unique */
	atomic_uint_fast64_t next_gen;		 /* start numbers, seeded at load so a reload goes on above older ones */
	uint64_t mute_epoch;				 /* set at load: older tap_mute_t on a channel are not ours */
} tap_globals_t;

extern tap_globals_t tap_globals;

/* Adds to a tap counter and to the module total of the same name. Lock free: any thread. */
#define TAP_COUNT(t, field, n)                                                                                         \
	do {                                                                                                               \
		uint_fast64_t tap_count_n_ = (uint_fast64_t)(n);                                                               \
		atomic_fetch_add(&(t)->field, tap_count_n_);                                                                   \
		atomic_fetch_add(&tap_globals.field, tap_count_n_);                                                            \
	} while (0)

static inline uint64_t tap_mono_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

switch_status_t tap_ws_start(const tap_conf_t *conf);
/* Stops the service thread and frees what is left. Taps must have no bug by then. */
void tap_ws_stop(void);
/* Builds a vhost for conf's TLS material on the service thread and makes it the one new connections
 * use. Waits up to 5 s for the answer. conf must come from malloc. SWITCH_STATUS_TIMEOUT: the service
 * thread had already taken conf; it drops the vhost it builds and wipes and frees conf, so the reload
 * changes nothing. Any other answer leaves conf with the caller. */
switch_status_t tap_ws_reload(tap_conf_t *conf, char *err, size_t errlen);
/* Opens path for reading and checks the opened file: a regular file, and for a secret no access by other
 * users. The descriptor, or -1 with *why set. Any thread. */
int tap_open_checked(const char *path, int secret, const char **why);
/* Queues t for the service thread and wakes it. The caller holds the tap alive. */
void tap_ws_wake(tap_t *t);
/* Wakes the service thread without a tap. Any thread. */
void tap_ws_poke(void);
/* A tap with its ring and frame memory, or NULL. */
tap_t *tap_alloc(size_t ring_frames, int rate, int channels);
/* Frees a tap. Only for one never listed, or one tap_reg_unlink_if_done unlinked. */
void tap_discard(tap_t *t);
const char *tap_state_name(const tap_t *t); /* under t->mutex */

/* Queues audio_tap::<what> for t with json as the body, for the event thread. Never blocks. No locks may be held.
 * reason and state, if not NULL, are the Reason and State headers: the channel variable words (REFERENCE.md). */
void tap_fire(const tap_t *t, const char *what, const char *json, const char *reason, const char *state);
/* Sets the audio_tap_<name>_state and _stop_reason channel variables (either may be NULL; "" removes the
 * reason), if the call still exists. Service thread only (or tap_ws_stop, once it has ended). No locks may be held. */
void tap_set_vars(const tap_t *t, const char *state, const char *stop_reason);
#endif
