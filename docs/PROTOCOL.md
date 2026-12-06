# audio-tap.v1

WebSocket (RFC 6455). The client offers `Sec-WebSocket-Protocol: audio-tap.v1`. The server must select it, or the client drops the attempt and retries. The client uses no per-message compression.

With a bearer, the client sends `Authorization: Bearer <token>`. With `cred` instead, it sends `Authorization: Basic <base64 of user:password>`. A server that rejects them answers HTTP 401 before the upgrade.

## Client text messages
All are JSON objects with `type`.

```json
{"type":"start","version":1,"tap":"default","call_uuid":"6f1c...","sip_call_id":"a84b4c76e66710","caller":"1001","callee":"1000",
 "started_at":"2026-12-02T10:00:00.000000Z","format":{"encoding":"L16","rate":16000,"channels":2,"layout":["caller","agent"],"frame_ms":20},
 "resumed":false,"last_seq":null,"metadata":{}}
{"type":"event","event":"pause","ts_ms":5120}
{"type":"event","event":"dtmf","ts_ms":7300,"digit":"5","duration_ms":160}
{"type":"stop","reason":"hangup","frames_sent":1500,"frames_dropped":0}
```

- `start` is the first message on every connection. `started_at` is UTC, RFC 3339, and is the tap start, not the connection start.
- `layout` values: `caller`, `agent`, `mixed`. Its length equals `channels`.
- `event`: `pause`, `resume`, `dtmf`, `hold`, `unhold`, `mute`, `unmute`.
- A client may drop events when too many are waiting. `hold` and `unhold` still alternate: a queued one is dropped only together with the next `hold` or `unhold`. A receiver can miss a whole hold. It can also miss the end of one until a later `unhold`.
- `mute` and `unmute` also alternate, and are always queued: a client may drop a `mute` only together with the next `unmute`, or an `unmute` with the next `mute`. The receiver can miss a whole mute, but never ends with the wrong state.
- `stop.reason`: `hangup`, `api`, `server`, `shutdown`, or the reason given to `audio_tap stop`. After it, close 1000.
- Receivers ignore text messages with an unknown `type`, events with an unknown `event` name, and unknown members of known messages. Such additions keep version 1. `test/receiver.py` checks this client, so it reports an unknown `event` name.

## Mute

`mute` means a conference has muted or held this call ([limits](LIMITS.md#mute-and-hold-in-a-conference)). While muted, the call's own audio is silence:

| Mix | While muted |
|---|---|
| `stereo` | The `caller` channel is silence. `agent` is unchanged. |
| `mono-caller` | Silence. |
| `mixed` | Only the agent side is heard. |
| `mono-agent` | Unchanged: it never holds the caller's audio. |

```json
{"type":"event","event":"mute","ts_ms":5120}
```

- Frames keep coming, with the same length and timing. Audio from the event's `ts_ms` on is silent until `unmute`. Resampled audio can ring for a few milliseconds.
- Audio captured before `ts_ms` may arrive after the event. It is not silenced.
- A tap that starts on a muted call sends `mute` with its first frame. A tap starts unmuted.
- Both are sent while the tap is paused too. Pause still sends no audio.

## Binary audio

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 1 | version = 1 |
| 1 | 1 | flags: bit 0 = first frame after a gap; other bits 0 |
| 2 | 2 | reserved = 0 |
| 4 | 4 | seq, big endian, from 0 |
| 8 | 8 | ts_ms, big endian, ms since tap start |
| 16 | n | interleaved signed 16-bit little-endian PCM in `layout` order |

`n` = rate / 50 * channels * 2 (1280 at 16 kHz stereo). Example header, seq 1, ts 20, no flags:
`01 00 00 00 00 00 00 01 00 00 00 00 00 00 00 14`

## Gaps and reconnects
- `seq` is assigned per captured frame, so dropped frames leave holes. A hole of k means k * 20 ms of lost audio.
- `ts_ms` is derived from the captured audio position, not from the time of sending. It advances by at least 20 for each `seq` step.
- Audio captured while paused is never buffered or sent, and gets no `seq`. `ts_ms` keeps running. Frames captured before the pause may still be in flight.
- The first frame captured after `resume` has flag bit 0 set. If that frame is dropped, the next one sent carries the flag.
- After reconnect, `start` has `resumed:true` and `last_seq` = last seq written to the previous connection (null if none). The first audio frame has flag bit 0 set.
- After a reconnect, a tap that has been paused sends its latest `pause` or `resume` event again right after `start`, with the same `ts_ms`. So a tap that is still paused sends `pause` again.
- On the first connection that gets a `start`, a tap sends `pause` only if it is paused then. An earlier pause that has ended is not reported.
- Mute follows the same two rules. Its latest `mute` or `unmute` is sent right after `start`, after any `pause` or `resume`.

## Server messages
Text only. `{"type":"stop","reason":"..."}` stops the tap. Any other object with a string `type` becomes an event and is never acted on. Binary frames are rejected and logged once.

Limits on a server message. One that breaks them is invalid and ignored:
- UTF-8, no longer than the configured maximum, no `\u0000`, nesting of at most 32.
- Number literals of at most 63 characters, also in unknown members. FreeSWITCH's JSON parser cannot read longer ones.
- Strict JSON (RFC 8259): no control characters inside strings, and a `\u` surrogate only as a high and low pair.

## audio.drachtio.org compatibility
One text frame holding the metadata JSON object, then binary frames of raw L16 PCM without header. No events or resume. Muted audio is still silenced.
