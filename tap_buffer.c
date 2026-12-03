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
 * tap_buffer.c -- ring of audio frames
 *
 */

#include "tap_buffer.h"
#include "tap_proto.h"

#include <string.h>

typedef struct {
	uint64_t ts_ms;
	uint32_t seq;
	uint8_t resumed; /* first frame pushed after a resume */
	unsigned char data[];
} slot_t;

/* No lock here: every field is guarded by the caller's lock (see tap_buffer.h). */
struct tap_buffer {
	size_t frame_bytes, stride, capacity;
	size_t head, count; /* head is the oldest frame */
	uint64_t dropped;
	uint32_t next_seq; /* wraps with the wire field */
	int gap;		   /* one mark is enough: audio is only ever lost before the oldest frame */
	int resume;		   /* flag the next push */
	_Alignas(max_align_t) unsigned char slots[];
};

/* Slot size with padding for the next slot's alignment, or 0 on overflow. */
static size_t slot_stride(size_t frame_bytes)
{
	const size_t fixed = offsetof(slot_t, data) + _Alignof(slot_t) - 1;

	if (frame_bytes == 0 || frame_bytes > SIZE_MAX - fixed) { return 0; }
	return (frame_bytes + fixed) / _Alignof(slot_t) * _Alignof(slot_t);
}

/* b is not const: the slot returned is written through. */
/* cppcheck-suppress constParameterPointer */
static slot_t *slot_at(tap_buffer_t *b, size_t i) { return (slot_t *)(b->slots + i * b->stride); }

size_t tap_buffer_mem_size(size_t frame_bytes, size_t capacity)
{
	size_t stride = slot_stride(frame_bytes);

	if (stride == 0 || capacity == 0 || capacity > (SIZE_MAX - sizeof(tap_buffer_t)) / stride) { return 0; }
	return sizeof(tap_buffer_t) + capacity * stride;
}

tap_buffer_t *tap_buffer_init(void *mem, size_t mem_size, size_t frame_bytes, size_t capacity)
{
	size_t need = tap_buffer_mem_size(frame_bytes, capacity);
	tap_buffer_t *b = mem;

	if (!mem || need == 0 || mem_size < need || (uintptr_t)mem % _Alignof(max_align_t)) { return NULL; }
	memset(b, 0, sizeof(*b));
	b->frame_bytes = frame_bytes;
	b->stride = slot_stride(frame_bytes);
	b->capacity = capacity;
	return b;
}

int tap_buffer_push(tap_buffer_t *b, const void *pcm, size_t len, uint64_t ts_ms)
{
	slot_t *s;
	int dropped = 0;

	if (len != b->frame_bytes) { return -1; }
	if (b->count == b->capacity) {
		b->head = (b->head + 1) % b->capacity;
		b->count--;
		b->dropped++;
		b->gap = 1;
		dropped = 1;
	}
	s = slot_at(b, (b->head + b->count) % b->capacity);
	s->ts_ms = ts_ms;
	s->seq = b->next_seq++;
	s->resumed = b->resume != 0;
	b->resume = 0;
	memcpy(s->data, pcm, len);
	b->count++;
	return dropped;
}

int tap_buffer_pop(tap_buffer_t *b, void *out, uint32_t *seq, uint64_t *ts_ms, uint8_t *flags)
{
	const slot_t *s;

	if (b->count == 0) { return 0; }
	s = slot_at(b, b->head);
	memcpy(out, s->data, b->frame_bytes);
	*seq = s->seq;
	*ts_ms = s->ts_ms;
	*flags = b->gap || s->resumed ? TAP_FLAG_GAP : 0;
	b->gap = 0;
	b->head = (b->head + 1) % b->capacity;
	b->count--;
	return 1;
}

void tap_buffer_mark_gap(tap_buffer_t *b) { b->gap = 1; }

void tap_buffer_mark_resume(tap_buffer_t *b) { b->resume = 1; }

size_t tap_buffer_count(const tap_buffer_t *b) { return b->count; }

uint64_t tap_buffer_dropped(const tap_buffer_t *b) { return b->dropped; }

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
