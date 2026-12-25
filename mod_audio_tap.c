/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* Threads, locks and lifetime rules are in tap_ws.h and tap_reg.h. */
#include "tap_evq.h"
#include "tap_probe.h"
#include "tap_proto.h"
#include "tap_ws.h"

#include <ctype.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef TAP_VERSION
#define TAP_VERSION "0.0.0"
#endif

#define CONF_FILE "audio_tap.conf"
#define BUG_NAME "audio_tap"
#define USAGE                                                                                                          \
	"<uuid> start <ws-url|default> [options-json] | <uuid> stop [name] [reason] | <uuid> pause [name] | "              \
	"<uuid> resume [name] | <uuid> status [name] | stats | version | reload"
#define APP_USAGE "<ws-url|default> [options-json]"
#define CMD_MAX (TAP_OPTIONS_MAX + TAP_URL_MAX + 512) /* the longest valid start, with room for the words */
#define TAPS_PER_CALL 16							  /* most taps an event on one call reaches */
#define SHUTDOWN_BUG_MS 10000  /* Every bug must have closed by then, or the module stays loaded. */
#define SHUTDOWN_DRAIN_MS 3000 /* stop messages and closes, then the rest is cut */
#define EVQ_MAX_ENTRIES 4096
#define EVQ_MAX_BYTES (16u << 20)				/* event bodies waiting, not their headers */
#define EVQ_KEEP_EXTRA (2 * TAP_MAX_TAPS_LIMIT) /* stopped and give_up over the caps: one of each per tap */

SWITCH_MODULE_LOAD_FUNCTION(mod_audio_tap_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_audio_tap_shutdown);
SWITCH_MODULE_DEFINITION(mod_audio_tap, mod_audio_tap_load, mod_audio_tap_shutdown, NULL);

tap_globals_t tap_globals;

static const char *const subclasses[] = {
	"audio_tap::connect", "audio_tap::connect_failed", "audio_tap::disconnect", "audio_tap::reconnect",
	"audio_tap::overrun", "audio_tap::server_message", "audio_tap::give_up",	"audio_tap::stopped"};

/* Outside tap_globals, so a load cannot wipe state that live bugs still use. */
static atomic_int stuck;

/* Event handlers, touched at load and shutdown only. */
static switch_event_node_t *dtmf_node, *hold_node, *unhold_node, *conference_node;
/* One reload at a time. Not recursive: reload() is not re-entered. */
static pthread_mutex_t api_reload_mutex = PTHREAD_MUTEX_INITIALIZER;

#define MUTE_KEY "audio_tap_mute"
/* Guards making a channel's tap_mute_t and its epoch and seq. No lock is taken while it is held, bar
 * FreeSWITCH's own for the channel and its pool. */
static pthread_mutex_t mute_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Under mute_mutex. The call's state, made on first use: not muted. */
static tap_mute_t *mute_state(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	tap_mute_t *m = switch_channel_get_private(channel, MUTE_KEY);

	if (!m || m->epoch != tap_globals.mute_epoch) {
		m = switch_core_session_alloc(session, sizeof(*m));
		m->epoch = tap_globals.mute_epoch;
		atomic_init(&m->muted, 0);
		switch_channel_set_private(channel, MUTE_KEY, m);
	}
	return m;
}

/* The call's mute state, first brought up to date from mod_conference when the channel is a member: events miss
 * mutes made before the load, silent joins and suppressed events. Blocks on conference locks, so only a start
 * calls it, never the media path, with no lock of this module held. */
static tap_mute_t *seeded_mute_state(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_stream_handle_t stream = {0};
	const char *name;
	char arg[512];
	tap_mute_t *m;
	uint64_t seq;
	int muted;

	pthread_mutex_lock(&mute_mutex);
	m = mute_state(session);
	seq = m->seq;
	pthread_mutex_unlock(&mute_mutex);
	if (!switch_channel_test_flag(channel, CF_CONFERENCE)) { return m; }
	name = switch_channel_get_variable_dup(channel, "conference_name", SWITCH_TRUE, -1);
	/* Anyone can set the variable: a name that would split into more words asks for every conference. */
	if (zstr(name) || !strncmp(name, "^^", 2) || strpbrk(name, " \t\r\n'\\") ||
		(size_t)snprintf(arg, sizeof(arg), "%s json_list compact", name) >= sizeof(arg)) {
		(void)snprintf(arg, sizeof(arg), "json_list compact");
	}
	SWITCH_STANDARD_STREAM(stream);
	switch_api_execute("conference", arg, NULL, &stream);
	muted = tap_conf_muted(stream.data, switch_core_session_get_uuid(session));
	switch_safe_free(stream.data);
	pthread_mutex_lock(&mute_mutex);
	/* An event that set the state during the query wins. seq stays, so later events still apply. */
	if (muted >= 0 && m->seq == seq) { atomic_store(&m->muted, muted); }
	pthread_mutex_unlock(&mute_mutex);
	return m;
}

/* Mute and hold of conference members, tracked from module load, tapped or not. Runs on an event thread. */
static void on_conference_event(switch_event_t *event)
{
	const char *uuid = switch_event_get_header(event, "Unique-ID");
	const char *action = switch_event_get_header(event, "Action");
	const char *speak = switch_event_get_header(event, "Speak"), *hold = switch_event_get_header(event, "Hold");
	const char *seq_text = switch_event_get_header(event, "Event-Sequence");
	switch_core_session_t *session;
	tap_mute_t *m;
	uint64_t seq;
	int muted;

	/* Conference events about no member carry none of these. */
	if (zstr(uuid) || !action || !speak || !hold) { return; }
	/* Frequent, and sent only by members who can speak: no news. */
	if (!strcmp(action, "start-talking") || !strcmp(action, "stop-talking")) { return; }
	seq = seq_text ? strtoull(seq_text, NULL, 10) : 0;
	session = switch_core_session_locate(uuid);
	if (!session) { return; }
	pthread_mutex_lock(&mute_mutex);
	m = mute_state(session);
	muted = tap_mute_next(atomic_load(&m->muted), &m->seq, action, speak, hold, seq);
	atomic_store(&m->muted, muted);
	pthread_mutex_unlock(&mute_mutex);
	switch_core_session_rwunlock(session);
}

/* Events wait here for event_run: switch_event_fire ends in a blocking queue push when FreeSWITCH's own queue is
 * full, and the callers (the lws service thread among them) must never wait on that. Static, so that the stats
 * of a stuck unload stay readable; event_start sets it up. */
static tap_evq_t evq;
static pthread_t evq_thread;

/* The only thread that fires audio_tap:: events. No module lock is held here. */
static void *event_run(void *arg)
{
	tap_evq_entry_t *e;

	(void)arg;
	while ((e = tap_evq_pop(&evq))) {
		switch_event_t *event = NULL;
		char name[64];

		(void)snprintf(name, sizeof(name), "audio_tap::%s", e->what);
		if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, name) == SWITCH_STATUS_SUCCESS) {
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Unique-ID", e->uuid);
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Tap-Name", e->name);
			if (e->reason) { switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Reason", e->reason); }
			if (e->state) { switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "State", e->state); }
			switch_event_add_body(event, "%s", e->body);
			switch_event_fire(&event);
		}
		free(e);
	}
	return NULL;
}

/* A plain pthread, as the resolvers: a FreeSWITCH thread would take a pool from the module pool. */
static switch_status_t event_start(void)
{
	if (tap_evq_init(&evq, EVQ_MAX_ENTRIES, EVQ_MAX_BYTES, EVQ_KEEP_EXTRA)) { return SWITCH_STATUS_FALSE; }
	if (pthread_create(&evq_thread, NULL, event_run, NULL)) {
		tap_evq_destroy(&evq);
		return SWITCH_STATUS_FALSE;
	}
	return SWITCH_STATUS_SUCCESS;
}

/* Fires what is queued, then ends the thread. If FreeSWITCH's queue is blocked, this waits for it. */
static void event_stop(void)
{
	tap_evq_close(&evq);
	pthread_join(evq_thread, NULL);
	tap_evq_destroy(&evq);
}

/* Never blocks. A full queue drops the event and counts it. Only stopped and give_up may go over the caps, and
 * only by EVQ_KEEP_EXTRA entries. */
void tap_fire(const tap_t *t, const char *what, const char *json, const char *reason, const char *state)
{
	(void)tap_evq_push(&evq, what, t->node.uuid, t->node.name, json, reason, state);
}

