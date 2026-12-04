/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026, mod_audio_tap contributors
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* The timing probe, test builds only; tap_probe_mutex guards the totals. */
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

#define TAP_PROBE_DECL(x) tap_probe_ctx_t x;
#define TAP_PROBE_T0(v) const uint64_t v = tap_mono_us()
#define TAP_PROBE_ADD(p, f, t0) ((p)->acc.f += tap_mono_us() - (t0))
#define TAP_PROBE_BEGIN(p) tap_probe_begin(p)
#define TAP_PROBE_END(p) tap_probe_end((p), 0)
#else
#define TAP_PROBE_DECL(x)
#define TAP_PROBE_T0(v) (void)0
#define TAP_PROBE_ADD(p, f, t0) (void)0
#define TAP_PROBE_BEGIN(p) (void)0
#define TAP_PROBE_END(p) (void)0
#endif
#endif
