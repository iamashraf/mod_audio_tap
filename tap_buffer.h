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
 * tap_buffer.h -- ring of audio frames
 *
 */

/* Bounded drop-oldest ring of fixed-size audio frames. Not thread safe: caller locks.
 * Never allocates; the caller owns the memory.
 *
 * Threads: one lock around every call on a ring, the two counters included. push and pop only copy
 * one frame, so the lock is held for a bounded time. Rings are independent of each other.
 * Memory: nothing to destroy. The ring ends when the caller releases mem. */
#ifndef TAP_BUFFER_H
#define TAP_BUFFER_H
#include <stddef.h>
#include <stdint.h>

typedef struct tap_buffer tap_buffer_t;

/* Bytes needed, or 0 if either argument is 0 or the size overflows. */
size_t tap_buffer_mem_size(size_t frame_bytes, size_t capacity);
/* mem must be max_align_t aligned. NULL if mem_size is too small. */
tap_buffer_t *tap_buffer_init(void *mem, size_t mem_size, size_t frame_bytes, size_t capacity);
/* len must equal frame_bytes (else -1). Assigns the next seq. Returns 1 if the oldest frame
 * was dropped (the next popped frame then carries TAP_FLAG_GAP), else 0. */
int tap_buffer_push(tap_buffer_t *b, const void *pcm, size_t len, uint64_t ts_ms);
/* out holds frame_bytes. Returns 1 if a frame was popped, 0 if empty. */
int tap_buffer_pop(tap_buffer_t *b, void *out, uint32_t *seq, uint64_t *ts_ms, uint8_t *flags);
/* Flag the next popped frame as following a gap. Used after a reconnect, where what is missing
 * lies before the oldest queued frame. */
void tap_buffer_mark_gap(tap_buffer_t *b);
/* Flag the next pushed frame as following a gap. Used at resume: frames queued before the pause
 * still go out unflagged. If the flagged frame is dropped, the next one popped carries the flag. */
void tap_buffer_mark_resume(tap_buffer_t *b);
size_t tap_buffer_count(const tap_buffer_t *b);
uint64_t tap_buffer_dropped(const tap_buffer_t *b);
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