/* audio_tap_<name>_<what> on the channel; a NULL value removes it. */
static void set_var(switch_channel_t *channel, const tap_t *t, const char *what, const char *value)
{
	char var[TAP_KEY_NAME_MAX + 32];

	(void)snprintf(var, sizeof(var), "audio_tap_%s_%s", t->node.name, what);
	switch_channel_set_variable(channel, var, value);
}

void tap_set_vars(const tap_t *t, const char *state, const char *stop_reason)
{
	switch_core_session_t *session;
	tap_node_t *live;

	/* A retired tap must not overwrite the state a live tap of the same name has written. */
	live = NULL;
	if (tap_reg_is_retired(&tap_globals.reg, &t->node)) {
		live = tap_reg_get(&tap_globals.reg, t->node.uuid, t->node.name);
		if (live) { tap_reg_put(&tap_globals.reg, live); }
	}
	session = live && live != &t->node ? NULL : switch_core_session_locate(t->node.uuid);
	if (session) {
		switch_channel_t *channel = switch_core_session_get_channel(session);
		char var[TAP_KEY_NAME_MAX + 32];

		/* Only the network thread writes these, so read then write is safe. A newer tap of the name, even one that
		 * has finished, keeps its state. */
		(void)snprintf(var, sizeof(var), "audio_tap_%s_gen", t->node.name);
		if (tap_gen_current(switch_channel_get_variable(channel, var), t->gen)) {
			char gen[24];

			(void)snprintf(gen, sizeof(gen), "%llu", (unsigned long long)t->gen);
			switch_channel_set_variable(channel, var, gen);
			/* "" removes the variable. */
			if (stop_reason) { set_var(channel, t, "stop_reason", *stop_reason ? stop_reason : NULL); }
			if (state) { set_var(channel, t, "state", state); }
		}
		switch_core_session_rwunlock(session);
	}
}

/* Caller holds t->mutex. 0 if ev was dropped. */
static int queue_event(tap_t *t, tap_ev_t ev)
{
	unsigned dropped = 0;
	int queued;

	if (t->opt.subprotocol != TAP_SUB_V1) { return 1; }
	queued = tap_ev_push(t->events, t->ev_head, &t->ev_count, ev, &dropped);
	if (dropped) { TAP_COUNT(t, events_dropped, dropped); }
	return queued;
}

/* DTMF and hold on a tapped channel. Runs on an event thread. */
static void on_channel_event(switch_event_t *event)
{
	const char *uuid = switch_event_get_header(event, "Unique-ID");
	const int dtmf = event->event_id == SWITCH_EVENT_DTMF, hold = event->event_id == SWITCH_EVENT_CHANNEL_HOLD;
	tap_node_t *found[TAPS_PER_CALL];
	char digit = 0;
	uint32_t duration_ms = 0;
	size_t n, i;

	if (zstr(uuid)) { return; }
	/* Parse before any tap lock: the media thread waits on that lock. */
	if (dtmf) {
		const char *d = switch_event_get_header(event, "DTMF-Digit");
		const char *dur = switch_event_get_header(event, "DTMF-Duration");

		if (!d || !tap_dtmf_digit_ok(d[0]) || d[1]) { return; }
		digit = d[0];
		duration_ms = dur ? (uint32_t)(strtoul(dur, NULL, 10) / 8) : 0;
	}
	n = tap_reg_get_call(&tap_globals.reg, uuid, found, TAPS_PER_CALL);
	for (i = 0; i < n; i++) {
		tap_t *t = (tap_t *)found[i];
		int wake = 0;

		pthread_mutex_lock(&t->mutex);
		if (dtmf) {
			if (t->paused) {
				/* No digits while paused. */
				TAP_COUNT(t, dtmf_suppressed, 1);
			} else {
				tap_ev_t ev = {TAP_EV_DTMF, tap_capture_ms(&t->cap), digit, duration_ms};

				queue_event(t, ev);
				wake = 1;
			}
		} else if (t->held != hold) {
			tap_ev_t ev = {hold ? TAP_EV_HOLD : TAP_EV_UNHOLD, tap_capture_ms(&t->cap), 0, 0};

			/* Unchanged if dropped, so the receiver never gets an unhold without its hold. */
			if (queue_event(t, ev)) {
				t->held = hold;
				wake = 1;
			}
		}
		pthread_mutex_unlock(&t->mutex);
		if (wake) { tap_ws_wake(t); }
		tap_reg_put(&tap_globals.reg, &t->node);
	}
}

typedef struct {
	tap_t *t;
	int pushed;
	uint32_t gen; /* pause generation when this callback began */
	int stale;	  /* a pause or resume came in during the callback */
	TAP_PROBE_DECL(probe)
} push_ctx_t;

/* Under t->mutex, from tap_capture_feed. */
static void push_frame(void *ctx, const int16_t *frame, size_t bytes, uint64_t ts_ms)
{
	push_ctx_t *c = ctx;

	if (tap_buffer_push(c->t->ring, frame, bytes, ts_ms) == 1) { atomic_fetch_add(&tap_globals.frames_dropped, 1); }
	/* A mono-agent tap holds no caller audio, so a mute silences nothing in it. */
	if (c->t->muted && c->t->opt.mix != TAP_MIX_MONO_AGENT) { atomic_fetch_add(&tap_globals.frames_silenced, 1); }
	c->pushed = 1;
}

/* Copies one frame from the bug into the tap. 0 when the bug had none to give. */
static int bug_take(tap_t *t, switch_media_bug_t *bug, switch_bool_t fill, push_ctx_t *ctx)
{
	switch_frame_t frame = {0};
	const int16_t *pcm = t->raw;
	uint32_t channels, samples;
	switch_status_t status;
	int muted;

	frame.data = t->raw;
	/* Pass half the buffer: in stereo the bug read writes twice what it checks. */
	frame.buflen = sizeof(t->raw) / 2;
	TAP_PROBE_T0(read0);
	status = switch_core_media_bug_read(bug, &frame, fill);
	TAP_PROBE_ADD(&ctx->probe, read, read0);
	if (status != SWITCH_STATUS_SUCCESS || !frame.datalen) { return 0; }
	channels = frame.channels ? frame.channels : 1;
	/* a stereo codec in a mono mix: not a format this tap can carry. A mixed bug reads both sides apart. */
	if ((int)channels != (t->opt.mix == TAP_MIX_MIXED ? 2 : t->channels)) {
		atomic_fetch_add(&tap_globals.format_errors, 1);
		return 1;
	}
	samples = frame.datalen / 2 / channels;
	/* Read as late as possible, once per frame: the event and the silence below agree. */
	muted = atomic_load(&t->mute->muted);
	channels = (uint32_t)tap_pcm_own(t->raw, samples, t->opt.mix, muted);
	if ((int)frame.rate != t->opt.rate) {
		if (!t->resampler || t->resampler_from != (int)frame.rate) {
			/* The one allocation on this thread, never per frame. */
			TAP_PROBE_T0(create0);

			if (t->resampler) { switch_resample_destroy(&t->resampler); }
			status =
				switch_resample_create(&t->resampler, frame.rate, (uint32_t)t->opt.rate,
									   (uint32_t)(sizeof(t->raw) / sizeof(int16_t)), SWITCH_RESAMPLE_QUALITY, channels);
			TAP_PROBE_ADD(&ctx->probe, create, create0);
			if (status != SWITCH_STATUS_SUCCESS) {
				t->resampler = NULL;
				atomic_fetch_add(&tap_globals.format_errors, 1);
				return 0;
			}
			t->resampler_from = (int)frame.rate;
		}
		samples = switch_resample_process(t->resampler, t->raw, samples);
		pcm = t->resampler->to;
	}
	TAP_PROBE_T0(lock0);
	pthread_mutex_lock(&t->mutex);
	TAP_PROBE_ADD(&ctx->probe, lock, lock0);
	if (muted != t->muted) {
		tap_ev_t ev = {muted ? TAP_EV_MUTE : TAP_EV_UNMUTE, tap_capture_ms(&t->cap), 0, 0};

		/* Always queued: a full queue makes room for a mute or unmute. */
		t->muted = muted;
		atomic_fetch_add(muted ? &tap_globals.mutes_applied : &tap_globals.unmutes_applied, 1);
		t->ever_muted = 1;
		t->latest_mute = ev;
		queue_event(t, ev);
		ctx->pushed = 1;
	}
	/* Refuse audio read across a pause or resume: the generation changed since bug_read sampled it. */
	ctx->stale = tap_capture_feed_at(&t->cap, ctx->gen, pcm, samples, push_frame, ctx) != 0;
	pthread_mutex_unlock(&t->mutex);
	return !ctx->stale;
}

