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
 * tap_proto.h -- audio-tap.v1 messages and binary header
 *
 */

/* audio-tap.v1 wire format. Normative text: docs/PROTOCOL.md. No FreeSWITCH dependency.
 *
 * Threads: no state of its own, so any function may run on any thread with its own arguments. The
 * builders and the parser allocate, so keep them off media threads. cJSON notes parse errors in a
 * process global, which nothing here reads.
 * Memory: a returned string belongs to the caller. Nothing else outlives a call. */
#ifndef TAP_PROTO_H
#define TAP_PROTO_H
#include <stddef.h>
#include <stdint.h>

#define TAP_PROTO_VERSION 1
#define TAP_HDR_LEN 16
#define TAP_FLAG_GAP 0x01

typedef struct {
	uint8_t version, flags;
	uint32_t seq;
	uint64_t ts_ms;
} tap_hdr_t;

void tap_hdr_encode(uint8_t out[TAP_HDR_LEN], const tap_hdr_t *h);
/* 0 on success; -1 if len < TAP_HDR_LEN, version != 1, reserved != 0 or unknown flag bits. */
int tap_hdr_decode(const uint8_t *in, size_t len, tap_hdr_t *h);

typedef struct {
	const char *tap, *call_uuid, *sip_call_id, *caller, *callee, *started_at, *metadata_json;
	const char *layout[2];
	int rate, channels;
	int resumed;
	int64_t last_seq; /* < 0 is encoded as null */
} tap_start_t;

/* Builders return a malloc'd NUL-terminated JSON string (free with free()), or NULL. */
char *tap_msg_start(const tap_start_t *s);
/* extra_json: optional object whose members are merged in, e.g. {"digit":"5"}. */
char *tap_msg_event(const char *event, uint64_t ts_ms, const char *extra_json);
char *tap_msg_stop(const char *reason, uint64_t frames_sent, uint64_t frames_dropped);

typedef enum { TAP_SRV_INVALID = -1, TAP_SRV_STOP = 0, TAP_SRV_OTHER = 1 } tap_srv_t;
/* in need not be NUL-terminated. Rejects len > max_len, embedded NUL, non-object,
 * missing or non-string "type", and non-string "reason" on stop. */
tap_srv_t tap_srv_parse(const char *in, size_t len, size_t max_len, char *reason, size_t reason_len);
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
