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
 * tap_probe.h -- where the media callback's time goes (test builds only)
 *
 */

/* Built only with -DTAP_PROBE (make probe): splits each media callback's wall time into thread CPU time,
 * time waiting on the run queue, context switches, and the time spent on the tap mutex, the bug read,
 * resampler creation and the wake-up. Release builds compile every macro to nothing.
 *
 * Threads: the per-callback record is on the media thread's stack; the totals are guarded by
 * tap_probe_mutex. Memory: none allocated per callback. */
#ifndef TAP_PROBE_H
#define TAP_PROBE_H

#ifdef TAP_PROBE
#include <pthread.h>
#include <stdint.h>

typedef struct {
	uint64_t wall, cpu, runq, vcsw, ivcsw, lock, read, create, wake; /* µs, or switches */
} tap_probe_t;

typedef struct {
	uint64_t wall0, cpu0, runq0, v0, iv0;
	tap_probe_t acc;
} tap_probe_ctx_t;

void tap_probe_begin(tap_probe_ctx_t *p);
/* control: the do-nothing bug, kept apart from the taps */
void tap_probe_end(tap_probe_ctx_t *p, int control);
/* JSON object for stats; malloc'd */
char *tap_probe_json(void);

#define TAP_PROBE_DECL(x) tap_probe_ctx_t x
#define TAP_PROBE_T0(v) const uint64_t v = tap_mono_us()
#define TAP_PROBE_ADD(p, f, t0) ((p)->acc.f += tap_mono_us() - (t0))
#define TAP_PROBE_BEGIN(p) tap_probe_begin(p)
#define TAP_PROBE_END(p) tap_probe_end((p), 0)
#else
#define TAP_PROBE_DECL(x) int x##_unused
#define TAP_PROBE_T0(v) (void)0
#define TAP_PROBE_ADD(p, f, t0) (void)0
#define TAP_PROBE_BEGIN(p) (void)0
#define TAP_PROBE_END(p) (void)0
#endif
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