/* Keeps the longest media callback seen: evidence that the media thread is never held up. */
static void media_time(uint64_t began)
{
	uint_fast64_t us = (uint_fast64_t)(tap_mono_us() - began), max = atomic_load(&tap_globals.media_us_max);

	atomic_fetch_add(&tap_globals.media_calls, 1);
	atomic_fetch_add(&tap_globals.media_us_total, us);
	while (us > max && !atomic_compare_exchange_weak(&tap_globals.media_us_max, &max, us)) {}
}

static switch_bool_t bug_read(tap_t *t, switch_media_bug_t *bug)
{
	uint64_t began = tap_mono_us();
	push_ctx_t ctx;
	switch_codec_implementation_t impl = {0};
	int flush;

	memset(&ctx, 0, sizeof(ctx));
	ctx.t = t;
	/* finished: the receiver stopped the tap, or the service thread finished it. Returning false prunes the bug. */
	if (atomic_load(&t->finished)) { return SWITCH_FALSE; }
	TAP_PROBE_BEGIN(&ctx.probe);
	TAP_PROBE_T0(lock0);
	pthread_mutex_lock(&t->mutex);
	TAP_PROBE_ADD(&ctx.probe, lock, lock0);
	flush = t->flush_bug;
	t->flush_bug = 0;
	ctx.gen = tap_capture_gen(&t->cap);
	pthread_mutex_unlock(&t->mutex);
	/* Drop and count a packet larger than the buffer, or it piles up in the bug. So is a stereo codec in a
	 * mixed tap: its bug read cannot keep the two sides apart. */
	switch_core_session_get_read_impl(switch_core_media_bug_get_session(bug), &impl);
	if (impl.decoded_bytes_per_packet > sizeof(t->raw) / 2 ||
		(t->opt.mix == TAP_MIX_MIXED && impl.number_of_channels != 1)) {
		atomic_fetch_add(&tap_globals.format_errors, 1);
		switch_core_media_bug_flush(bug);
		return SWITCH_TRUE;
	}
	if (flush) {
		/* After a resume, flush the bug and the resampler: they hold paused audio. */
		switch_core_media_bug_flush(bug);
		if (t->resampler) { switch_resample_destroy(&t->resampler); }
	}
	/* Read until empty, also while paused, so paused audio never comes out later. */
	if (bug_take(t, bug, SWITCH_FALSE, &ctx)) {
		while (bug_take(t, bug, SWITCH_TRUE, &ctx)) {}
	}
	if (ctx.stale) {
		/* Empty what was read with the old generation's audio around it. */
		switch_core_media_bug_flush(bug);
		if (t->resampler) { switch_resample_destroy(&t->resampler); }
	}
	TAP_PROBE_T0(wake0);
	if (ctx.pushed) { tap_ws_wake(t); }
	TAP_PROBE_ADD(&ctx.probe, wake, wake0);
	TAP_PROBE_END(&ctx.probe);
	media_time(began);
	return SWITCH_TRUE;
}

#ifdef TAP_PROBE
#include <sys/resource.h>
#ifndef RUSAGE_THREAD
#define RUSAGE_THREAD 1
#endif

/* Test builds only; guarded by tap_probe_mutex. */
static pthread_mutex_t tap_probe_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct {
	uint64_t calls, over_1ms, over_10ms, over_50ms;
	tap_probe_t worst; /* the slowest callback, split up */
	tap_probe_t slow;  /* sums over the callbacks above 5 ms */
	uint64_t slow_calls;
} tap_probe_stats[2]; /* 0: taps, 1: the do-nothing control bug */

static uint64_t thread_cpu_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* Time this thread spent runnable but not running, µs (second field, ns). */
static uint64_t runq_us(void)
{
	unsigned long long run = 0, wait = 0;
	FILE *f = fopen("/proc/thread-self/schedstat", "r");

	if (f) {
		if (fscanf(f, "%llu %llu", &run, &wait) != 2) { wait = 0; }
		fclose(f);
	}
	return wait / 1000u;
}

void tap_probe_begin(tap_probe_ctx_t *p)
{
	struct rusage ru;

	memset(p, 0, sizeof(*p));
	getrusage(RUSAGE_THREAD, &ru);
	p->v0 = (uint64_t)ru.ru_nvcsw;
	p->iv0 = (uint64_t)ru.ru_nivcsw;
	p->runq0 = runq_us();
	p->cpu0 = thread_cpu_us();
	p->wall0 = tap_mono_us();
}

void tap_probe_end(tap_probe_ctx_t *p, int control)
{
	struct rusage ru;
	tap_probe_t *a = &p->acc;

	a->wall = tap_mono_us() - p->wall0;
	a->cpu = thread_cpu_us() - p->cpu0;
	a->runq = runq_us() - p->runq0;
	getrusage(RUSAGE_THREAD, &ru);
	a->vcsw = (uint64_t)ru.ru_nvcsw - p->v0;
	a->ivcsw = (uint64_t)ru.ru_nivcsw - p->iv0;
	pthread_mutex_lock(&tap_probe_mutex);
	tap_probe_stats[control].calls++;
	tap_probe_stats[control].over_1ms += a->wall > 1000;
	tap_probe_stats[control].over_10ms += a->wall > 10000;
	tap_probe_stats[control].over_50ms += a->wall > 50000;
	if (a->wall > tap_probe_stats[control].worst.wall) { tap_probe_stats[control].worst = *a; }
	if (a->wall > 5000) {
		tap_probe_t *s = &tap_probe_stats[control].slow;

		tap_probe_stats[control].slow_calls++;
		s->wall += a->wall, s->cpu += a->cpu, s->runq += a->runq, s->vcsw += a->vcsw, s->ivcsw += a->ivcsw;
		s->lock += a->lock, s->read += a->read, s->create += a->create, s->wake += a->wake;
	}
	pthread_mutex_unlock(&tap_probe_mutex);
}

static cJSON *probe_obj(const tap_probe_t *p)
{
	cJSON *o = cJSON_CreateObject();

	cJSON_AddNumberToObject(o, "wall_us", (double)p->wall);
	cJSON_AddNumberToObject(o, "cpu_us", (double)p->cpu);
	cJSON_AddNumberToObject(o, "runq_us", (double)p->runq);
	cJSON_AddNumberToObject(o, "voluntary_switches", (double)p->vcsw);
	cJSON_AddNumberToObject(o, "involuntary_switches", (double)p->ivcsw);
	cJSON_AddNumberToObject(o, "lock_us", (double)p->lock);
	cJSON_AddNumberToObject(o, "bug_read_us", (double)p->read);
	cJSON_AddNumberToObject(o, "resampler_create_us", (double)p->create);
	cJSON_AddNumberToObject(o, "wake_us", (double)p->wake);
	return o;
}

char *tap_probe_json(void)
{
	cJSON *o = cJSON_CreateObject();
	char *out;
	int i;

	pthread_mutex_lock(&tap_probe_mutex);
	for (i = 0; i < 2; i++) {
		cJSON *k = cJSON_AddObjectToObject(o, i ? "control" : "tap");

		cJSON_AddNumberToObject(k, "calls", (double)tap_probe_stats[i].calls);
		cJSON_AddNumberToObject(k, "over_1ms", (double)tap_probe_stats[i].over_1ms);
		cJSON_AddNumberToObject(k, "over_10ms", (double)tap_probe_stats[i].over_10ms);
		cJSON_AddNumberToObject(k, "over_50ms", (double)tap_probe_stats[i].over_50ms);
		cJSON_AddNumberToObject(k, "slow_calls", (double)tap_probe_stats[i].slow_calls);
		cJSON_AddItemToObject(k, "worst", probe_obj(&tap_probe_stats[i].worst));
		cJSON_AddItemToObject(k, "slow_sum", probe_obj(&tap_probe_stats[i].slow));
	}
	pthread_mutex_unlock(&tap_probe_mutex);
	out = cJSON_PrintUnformatted(o);
	cJSON_Delete(o);
	return out;
}

static switch_bool_t control_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	int16_t data[SWITCH_RECOMMENDED_BUFFER_SIZE];
	switch_frame_t frame = {0};
	tap_probe_ctx_t p;
	int first = 1;

	if (type != SWITCH_ABC_TYPE_READ_PING) { return SWITCH_TRUE; }
	tap_probe_begin(&p);
	frame.data = data;
	frame.buflen = sizeof(data) / 2;
	for (;;) {
		TAP_PROBE_T0(read0);
		switch_status_t status = switch_core_media_bug_read(bug, &frame, first ? SWITCH_FALSE : SWITCH_TRUE);

		TAP_PROBE_ADD(&p, read, read0);
		if (status != SWITCH_STATUS_SUCCESS || !frame.datalen) { break; }
		first = 0;
	}
	tap_probe_end(&p, 1);
	return SWITCH_TRUE;
}

static void probe_control(const char *uuid, switch_stream_handle_t *stream)
{
	switch_core_session_t *session = switch_core_session_locate(uuid);
	switch_media_bug_t *bug = NULL;

	if (!session) {
		stream->write_function(stream, "-ERR no such channel\n");
		return;
	}
	stream->write_function(
		stream, switch_core_media_bug_add(session, "audio_tap_probe", NULL, control_callback, NULL, 0,
										  SMBF_READ_STREAM | SMBF_WRITE_STREAM | SMBF_READ_PING | SMBF_STEREO,
										  &bug) == SWITCH_STATUS_SUCCESS
					? "+OK\n"
					: "-ERR\n");
	switch_core_session_rwunlock(session);
}
#endif

/* Runs once, after the last media callback, under the core's bug list write lock. */
static void bug_close(tap_t *t)
{
	if (t->resampler) { switch_resample_destroy(&t->resampler); }
	pthread_mutex_lock(&t->mutex);
	t->bug = NULL;
	t->bug_closed = 1;
	if (!t->stop_requested) {
		t->stop_requested = 1;
		(void)snprintf(t->stop_reason, sizeof(t->stop_reason), "hangup");
	}
	pthread_mutex_unlock(&t->mutex);
	tap_ws_wake(t);
	/* Last access to t from this side. */
	tap_reg_release(&t->node, TAP_HOLD_BUG);
}

static switch_bool_t bug_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	tap_t *t = user_data;

	switch (type) {
	case SWITCH_ABC_TYPE_READ_PING:
		return bug_read(t, bug);
	case SWITCH_ABC_TYPE_CLOSE:
		bug_close(t);
		return SWITCH_TRUE;
	default:
		return SWITCH_TRUE;
	}
}

/* Removes the bug of t if it still has one. Its CLOSE callback runs on this thread. */
static void remove_bug(tap_t *t)
{
	switch_core_session_t *session;
	switch_media_bug_t *bug;

	pthread_mutex_lock(&t->mutex);
	bug = t->bug;
	pthread_mutex_unlock(&t->mutex);
	if (!bug) { return; }
	/* The session read lock keeps the bug's pool memory alive. */
	session = switch_core_session_locate(t->node.uuid);
	if (!session) { return; }
	switch_core_media_bug_remove(session, &bug);
	switch_core_session_rwunlock(session);
}

/* reason is one word of the fixed list. text, if not NULL, is what the receiver and the event body get instead. */
static void request_stop(tap_t *t, const char *reason, const char *text)
{
	pthread_mutex_lock(&t->mutex);
	if (!t->stop_requested) {
		t->stop_requested = 1;
		(void)snprintf(t->stop_reason, sizeof(t->stop_reason), "%s", reason);
		if (text) { (void)snprintf(t->stop_text, sizeof(t->stop_text), "%s", text); }
	}
	pthread_mutex_unlock(&t->mutex);
	remove_bug(t);
	tap_ws_wake(t);
}

static int word_ok(const char *s, size_t max, const char *extra)
{
	size_t i, n = strlen(s);

	if (n == 0 || n > max) { return 0; }
	for (i = 0; i < n; i++) {
		if (!isalnum((unsigned char)s[i]) && !strchr(extra, s[i])) { return 0; }
	}
	return 1;
}

/* A channel bearer is header-safe, as in the options. */
static int token_ok(const char *s)
{
	size_t i, n = strlen(s);

	if (n == 0 || n > TAP_BEARER_MAX) { return 0; }
	for (i = 0; i < n; i++) {
		if ((unsigned char)s[i] < 0x21 || (unsigned char)s[i] > 0x7e) { return 0; }
	}
	return 1;
}

/* 1: *out holds a value. The channel's own audio_tap_bearer only, never a global; copies are wiped. */
static int channel_bearer(switch_channel_t *channel, char *out, size_t len)
{
	switch_event_t *vars = NULL;
	switch_event_header_t *h;
	int found = 0;

	out[0] = '\0';
	if (switch_channel_get_variables(channel, &vars) != SWITCH_STATUS_SUCCESS || !vars) { return 0; }
	for (h = vars->headers; h; h = h->next) {
		if (!found && !strcasecmp(h->name, "audio_tap_bearer") && h->value) {
			(void)snprintf(out, len, "%s", h->value);
			found = 1;
		}
		if (h->value) { explicit_bzero(h->value, strlen(h->value)); }
	}
	switch_event_destroy(&vars);
	return found;
}

static void copy_label(char *out, size_t len, const char *in) { (void)snprintf(out, len, "%s", in ? in : ""); }

/* A started_at that no other tap has: time in microseconds, moved on by one if taken. */
static int64_t unique_start_us(void)
{
	int64_t last = atomic_load(&tap_globals.last_started_us);
	int64_t now = (int64_t)switch_time_now(); /* wall clock ok: a date */

	for (;;) {
		int64_t want = now > last ? now : last + 1;

		if (atomic_compare_exchange_weak(&tap_globals.last_started_us, &last, want)) { return want; }
	}
}

static switch_status_t start_tap(switch_core_session_t *session, const char *url_arg, const char *json, char *err,
								 size_t errlen)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	const switch_caller_profile_t *profile = switch_channel_get_caller_profile(channel);
	switch_media_bug_flag_t flags = SMBF_READ_PING;
	switch_media_bug_t *bug = NULL;
	tap_conf_t *conf = NULL;
	tap_options_t opt;
	tap_url_t url;
	const char *url_text;
	tap_t *t = NULL;
	tap_mute_t *mute;
	int channels, rc, send_cred = 0;
	switch_status_t status = SWITCH_STATUS_FALSE;
	const char *withheld = NULL;
	char var_bearer[TAP_BEARER_MAX + 2];
	int global_bearer = 0;

	memset(&opt, 0, sizeof(opt));
	if (!atomic_load(&tap_globals.accepting)) {
		(void)snprintf(err, errlen, "module is stopping");
		goto refused;
	}
	if (atomic_load(&tap_globals.dead)) {
		(void)snprintf(err, errlen, "the network thread failed: unload and load mod_audio_tap");
		goto refused;
	}
	conf = malloc(sizeof(*conf));
	if (!conf) {
		(void)snprintf(err, errlen, "out of memory");
		goto refused;
	}
	pthread_mutex_lock(&tap_globals.conf_mutex);
	*conf = tap_globals.conf;
	pthread_mutex_unlock(&tap_globals.conf_mutex);

	/* explicit argument, then channel variable, then config */
	url_text =
		!zstr(url_arg) && strcmp(url_arg, "default") ? url_arg : switch_channel_get_variable(channel, "audio_tap_url");
	if (zstr(url_text)) { url_text = conf->default_url; }
	if (zstr(url_text)) {
		(void)snprintf(err, errlen, "no URL given and no default-url configured");
		goto refused;
	}
	if (zstr(json)) { json = switch_channel_get_variable(channel, "audio_tap_options"); }
	if (tap_options_parse(json, &opt, err, errlen)) { goto refused; }
	if (!opt.subprotocol_set) { opt.subprotocol = conf->default_subprotocol; }
	if (!opt.bearer[0]) {
		if (channel_bearer(channel, var_bearer, sizeof(var_bearer)) && var_bearer[0]) {
			if (!token_ok(var_bearer)) {
				(void)snprintf(err, errlen, "invalid audio_tap_bearer");
				goto refused;
			}
			(void)snprintf(opt.bearer, sizeof(opt.bearer), "%.*s", TAP_BEARER_MAX, var_bearer);
		} else if (!zstr(switch_channel_get_variable(channel, "audio_tap_bearer"))) {
			/* A global or scope variable is never sent, and does not refuse the start. */
			global_bearer = 1;
		}
		if (!opt.bearer[0] && conf->auth_bearer[0]) {
			if (tap_url_same_origin(url_text, conf->default_url)) {
				/* The config token only goes to default-url's origin. */
				(void)snprintf(opt.bearer, sizeof(opt.bearer), "%s", conf->auth_bearer);
			} else {
				withheld = conf->default_url[0] ? "the URL's scheme, host or port is not default-url's"
												: "default-url is not set";
			}
		}
	}
	if (tap_url_parse(url_text, &url, err, errlen)) { goto refused; }
	/* lws checks at most 128 bytes of the name: refuse a longer one. */
	if (strlen(url.host) > 127) {
		(void)snprintf(err, errlen, "host name longer than 127 characters");
		goto refused;
	}
	if (!url.tls && !conf->allow_insecure) {
		(void)snprintf(err, errlen, "ws:// is refused: set allow-insecure to allow it");
		goto refused;
	}
	/* A bearer from the options or audio_tap_bearer is refused over ws://. */
	if (!url.tls && opt.bearer[0]) {
		(void)snprintf(err, errlen, "a bearer token is never sent over ws://: use wss://");
		goto refused;
	}
	/* The config cred only to default-url's origin, only over TLS, never with a start bearer. */
	if (conf->cred[0] && !opt.bearer[0]) {
		if (!conf->default_url[0]) {
			withheld = "default-url is not set";
		} else if (!tap_url_same_origin(url_text, conf->default_url)) {
			withheld = "the URL's scheme, host or port is not default-url's";
		} else if (!url.tls) {
			withheld = "the URL is not wss://";
		} else {
			send_cred = 1;
		}
	}
	/* Before the tap is listed, so a stop never waits on this. */
	mute = seeded_mute_state(session);
	channels = opt.mix == TAP_MIX_STEREO ? 2 : 1;
	t = tap_alloc((size_t)conf->buffer_seconds * (1000 / TAP_FRAME_MS), opt.rate, channels);
	if (!t) {
		(void)snprintf(err, errlen, "out of memory");
		goto refused;
	}
	/* The tap owns the options from here, and its free wipes them. */
	t->opt = opt;
	memset(&opt, 0, sizeof(opt));
	if (send_cred) { (void)snprintf(t->cred, sizeof(t->cred), "%s", conf->cred); }
	t->url = url;
	tap_url_redact(url_text, t->url_redacted, sizeof(t->url_redacted));
	t->tls = url.tls;
	(void)snprintf(t->authority, sizeof(t->authority), strchr(url.host, ':') ? "[%s]" : "%s", url.host);
	if (url.port != (url.tls ? 443 : 80)) {
		size_t n = strlen(t->authority);

		(void)snprintf(t->authority + n, sizeof(t->authority) - n, ":%d", url.port);
	}
	(void)tap_mix_layout(t->opt.mix, t->layout);
	(void)tap_rfc3339(unique_start_us(), t->started_at, sizeof(t->started_at));
	copy_label(t->sip_call_id, sizeof(t->sip_call_id), switch_channel_get_variable(channel, "sip_call_id"));
	copy_label(t->caller, sizeof(t->caller), profile ? profile->caller_id_number : NULL);
	copy_label(t->callee, sizeof(t->callee), profile ? profile->destination_number : NULL);
	t->ping_interval_ms = conf->ping_interval_s * 1000;
	t->ping_timeout_ms = conf->ping_timeout_s * 1000;
	t->connect_timeout_ms = conf->connect_timeout_ms;
	t->reconnect_min_ms = conf->reconnect_min_ms;
	t->reconnect_max_ms = conf->reconnect_max_ms;
	/* options, then config, as the subprotocol */
	t->give_up_ms = t->opt.give_up_ms ? t->opt.give_up_ms : conf->give_up_ms;
	t->give_up_permanent =
		t->opt.give_up_on_permanent_error_set ? t->opt.give_up_on_permanent_error : conf->give_up_on_permanent_error;
	t->max_message_bytes = (size_t)conf->max_message_bytes;
	tap_rx_init(&t->rx, t->max_message_bytes);
	t->rnd = tap_mono_us() ^ (uint64_t)(uintptr_t)t;
	(void)snprintf(t->node.uuid, sizeof(t->node.uuid), "%s", switch_core_session_get_uuid(session));
	(void)snprintf(t->node.name, sizeof(t->node.name), "%s", t->opt.name);

	t->gen = atomic_fetch_add(&tap_globals.next_gen, 1) + 1;
	rc = tap_reg_add(&tap_globals.reg, &t->node, (size_t)conf->max_taps);
	if (rc) {
		(void)snprintf(err, errlen, rc == -1 ? "a tap of this name already runs on this call" : "max-taps reached");
		tap_discard(t);
		t = NULL;
		goto refused;
	}

	if (t->opt.mix == TAP_MIX_STEREO) {
		flags |= SMBF_READ_STREAM | SMBF_WRITE_STREAM | SMBF_STEREO; /* read: caller, left; write: agent */
	} else if (t->opt.mix == TAP_MIX_MONO_CALLER) {
		flags |= SMBF_READ_STREAM;
	} else if (t->opt.mix == TAP_MIX_MONO_AGENT) {
		flags |= SMBF_WRITE_STREAM;
	} else {
		/* Apart, so a muted caller can be silenced alone; tap_pcm_own mixes them. */
		flags |= SMBF_READ_STREAM | SMBF_WRITE_STREAM | SMBF_STEREO;
	}
	t->mute = mute;
	/* Never attach once an unload has begun. */
	if (!atomic_load(&tap_globals.accepting) || switch_core_media_bug_add(session, BUG_NAME, t->opt.name, bug_callback,
																		  t, 0, flags, &bug) != SWITCH_STATUS_SUCCESS) {
		(void)snprintf(err, errlen, "cannot attach the media bug");
		pthread_mutex_lock(&t->mutex);
		t->stop_requested = 1;
		t->bug_closed = 1;
		t->refused = 1;
		(void)snprintf(t->stop_reason, sizeof(t->stop_reason), "error");
		pthread_mutex_unlock(&t->mutex);
		/* No bug, so nothing will close it: give its hold up here. */
		tap_ws_wake(t);
		tap_reg_release(&t->node, TAP_HOLD_BUG);
		tap_reg_put(&tap_globals.reg, &t->node);
		t = NULL;
		goto refused;
	}
	pthread_mutex_lock(&t->mutex);
	/* A hangup can close the bug before this line. */
	if (!t->bug_closed) { t->bug = bug; }
	pthread_mutex_unlock(&t->mutex);
	atomic_fetch_add(&tap_globals.started, 1);
	if (global_bearer) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
						  "audio_tap: audio_tap_bearer is not a channel variable (a global or scope one): ignored\n");
	}
	if (withheld) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
						  "audio_tap: config %s withheld: %s\n", conf->cred[0] ? "cred" : "auth-bearer", withheld);
	}
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), url.tls ? SWITCH_LOG_INFO : SWITCH_LOG_WARNING,
					  "audio_tap %s started to %s%s\n", t->node.name, t->url_redacted,
					  url.tls ? "" : " (unencrypted: allow-insecure is on)");
	tap_ws_wake(t);
	tap_reg_put(&tap_globals.reg, &t->node);
	status = SWITCH_STATUS_SUCCESS;
	goto done;

refused:
	atomic_fetch_add(&tap_globals.refused, 1);
done:
	tap_options_free(&opt);
	explicit_bzero(var_bearer, sizeof(var_bearer));
	if (conf) {
		explicit_bzero(conf, sizeof(*conf));
		free(conf);
	}
	return status;
}

static char *status_json(tap_t *t)
{
	cJSON *o = cJSON_CreateObject();
	const char *state;
	char error[TAP_ERROR_MAX];
	uint64_t dropped;
	size_t buffered;
	int64_t rtt;
	int paused, muted;

	if (!o) { return NULL; }
	/* Copy under the lock, build after: the media thread waits on this lock. */
	pthread_mutex_lock(&t->mutex);
	state = tap_state_name(t);
	paused = t->paused;
	muted = t->muted;
	dropped = tap_buffer_dropped(t->ring);
	buffered = tap_buffer_count(t->ring);
	rtt = t->rtt_ms;
	(void)snprintf(error, sizeof(error), "%s", t->last_error);
	pthread_mutex_unlock(&t->mutex);
	cJSON_AddStringToObject(o, "name", t->node.name);
	cJSON_AddStringToObject(o, "state", state);
	cJSON_AddBoolToObject(o, "paused", paused);
	cJSON_AddBoolToObject(o, "muted", muted);
	cJSON_AddStringToObject(o, "url", t->url_redacted);
	cJSON_AddStringToObject(o, "subprotocol",
							t->opt.subprotocol == TAP_SUB_DRACHTIO ? "audio.drachtio.org" : "audio-tap.v1");
	cJSON_AddNumberToObject(o, "rate", t->opt.rate);
	cJSON_AddNumberToObject(o, "channels", t->channels);
	cJSON_AddStringToObject(o, "started_at", t->started_at);
	cJSON_AddNumberToObject(o, "frames_dropped", (double)(dropped + atomic_load(&t->drain_dropped)));
	cJSON_AddNumberToObject(o, "buffered_frames", (double)buffered);
	if (error[0]) {
		cJSON_AddStringToObject(o, "last_error", error);
	} else {
		cJSON_AddNullToObject(o, "last_error");
	}
	if (rtt >= 0) {
		cJSON_AddNumberToObject(o, "last_ping_rtt_ms", (double)rtt);
	} else {
		cJSON_AddNullToObject(o, "last_ping_rtt_ms");
	}
	cJSON_AddNumberToObject(o, "frames_sent", (double)atomic_load(&t->frames_sent));
	cJSON_AddNumberToObject(o, "bytes_sent", (double)atomic_load(&t->bytes_sent));
	cJSON_AddNumberToObject(o, "reconnects", (double)atomic_load(&t->reconnects));
	cJSON_AddNumberToObject(o, "events_dropped", (double)atomic_load(&t->events_dropped));
	cJSON_AddNumberToObject(o, "dtmf_suppressed", (double)atomic_load(&t->dtmf_suppressed));
	cJSON_AddNumberToObject(o, "server_messages", (double)atomic_load(&t->server_messages));
	cJSON_AddNumberToObject(o, "invalid_server_messages", (double)atomic_load(&t->invalid_server_messages));
	cJSON_AddNumberToObject(o, "binary_rejected", (double)atomic_load(&t->binary_rejected));
	cJSON_AddNumberToObject(o, "server_events_dropped", (double)atomic_load(&t->server_events_dropped));
	return tap_json_print(o, 22); /* the members above */
}

static char *stats_json(void)
{
	tap_globals_t *g = &tap_globals;
	cJSON *o = cJSON_CreateObject();

	if (!o) { return NULL; }
	cJSON_AddNumberToObject(o, "active_taps", (double)tap_reg_count(&g->reg));
	cJSON_AddNumberToObject(o, "connected_taps", (double)atomic_load(&g->connected_taps));
	cJSON_AddBoolToObject(o, "network_thread_dead", atomic_load(&g->dead));
	cJSON_AddNumberToObject(o, "taps_started", (double)atomic_load(&g->started));
	cJSON_AddNumberToObject(o, "taps_refused", (double)atomic_load(&g->refused));
	cJSON_AddNumberToObject(o, "frames_sent", (double)atomic_load(&g->frames_sent));
	cJSON_AddNumberToObject(o, "frames_dropped",
							(double)(atomic_load(&g->frames_dropped) + atomic_load(&g->drain_dropped)));
	cJSON_AddNumberToObject(o, "bytes_sent", (double)atomic_load(&g->bytes_sent));
	cJSON_AddNumberToObject(o, "reconnects", (double)atomic_load(&g->reconnects));
	cJSON_AddNumberToObject(o, "disconnects", (double)atomic_load(&g->disconnects));
	cJSON_AddNumberToObject(o, "give_ups", (double)atomic_load(&g->give_ups));
	cJSON_AddNumberToObject(o, "connect_failures", (double)atomic_load(&g->connect_failures));
	cJSON_AddNumberToObject(o, "ping_timeouts", (double)atomic_load(&g->ping_timeouts));
	cJSON_AddNumberToObject(o, "server_stops", (double)atomic_load(&g->server_stops));
	cJSON_AddNumberToObject(o, "server_messages", (double)atomic_load(&g->server_messages));
	cJSON_AddNumberToObject(o, "invalid_server_messages", (double)atomic_load(&g->invalid_server_messages));
	cJSON_AddNumberToObject(o, "binary_rejected", (double)atomic_load(&g->binary_rejected));
	cJSON_AddNumberToObject(o, "server_events_dropped", (double)atomic_load(&g->server_events_dropped));
	cJSON_AddNumberToObject(o, "events_dropped", (double)atomic_load(&g->events_dropped));
	cJSON_AddNumberToObject(o, "event_queue_dropped", (double)atomic_load(&evq.dropped));
	cJSON_AddNumberToObject(o, "dtmf_suppressed", (double)atomic_load(&g->dtmf_suppressed));
	cJSON_AddNumberToObject(o, "format_errors", (double)atomic_load(&g->format_errors));
	cJSON_AddNumberToObject(o, "mutes_applied", (double)atomic_load(&g->mutes_applied));
	cJSON_AddNumberToObject(o, "unmutes_applied", (double)atomic_load(&g->unmutes_applied));
	cJSON_AddNumberToObject(o, "frames_silenced", (double)atomic_load(&g->frames_silenced));
	cJSON_AddNumberToObject(o, "media_calls", (double)atomic_load(&g->media_calls));
	cJSON_AddNumberToObject(o, "media_us_total", (double)atomic_load(&g->media_us_total));
	cJSON_AddNumberToObject(o, "media_us_max", (double)atomic_load(&g->media_us_max));
#ifdef TAP_PROBE
	{
		char *probe = tap_probe_json();
		cJSON *p = probe ? cJSON_Parse(probe) : NULL;

		if (p) { cJSON_AddItemToObject(o, "probe", p); }
		switch_safe_free(probe);
	}
	return tap_json_print(o, 29); /* the members above, probe included */
#else
	return tap_json_print(o, 28); /* the members above */
#endif
}

static switch_status_t check_file(const char *path, const char *param, int secret, char *err, size_t errlen)
{
	const char *why = NULL;
	int fd;

	if (!path[0]) { return SWITCH_STATUS_SUCCESS; }
	/* An early answer; each file is checked again on the descriptor it is read from. */
	fd = tap_open_checked(path, secret, &why);
	if (fd >= 0) { close(fd); }
	if (why) {
		(void)snprintf(err, errlen, "%s %s", param, why);
		return SWITCH_STATUS_FALSE;
	}
	return SWITCH_STATUS_SUCCESS;
}

/* A secret file into the inline param's buffer. Read from the checked descriptor, never quoted. */
static switch_status_t read_secret(const char *path, const char *param, const char *twin, char *buf, size_t size,
								   char *err, size_t errlen)
{
	const char *why = NULL;
	int fd;

	if (!path[0]) { return SWITCH_STATUS_SUCCESS; }
	if (buf[0]) {
		(void)snprintf(err, errlen, "%s and %s cannot both be set", twin, param);
		return SWITCH_STATUS_FALSE;
	}
	if (strlen(path) > TAP_PATH_MAX) {
		why = "path is too long";
	} else if ((fd = tap_open_checked(path, 1, &why)) >= 0) {
		(void)tap_secret_read(fd, buf, size, &why);
		close(fd);
	}
	if (why) {
		(void)snprintf(err, errlen, "%s %s", param, why);
		return SWITCH_STATUS_FALSE;
	}
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t read_config(tap_conf_t *out, char *err, size_t errlen)
{
	tap_conf_raw_t *raw = calloc(1, sizeof(*raw));
	struct {
		const char *key;
		char *buf;
		size_t len;
	} map[] = {
#define MAP(key, field) {key, raw ? raw->field : NULL, sizeof(raw->field)}
		MAP("default-url", default_url),
		MAP("default-subprotocol", default_subprotocol),
		MAP("allow-insecure", allow_insecure),
		MAP("tls-verify", tls_verify),
		MAP("ssl-cacert-file", tls_ca_file),
		MAP("ssl-cert-path", tls_client_cert),
		MAP("ssl-key-path", tls_client_key),
		MAP("auth-bearer", auth_bearer),
		MAP("cred", cred),
		MAP("auth-bearer-file", auth_bearer_file),
		MAP("cred-file", cred_file),
		MAP("auth-scheme", auth_scheme),
		MAP("connect-timeout-ms", connect_timeout_ms),
		MAP("ping-interval-s", ping_interval_s),
		MAP("ping-timeout-s", ping_timeout_s),
		MAP("buffer-seconds", buffer_seconds),
		MAP("reconnect-min-ms", reconnect_min_ms),
		MAP("reconnect-max-ms", reconnect_max_ms),
		MAP("give-up-ms", give_up_ms),
		MAP("give-up-on-permanent-error", give_up_on_permanent_error),
		MAP("max-taps", max_taps),
		MAP("max-message-bytes", max_message_bytes),
#undef MAP
	};
	enum { N = sizeof(map) / sizeof(*map) };
	switch_xml_config_string_options_t sopt[N];
	switch_xml_config_item_t items[N + 1];
	switch_xml_t xml, cfg, settings, param;
	switch_status_t status = SWITCH_STATUS_FALSE;
	size_t i;

	if (!raw) {
		(void)snprintf(err, errlen, "out of memory");
		return SWITCH_STATUS_FALSE;
	}
	xml = switch_xml_open_cfg(CONF_FILE, &cfg, NULL);
	if (!xml) {
		(void)snprintf(err, errlen, "cannot open %s", CONF_FILE);
		goto done;
	}
	settings = switch_xml_child(cfg, "settings");
	for (param = settings ? switch_xml_child(settings, "param") : NULL; param; param = param->next) {
		const char *name = switch_xml_attr_soft(param, "name");
		switch_xml_t other;
		int count = 0;

		for (i = 0; i < N && strcmp(name, map[i].key); i++) {}
		for (other = switch_xml_child(settings, "param"); other; other = other->next) {
			count += !strcmp(name, switch_xml_attr_soft(other, "name"));
		}
		if (i == N || count > 1) {
			/* Errors name parameters, never quote values. */
			(void)snprintf(err, errlen, "%s parameter \"%.64s\" in %s", i == N ? "unknown" : "repeated", name,
						   CONF_FILE);
			switch_xml_free(xml);
			goto done;
		}
	}
	switch_xml_free(xml);

	for (i = 0; i < N; i++) {
		sopt[i].pool = NULL;
		sopt[i].length = map[i].len;
		sopt[i].validation_regex = NULL;
		SWITCH_CONFIG_SET_ITEM(items[i], map[i].key, SWITCH_CONFIG_STRING, 0, map[i].buf, NULL, &sopt[i], NULL, NULL);
	}
	items[N] = (switch_xml_config_item_t)SWITCH_CONFIG_ITEM_END();
	if (switch_xml_config_parse_module_settings(CONF_FILE, SWITCH_FALSE, items) != SWITCH_STATUS_SUCCESS) {
		(void)snprintf(err, errlen, "cannot read %s", CONF_FILE);
		goto done;
	}
	if (read_secret(raw->auth_bearer_file, "auth-bearer-file", "auth-bearer", raw->auth_bearer,
					sizeof(raw->auth_bearer), err, errlen) ||
		read_secret(raw->cred_file, "cred-file", "cred", raw->cred, sizeof(raw->cred), err, errlen) ||
		tap_conf_parse(raw, out, err, errlen)) {
		goto done;
	}
	if (out->default_url[0]) {
		tap_url_t url;

		if (tap_url_parse(out->default_url, &url, err, errlen)) { goto done; }
	}
	if (check_file(out->tls_ca_file, "ssl-cacert-file", 0, err, errlen) ||
		check_file(out->tls_client_cert, "ssl-cert-path", 0, err, errlen) ||
		check_file(out->tls_client_key, "ssl-key-path", 1, err, errlen)) {
		goto done;
	}
	status = SWITCH_STATUS_SUCCESS;
done:
	if (status != SWITCH_STATUS_SUCCESS) { explicit_bzero(out, sizeof(*out)); }
	explicit_bzero(raw, sizeof(*raw));
	free(raw);
	return status;
}

static switch_status_t reload(char *err, size_t errlen)
{
	tap_conf_t *conf = calloc(1, sizeof(*conf));
	switch_status_t status;

	if (!conf) {
		(void)snprintf(err, errlen, "out of memory");
		return SWITCH_STATUS_FALSE;
	}
	pthread_mutex_lock(&api_reload_mutex);
	status = read_config(conf, err, errlen);
	if (status == SWITCH_STATUS_SUCCESS) { status = tap_ws_reload(conf, err, errlen); }
	if (status == SWITCH_STATUS_SUCCESS) {
		pthread_mutex_lock(&tap_globals.conf_mutex);
		tap_globals.conf = *conf;
		pthread_mutex_unlock(&tap_globals.conf_mutex);
	}
	pthread_mutex_unlock(&api_reload_mutex);
	if (status == SWITCH_STATUS_TIMEOUT) {
		/* The service thread owns conf now, and wipes and frees it. */
		return SWITCH_STATUS_FALSE;
	}
	explicit_bzero(conf, sizeof(*conf));
	free(conf);
	return status;
}

/* Splits off the next space separated word. NULL when none is left. */
static char *next_word(char **p)
{
	char *w;

	while (**p == ' ') { (*p)++; }
	if (!**p) { return NULL; }
	w = *p;
	while (**p && **p != ' ') { (*p)++; }
	if (**p) { *(*p)++ = '\0'; }
	return w;
}

static char *rest(char *p)
{
	size_t n;

	while (*p == ' ') { p++; }
	n = strlen(p);
	while (n && p[n - 1] == ' ') { p[--n] = '\0'; }
	return p;
}

static void tap_cmd(const char *uuid, const char *verb, char *args, switch_stream_handle_t *stream)
{
	char *name = next_word(&args), *why = rest(args);
	tap_t *t;

	if (!strcmp(verb, "start")) {
		switch_core_session_t *session = switch_core_session_locate(uuid);
		char err[256] = "";

		if (!session) {
			stream->write_function(stream, "-ERR no such channel\n");
			return;
		}
		if (start_tap(session, name, why, err, sizeof(err)) == SWITCH_STATUS_SUCCESS) {
			stream->write_function(stream, "+OK\n");
		} else {
			stream->write_function(stream, "-ERR %s\n", err);
		}
		switch_core_session_rwunlock(session);
		return;
	}
	if (strcmp(verb, "stop") && strcmp(verb, "pause") && strcmp(verb, "resume") && strcmp(verb, "status")) {
		stream->write_function(stream, "-USAGE: %s\n", USAGE);
		return;
	}
	if (name && !word_ok(name, TAP_NAME_MAX, "_.-")) {
		stream->write_function(stream, "-ERR invalid tap name\n");
		return;
	}
	t = (tap_t *)tap_reg_get(&tap_globals.reg, uuid, name ? name : "default");
	if (!t) {
		stream->write_function(stream, "-ERR no such tap\n");
		return;
	}
	if (!strcmp(verb, "stop")) {
		if (*why && !word_ok(why, TAP_REASON_MAX - 1, "_.:-")) {
			stream->write_function(stream, "-ERR reason: up to 63 of A-Z a-z 0-9 _ . : -\n");
		} else {
			tap_reg_retire(&tap_globals.reg, &t->node);
			request_stop(t, "api", *why ? why : NULL);
			stream->write_function(stream, "+OK\n");
		}
	} else if (!strcmp(verb, "pause") || !strcmp(verb, "resume")) {
		int pause = verb[0] == 'p';

		pthread_mutex_lock(&t->mutex);
		if (t->paused != pause) {
			tap_ev_t ev = {pause ? TAP_EV_PAUSE : TAP_EV_RESUME, 0, 0, 0};

			if (pause) {
				tap_capture_pause(&t->cap);
				t->ever_paused = 1;
			} else {
				tap_buffer_mark_resume(t->ring);
				t->flush_bug = 1;
				tap_capture_resume(&t->cap);
			}
			t->paused = pause;
			ev.ts_ms = tap_capture_ms(&t->cap);
			t->latest_pr = ev;
			queue_event(t, ev);
		}
		pthread_mutex_unlock(&t->mutex);
		tap_ws_wake(t);
		stream->write_function(stream, "+OK\n");
	} else if (!strcmp(verb, "status")) {
		char *json = status_json(t);

		stream->write_function(stream, "%s\n", json ? json : "-ERR out of memory");
		switch_safe_free(json);
	}
	tap_reg_put(&tap_globals.reg, &t->node);
}

SWITCH_STANDARD_API(audio_tap_api)
{
	char *buf, *p, *first, *verb;

	if (zstr(cmd) || strlen(cmd) > CMD_MAX) {
		stream->write_function(stream, "-USAGE: %s\n", USAGE);
		return SWITCH_STATUS_SUCCESS;
	}
	buf = strdup(cmd);
	if (!buf) {
		stream->write_function(stream, "-ERR out of memory\n");
		return SWITCH_STATUS_SUCCESS;
	}
	p = buf;
	first = next_word(&p);
	verb = next_word(&p);
	if (!atomic_load(&tap_globals.accepting) && !(first && !verb && !strcmp(first, "version"))) {
		stream->write_function(stream, "-ERR module is stopping\n");
	} else if (first && !verb && !strcmp(first, "version")) {
		stream->write_function(stream, "%s\n", TAP_VERSION);
	} else if (first && !verb && !strcmp(first, "stats")) {
		char *json = stats_json();

		stream->write_function(stream, "%s\n", json ? json : "-ERR out of memory");
		switch_safe_free(json);
	} else if (first && !verb && !strcmp(first, "reload")) {
		char err[256] = "";

		if (reload(err, sizeof(err)) == SWITCH_STATUS_SUCCESS) {
			stream->write_function(stream, "+OK\n");
		} else {
			stream->write_function(stream, "-ERR %s\n", err);
		}
#ifdef TAP_PROBE
	} else if (first && verb && !strcmp(verb, "probe_control")) {
		probe_control(first, stream);
#endif
	} else if (first && verb && strlen(first) <= TAP_UUID_MAX) {
		tap_cmd(first, verb, p, stream);
	} else {
		stream->write_function(stream, "-USAGE: %s\n", USAGE);
	}
	/* Wipe the command copy: the options may hold a token. */
	explicit_bzero(buf, strlen(cmd));
	free(buf);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_STANDARD_APP(audio_tap_app)
{
	char err[256] = "";
	char *buf = zstr(data) ? NULL : strdup(data), *p = buf;
	const char *url = NULL;

	if (!buf && !zstr(data)) { /* without the copy the tap would go to a URL nobody asked for */
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "audio_tap: out of memory\n");
	} else if (buf && strlen(buf) > CMD_MAX) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "audio_tap: arguments too long\n");
	} else {
		if (p) { url = next_word(&p); }
		if (start_tap(session, url, p ? rest(p) : NULL, err, sizeof(err)) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "audio_tap: %s\n", err);
		}
	}
	if (buf) {
		explicit_bzero(buf, strlen(data));
		free(buf);
	}
}

static void free_subclasses(size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) { switch_event_free_subclass(subclasses[i]); }
}

static void unbind_events(void)
{
	/* Unbind waits for handlers in flight. */
	if (dtmf_node) { switch_event_unbind(&dtmf_node); }
	if (hold_node) { switch_event_unbind(&hold_node); }
	if (unhold_node) { switch_event_unbind(&unhold_node); }
	if (conference_node) { switch_event_unbind(&conference_node); }
}

SWITCH_MODULE_LOAD_FUNCTION(mod_audio_tap_load)
{
	switch_api_interface_t *api;
	switch_application_interface_t *app;
	char err[256] = "";
	tap_conf_t *conf;
	size_t i;

	if (atomic_load(&stuck)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "mod_audio_tap not loaded: an earlier unload left media bugs attached; restart FreeSWITCH\n");
		return SWITCH_STATUS_FALSE;
	}
	memset(&tap_globals, 0, sizeof(tap_globals));
	dtmf_node = hold_node = unhold_node = conference_node = NULL;
	tap_globals.pool = pool;
	tap_globals.mute_epoch = tap_mono_us();
	atomic_store(&tap_globals.next_gen, tap_globals.mute_epoch);
	if (tap_reg_init(&tap_globals.reg) || pthread_mutex_init(&tap_globals.conf_mutex, NULL)) {
		return SWITCH_STATUS_FALSE;
	}
	conf = calloc(1, sizeof(*conf));
	if (!conf || read_config(conf, err, sizeof(err)) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_audio_tap not loaded: %s\n",
						  conf ? err : "out of memory");
		free(conf);
		return SWITCH_STATUS_FALSE;
	}
	tap_globals.conf = *conf;
	explicit_bzero(conf, sizeof(*conf));
	free(conf);

	/* Before the service thread starts: it reads the module's lock. */
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	tap_globals.module = *module_interface;
	for (i = 0; i < sizeof(subclasses) / sizeof(*subclasses); i++) {
		if (switch_event_reserve_subclass(subclasses[i]) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_audio_tap not loaded: cannot reserve %s\n",
							  subclasses[i]);
			free_subclasses(i);
			return SWITCH_STATUS_FALSE;
		}
	}
	if (event_start() != SWITCH_STATUS_SUCCESS) {
		free_subclasses(sizeof(subclasses) / sizeof(*subclasses));
		return SWITCH_STATUS_FALSE;
	}
	if (tap_ws_start(&tap_globals.conf) != SWITCH_STATUS_SUCCESS) {
		event_stop();
		free_subclasses(sizeof(subclasses) / sizeof(*subclasses));
		return SWITCH_STATUS_FALSE;
	}
	if (switch_event_bind_removable(modname, SWITCH_EVENT_DTMF, SWITCH_EVENT_SUBCLASS_ANY, on_channel_event, NULL,
									&dtmf_node) != SWITCH_STATUS_SUCCESS ||
		switch_event_bind_removable(modname, SWITCH_EVENT_CHANNEL_HOLD, SWITCH_EVENT_SUBCLASS_ANY, on_channel_event,
									NULL, &hold_node) != SWITCH_STATUS_SUCCESS ||
		switch_event_bind_removable(modname, SWITCH_EVENT_CHANNEL_UNHOLD, SWITCH_EVENT_SUBCLASS_ANY, on_channel_event,
									NULL, &unhold_node) != SWITCH_STATUS_SUCCESS ||
		/* Bound by name: mod_conference may load later, or never. */
		switch_event_bind_removable(modname, SWITCH_EVENT_CUSTOM, "conference::maintenance", on_conference_event, NULL,
									&conference_node) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_audio_tap not loaded: cannot bind events\n");
		unbind_events();
		tap_ws_stop();
		event_stop();
		free_subclasses(sizeof(subclasses) / sizeof(*subclasses));
		return SWITCH_STATUS_FALSE;
	}

	SWITCH_ADD_API(api, "audio_tap", "Stream call audio to a WebSocket receiver", audio_tap_api, USAGE);
	SWITCH_ADD_APP(app, "audio_tap", "Stream call audio to a WebSocket receiver",
				   "Starts a listen-only audio tap on this channel.", audio_tap_app, APP_USAGE, SAF_NONE);
	switch_console_set_complete("add audio_tap ::console::list_uuid start");
	switch_console_set_complete("add audio_tap ::console::list_uuid stop");
	switch_console_set_complete("add audio_tap ::console::list_uuid pause");
	switch_console_set_complete("add audio_tap ::console::list_uuid resume");
	switch_console_set_complete("add audio_tap ::console::list_uuid status");
	switch_console_set_complete("add audio_tap stats");
	switch_console_set_complete("add audio_tap version");
	switch_console_set_complete("add audio_tap reload");
	atomic_store(&tap_globals.accepting, 1);
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "mod_audio_tap %s loaded\n", TAP_VERSION);
	return SWITCH_STATUS_SUCCESS;
}

/* Returns how many bugs are still open. Asks again on each call: starts may race the unload. */
static size_t stop_open_bugs(void)
{
	tap_node_t **all = malloc(sizeof(*all) * TAP_MAX_TAPS_LIMIT);
	size_t n, i, open = 0;

	if (!all) { return 1; }
	n = tap_reg_get_all(&tap_globals.reg, all, TAP_MAX_TAPS_LIMIT);
	for (i = 0; i < n; i++) {
		if (!(atomic_load(&all[i]->released) & TAP_HOLD_BUG)) {
			request_stop((tap_t *)all[i], "shutdown", NULL);
			open += !(atomic_load(&all[i]->released) & TAP_HOLD_BUG);
		}
		tap_reg_put(&tap_globals.reg, all[i]);
	}
	free(all);
	return open;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_audio_tap_shutdown)
{
	size_t waited;

	atomic_store(&tap_globals.accepting, 0);
	unbind_events();
	switch_console_set_complete("del audio_tap");
	/* No bug may call into this code once it is unmapped. */
	for (waited = 0; stop_open_bugs() && waited < SHUTDOWN_BUG_MS; waited += 50) { switch_yield(50000); }
	if (stop_open_bugs()) {
		atomic_store(&stuck, 1);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "mod_audio_tap: media bugs still attached, the module stays in memory\n");
		return SWITCH_STATUS_NOUNLOAD;
	}
	for (waited = 0; tap_reg_count(&tap_globals.reg) && waited < SHUTDOWN_DRAIN_MS; waited += 50) {
		switch_yield(50000);
	}
	tap_ws_stop();
	/* After the service thread: lws_context_destroy on this thread can still fire stopped events. */
	event_stop();
	free_subclasses(sizeof(subclasses) / sizeof(*subclasses));
	tap_reg_destroy(&tap_globals.reg);
	pthread_mutex_destroy(&tap_globals.conf_mutex);
	explicit_bzero(&tap_globals.conf, sizeof(tap_globals.conf));
	return SWITCH_STATUS_SUCCESS;
}
