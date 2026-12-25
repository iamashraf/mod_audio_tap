#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""audio-tap.v1 test receiver (docs/PROTOCOL.md). A protocol test tool, not an application.

Validates everything the client sends, writes one WAV per connection, and prints a JSON summary
on stdout when it exits (SIGINT, SIGTERM or --max-connections). Exit status 1 if anything was
violated. "LISTENING <host> <port>" on stderr means it is ready.

The fault options act once N audio frames have arrived on a connection (0: right after the first
message), by default only on the first connection so that the client's reconnect can succeed.
"""
import argparse
import asyncio
import base64
import hmac
import http
import json
import logging
import os
import re
import signal
import socket
import ssl
import struct
import sys
import wave
from datetime import datetime
from pathlib import Path

from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed
from websockets.frames import Opcode
from websockets.protocol import State

V1 = "audio-tap.v1"
HDR = struct.Struct(">BBHIQ")  # version, flags, reserved, seq, ts_ms
FLAG_GAP = 0x01
DRACHTIO = "audio.drachtio.org"
RATES = (8000, 16000, 24000, 48000)
LAYOUTS = (["caller", "agent"], ["caller"], ["agent"], ["mixed"])
EVENTS = ("pause", "resume", "dtmf", "hold", "unhold", "mute", "unmute")
MAX_MESSAGE = 64 * 1024  # the largest audio frame is 3856 bytes; start carries up to 16 KiB of options
MAX_LISTED = 100         # violations, events and ignored messages kept per connection; all are counted
SECRET_HEADERS = ("authorization", "cookie", "proxy-authorization")
SMALL_RCVBUF = 8192
FRAME_MS = 20            # one seq step is at least this much of ts_ms
DEAD_PEER_FAULTS = ("no-pong", "stall", "drop")
ANNOUNCE = "reconnect after a pause: pause or resume event not sent right after start"
ANNOUNCE_MUTE = "reconnect after a mute: mute or unmute event not sent right after start"


def is_uint(value, bits=64):
    return type(value) is int and 0 <= value < 2 ** bits


def unique_object(pairs):
    keys = [k for k, _ in pairs]
    if len(keys) != len(set(keys)):
        raise ValueError("duplicate key")
    return dict(pairs)


def reject_constant(name):
    raise ValueError(f"{name} is not JSON")


def is_utc(value):
    if not isinstance(value, str) or not re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d+)?Z", value):
        return False
    try:
        datetime.fromisoformat(value)
    except ValueError:
        return False
    return True


class Tap:
    """What outlives a connection: one tap of one call, until it sends stop."""

    def __init__(self, started_at):
        self.started_at = started_at
        self.connection = None
        self.stopped = False
        self.server_stopped = False
        self.latest = None     # (event, ts_ms) of the latest pause or resume
        self.event_ts = 0      # highest ts_ms of any event
        self.last_seq = self.last_ts = None
        self.pause_ts = None   # ts_ms of the open pause, None when not paused
        self.pauses = []       # closed (pause ts_ms, resume ts_ms) windows, the latest MAX_LISTED
        self.owed = []         # resume ts_ms values still waiting for their gap-flagged frame
        self.held = False      # None after a reconnect: hold changes may have been lost
        self.muted = False     # None after a reconnect: the announced mute or unmute settles it
        self.latest_mute = None  # (event, ts_ms) of the latest mute or unmute

    def captured_while_paused(self, ts_ms):
        if self.pause_ts is not None and ts_ms > self.pause_ts:
            return True
        return any(begin < ts_ms < end for begin, end in self.pauses)


class Connection:
    """State and verdict for one WebSocket connection."""

    def __init__(self, receiver, number, ws):
        self.receiver = receiver
        self.ws = ws
        self.number = number
        self.tap = None
        self.first_after_resume = False  # the next message is the first one after a resumed start
        self.must_announce = False
        self.must_announce_mute = False
        self.event_floor = 0   # no new event may be older than this one from an earlier connection
        self.sent_stop = False
        cert = ws.transport.get_extra_info("peercert")
        names = dict(pair for rdn in (cert or {}).get("subject", ()) for pair in rdn)
        self.client_cn = names.get("commonName")
        self.path = ws.request.path
        self.headers = {k.lower(): v for k, v in ws.request.headers.raw_items() if k.lower() not in SECRET_HEADERS}
        self.metadata = None
        self.unknown_fields = set()
        self.events = []
        self.event_count = 0
        self.faults = []
        self.rate = self.channels = self.frame_bytes = 0
        self.violations = []
        self.violation_count = 0
        self.start = None
        self.stop = None
        self.ignored = []
        self.ignored_count = 0
        self.frames = self.audio_bytes = self.holes = self.missing_frames = self.gap_flags = 0
        self.first_seq = self.last_seq = None
        self.wav = self.wav_path = None
        self.close_code = None
        if any("permessage-deflate" in v for v in ws.request.headers.get_all("Sec-WebSocket-Extensions")):
            self.violate("client offered permessage-deflate")

    def violate(self, text):
        self.violation_count += 1
        if len(self.violations) < MAX_LISTED:
            self.violations.append(text)


    def on_message(self, message):
        if self.stop is not None:
            self.violate("message after stop")
        elif isinstance(message, str):
            self.on_text(message)
        else:
            self.announced(None)
            self.on_audio(message)

    def parse_object(self, text):
        try:
            msg = json.loads(text, object_pairs_hook=unique_object, parse_constant=reject_constant)
        except (ValueError, RecursionError) as exc:
            self.violate(f"invalid JSON: {exc}")
            return None
        if not isinstance(msg, dict):
            self.violate("text message is not a JSON object")
            return None
        return msg

    def on_text(self, text):
        msg = self.parse_object(text)
        if msg is None:
            return
        kind = msg.get("type")
        if not isinstance(kind, str):
            self.violate("message without a string type")
        elif kind == "start":
            if self.start is not None:
                self.violate("second start")
            else:
                self.on_start(msg)
        elif self.start is None:
            self.violate(f"{kind if kind in ('event', 'stop') else repr(kind[:32])} before start")
        elif kind not in ("event", "stop"):
            self.ignored_count += 1
            if len(self.ignored) < MAX_LISTED:
                self.ignored.append(msg)
        elif kind == "event":
            self.on_event(msg)
        else:
            self.announced(None)
            self.on_stop(msg)

    def announced(self, event):
        """The first message that matters after a reconnect of a tap that has paused is pause or resume. Then,
        if the tap has been muted, mute or unmute."""
        if self.must_announce:
            if event not in ("pause", "resume"):
                self.violate(ANNOUNCE)
            self.must_announce = False
        elif self.must_announce_mute:
            if event not in ("mute", "unmute"):
                self.violate(ANNOUNCE_MUTE)
            self.must_announce_mute = False

    def check_fields(self, what, obj, names):
        """Missing fields are violations. Unknown ones are allowed (additive changes) but reported."""
        for name in names:
            if name not in obj:
                self.violate(f"{what}: missing {name}")
        self.unknown_fields.update(f"{what}.{name}" for name in obj if name not in names and len(name) <= 64)

    def on_start(self, msg):
        self.start = msg
        self.check_fields("start", msg, ("type", "version", "tap", "call_uuid", "sip_call_id", "caller", "callee",
                                         "started_at", "format", "resumed", "last_seq", "metadata"))
        if type(msg.get("version")) is not int or msg["version"] != 1:
            self.violate("start: version must be 1")
        if not isinstance(msg.get("tap"), str) or not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", msg["tap"]):
            self.violate("start: bad tap name")
        for name in ("call_uuid", "sip_call_id", "caller", "callee"):
            if not isinstance(msg.get(name), str) or (name == "call_uuid" and not msg[name]):
                self.violate(f"start: bad {name}")
        if not is_utc(msg.get("started_at")):
            self.violate("start: started_at is not RFC 3339 UTC")
        if not isinstance(msg.get("metadata"), dict):
            self.violate("start: metadata is not an object")
        self.on_format(msg.get("format"))
        self.on_resume(msg)

    def on_format(self, fmt):
        if not isinstance(fmt, dict):
            self.violate("start: format is not an object")
            return
        self.check_fields("format", fmt, ("encoding", "rate", "channels", "layout", "frame_ms"))
        rate, channels, layout = fmt.get("rate"), fmt.get("channels"), fmt.get("layout")
        if fmt.get("encoding") != "L16":
            self.violate("start: encoding must be L16")
        if fmt.get("frame_ms") != 20:
            self.violate("start: frame_ms must be 20")
        if type(rate) is not int or rate not in RATES:
            self.violate("start: unsupported rate")
        elif layout not in LAYOUTS or type(channels) is not int or channels != len(layout):
            self.violate("start: layout and channels do not match")
        else:
            self.frame_bytes = rate // 50 * channels * 2
            self.open_wav(rate, channels)

    def on_resume(self, msg):
        resumed, last_seq = msg.get("resumed"), msg.get("last_seq")
        key = (str(msg.get("call_uuid")), str(msg.get("tap")))
        tap = self.receiver.taps.get(key)
        if tap is None or tap.stopped:
            if tap is not None and tap.server_stopped and (
                    resumed is True or msg.get("started_at") == tap.started_at):
                self.violate("start: reconnect after the receiver's stop")
            elif resumed is True and (tap is not None or not self.receiver.args.expect_restart):
                self.violate("start: resumed, but this call and tap have no unfinished connection")
            tap = self.receiver.taps[key] = Tap(msg.get("started_at"))
            if resumed is True:  # it may have paused or been held before this process saw it
                self.first_after_resume, tap.held, tap.muted = True, None, None
        else:
            self.join(tap, msg)
        self.tap, tap.connection = tap, self
        if type(resumed) is not bool:
            self.violate("start: resumed is not a boolean")
        elif last_seq is not None and not is_uint(last_seq, 32):
            self.violate("start: bad last_seq")
        elif not resumed and last_seq is not None:
            self.violate("start: last_seq without resumed")

    def join(self, tap, msg):
        """A further connection of a tap that has not sent stop."""
        other = tap.connection
        if other.ws.state is State.OPEN and not set(other.faults) & set(DEAD_PEER_FAULTS):
            self.violate("second connection for this call and tap while one is open")
        if msg.get("started_at") != tap.started_at:
            self.violate("start: started_at changed across connections")
        resumed, last_seq = msg.get("resumed"), msg.get("last_seq")
        if resumed is False:
            self.violate("start: reconnect without resumed")
        elif tap.last_seq is not None and (not is_uint(last_seq, 32) or last_seq < tap.last_seq):
            self.violate(f"start: last_seq {last_seq} is behind received seq {tap.last_seq}")
        self.first_after_resume = True
        self.must_announce = tap.latest is not None
        self.must_announce_mute = tap.latest_mute is not None
        self.event_floor = tap.event_ts
        tap.held = tap.muted = None

    def on_event(self, msg):
        event = msg.get("event")
        if event not in EVENTS:
            self.violate("event: unknown event")
            return
        extra = ("digit", "duration_ms") if event == "dtmf" else ()
        self.check_fields("event", msg, ("type", "event", "ts_ms", *extra))
        if "ts_ms" in msg and not is_uint(msg["ts_ms"]):
            self.violate("event: bad ts_ms")
        if event == "dtmf":
            digit = msg.get("digit")
            if not isinstance(digit, str) or not re.fullmatch(r"[0-9A-D*#]", digit):
                self.violate("event: bad digit")
            if not is_uint(msg.get("duration_ms"), 32):
                self.violate("event: bad duration_ms")
        repeated = self.must_announce if event in ("pause", "resume") else (
            self.must_announce_mute and event in ("mute", "unmute"))
        first = self.first_after_resume
        self.announced(event)
        self.first_after_resume = False
        if is_uint(msg.get("ts_ms")):
            self.on_event_time(event, msg["ts_ms"], repeated, first)
        self.event_count += 1
        if len(self.events) < MAX_LISTED:
            self.events.append(msg)

    def on_event_time(self, event, ts_ms, repeated, first):
        tap = self.tap
        if repeated and event in ("pause", "resume"):
            kind, last = tap.latest
            if ts_ms < last or (ts_ms == last and (kind, event) == ("resume", "pause")):
                self.violate(f"event: {event} at ts_ms {ts_ms} is older than the last pause or resume (ts_ms {last})")
                return
        elif repeated and event in ("mute", "unmute"):
            if ts_ms < tap.latest_mute[1]:
                self.violate(f"event: {event} at ts_ms {ts_ms} is older than the last mute or unmute")
                return
        elif ts_ms < self.event_floor:
            self.violate(f"event: ts_ms went back to {ts_ms} after a reconnect (was {self.event_floor})")
        tap.event_ts = max(tap.event_ts, ts_ms)
        if event == "pause" and tap.last_ts is not None and ts_ms < tap.last_ts:
            self.violate(f"event: pause at ts_ms {ts_ms} is before audio already received (ts_ms {tap.last_ts})")
        if event in ("pause", "resume"):
            tap.latest = (event, ts_ms)
        if event in ("mute", "unmute"):
            tap.latest_mute = (event, ts_ms)
        self.change_state(event, ts_ms, repeated, first)

    def change_state(self, event, ts_ms, repeated, first):
        """Pause and resume alternate, and so do hold and unhold, and mute and unmute."""
        tap = self.tap
        if event == "pause":
            if tap.pause_ts is None or (repeated and ts_ms > tap.pause_ts):
                tap.pause_ts = ts_ms
            elif not repeated:
                self.violate("event: pause while paused")
        elif event == "resume":
            if tap.pause_ts is not None:
                tap.pauses = [*tap.pauses[1 - MAX_LISTED:], (tap.pause_ts, ts_ms)]
                tap.pause_ts = None
                tap.owed = [*tap.owed[1 - MAX_LISTED:], ts_ms]
            elif first:  # the pause itself was lost with the old connection
                tap.owed = [*tap.owed[1 - MAX_LISTED:], ts_ms]
            else:
                self.violate("event: resume while not paused")
        elif event in ("hold", "unhold"):
            held = event == "hold"
            if tap.held is held:
                self.violate("event: hold while held" if held else "event: unhold while not held")
            tap.held = held
        elif event in ("mute", "unmute"):
            muted = event == "mute"
            if tap.muted is muted:  # a repeat after a reconnect finds None
                self.violate("event: mute while muted" if muted else "event: unmute while not muted")
            tap.muted = muted

    def on_stop(self, msg):
        self.check_fields("stop", msg, ("type", "reason", "frames_sent", "frames_dropped"))
        if "reason" in msg and (not isinstance(msg["reason"], str) or not msg["reason"]):
            self.violate("stop: bad reason")
        for name in ("frames_sent", "frames_dropped"):
            if name in msg and not is_uint(msg[name]):
                self.violate(f"stop: bad {name}")
        if is_uint(msg.get("frames_sent")) and msg["frames_sent"] < self.frames:
            self.violate(f"stop: frames_sent {msg['frames_sent']} is below the {self.frames} received")
        if self.sent_stop and msg.get("reason") != "server":
            self.violate(f"answered the receiver's stop with reason {str(msg.get('reason'))[:32]!r}, not 'server'")
        self.stop = msg
        self.tap.stopped = True
        self.tap.server_stopped = self.sent_stop

    def on_audio(self, data):
        if self.start is None:
            self.violate("audio before start")
            return
        # frame_bytes is 0 only after a bad format, which is already a violation.
        if len(data) < HDR.size or (self.frame_bytes and len(data) != HDR.size + self.frame_bytes):
            self.violate(f"audio: bad length {len(data)}")
            return
        version, flags, reserved, seq, ts_ms = HDR.unpack_from(data)
        if version != 1:
            self.violate("audio: header version is not 1")
        if reserved:
            self.violate("audio: reserved is not 0")
        if flags & ~FLAG_GAP:
            self.violate("audio: unknown flag bits")
        gap = bool(flags & FLAG_GAP)
        self.first_after_resume = False
        self.check_sequence(seq, gap)
        self.check_time(seq, ts_ms, gap)
        self.last_seq = seq
        if self.first_seq is None:
            self.first_seq = seq
        self.frames += 1
        self.gap_flags += gap
        self.write_audio(data[HDR.size:])

    def check_sequence(self, seq, gap):
        if self.last_seq is not None:
            if seq <= self.last_seq:
                self.violate(f"audio: seq {seq} does not follow {self.last_seq}")
            elif seq > self.last_seq + 1:
                self.holes += 1
                self.missing_frames += seq - self.last_seq - 1
                if not gap:
                    self.violate(f"audio: hole before seq {seq} without gap flag")
        elif self.start.get("resumed") is True:
            claimed = self.start.get("last_seq")
            if not gap:
                self.violate("audio: first frame after reconnect without gap flag")
            if is_uint(claimed, 32) and seq <= claimed:
                self.violate(f"audio: seq {seq} does not follow last_seq {claimed}")
        elif seq and not gap:
            self.violate(f"audio: first seq is {seq} without gap flag")

    def check_time(self, seq, ts_ms, gap):
        """ts_ms runs on one clock for the whole tap, across pauses and connections."""
        tap = self.tap
        if tap.last_seq is not None and seq > tap.last_seq and ts_ms - tap.last_ts < FRAME_MS * (seq - tap.last_seq):
            self.violate(f"audio: ts_ms advanced too little at seq {seq}")
        if tap.captured_while_paused(ts_ms):
            self.violate(f"audio captured while paused (ts_ms {ts_ms})")
        elif any(ts_ms >= resume for resume in tap.owed):
            if not gap:
                self.violate("audio: first frame after resume without gap flag")
            tap.owed = [resume for resume in tap.owed if resume > ts_ms]
        tap.last_seq, tap.last_ts = seq, ts_ms


    def open_wav(self, rate, channels):
        self.rate, self.channels = rate, channels
        if self.receiver.args.no_wav:
            return
        # The file name never holds anything the client sent.
        self.wav_path = self.receiver.out / f"conn-{self.number:03d}.wav"
        self.wav = wave.open(str(self.wav_path), "wb")
        self.wav.setnchannels(channels)
        self.wav.setsampwidth(2)
        self.wav.setframerate(rate)

    def write_audio(self, pcm):
        self.audio_bytes += len(pcm)
        if self.wav:
            self.wav.writeframes(pcm)

    def closed(self):
        ws = self.ws
        self.close_code = ws.close_code
        received, sent = ws.protocol.close_rcvd, ws.protocol.close_sent
        by_client = received is not None and ws.protocol.close_rcvd_then_sent is not False
        refused = sent is not None and not by_client and sent.code in (1002, 1007, 1009)
        gave_up = bool(set(self.faults) & set(DEAD_PEER_FAULTS))
        if refused:
            self.violate(f"receiver refused a message and closed with {sent.code}")
        elif self.start is None:
            pass
        elif self.stop is not None:
            if self.close_code != 1000:
                self.violate(f"closed with {self.close_code} after stop, expected 1000")
        elif self.sent_stop:
            self.violate("the receiver sent stop and got no stop back")
        elif by_client and not gave_up:
            self.violate(f"closed with {received.code} without stop")
        # Closed without a close frame (1006) may have cut the announcement off.
        if self.must_announce and self.close_code != 1006:
            self.announced(None)
        self.finish()

    def finish(self):
        if self.wav:
            self.wav.close()
            self.wav = None

    def summary(self):
        start = self.start or {}
        return {
            "connection": self.number, "client_cn": self.client_cn, "path": self.path, "headers": self.headers,
            "start": self.start, "metadata": self.metadata, "stop": self.stop,
            "events": self.events, "event_count": self.event_count,
            "ignored": self.ignored, "ignored_count": self.ignored_count,
            "unknown_fields": sorted(self.unknown_fields)[:MAX_LISTED], "faults": self.faults,
            "resumed": start.get("resumed"), "claimed_last_seq": start.get("last_seq"),
            "first_seq": self.first_seq, "last_seq": self.last_seq, "frames": self.frames,
            "audio_bytes": self.audio_bytes, "holes": self.holes, "missing_frames": self.missing_frames,
            "gap_flags": self.gap_flags, "close_code": self.close_code,
            "wav": str(self.wav_path) if self.wav_path else None,
            "violations": self.violations, "violation_count": self.violation_count,
        }


class DrachtioConnection(Connection):
    """One text frame of metadata, then raw L16 PCM without headers."""

    def on_message(self, message):
        if isinstance(message, str):
            if self.metadata is not None:
                self.violate("text after metadata")
                return
            self.metadata = self.parse_object(message)
            if self.metadata is not None:
                self.open_wav(self.receiver.args.rate, self.receiver.args.channels)
        elif self.metadata is None:
            self.violate("audio before metadata")
        elif not message or len(message) % (2 * self.channels):
            self.violate(f"audio: bad length {len(message)}")
        else:
            self.frames += 1
            self.write_audio(message)


class Receiver:
    def __init__(self, args):
        self.args = args
        self.out = Path(args.out)
        self.out.mkdir(parents=True, exist_ok=True)
        self.connections = []
        self.taps = {}  # (call_uuid, tap name) -> Tap
        self.closed_count = 0
        self.stopping = asyncio.Event()
        self.rejected_401 = 0
        self.refused = 0
        self.token = args.token
        self.cred = args.cred

    def check_bearer(self, ws, request):
        """Runs before the upgrade: anything returned here replaces the 101 response."""
        if self.args.refuse:
            self.refused += 1
            return ws.respond(http.HTTPStatus(self.args.refuse), "refused\n")
        if self.token is None and self.cred is None:
            return None
        scheme = "Bearer" if self.token is not None else "Basic"
        secret = self.token.encode() if self.token is not None else base64.b64encode(self.cred.encode())
        given = request.headers.get_all("Authorization")
        expected = scheme.encode() + b" " + secret
        if len(given) == 1 and hmac.compare_digest(given[0].encode("utf-8", "surrogateescape"), expected):
            return None
        self.rejected_401 += 1
        response = ws.respond(http.HTTPStatus.UNAUTHORIZED, "unauthorized\n")
        response.headers["WWW-Authenticate"] = scheme
        return response

    def faults_due(self, connection):
        """The faults that start now. Each fires once per connection."""
        limit = self.args.fault_connections
        if limit and connection.number > limit:
            return []
        wanted = (("no-pong", self.args.no_pong_after), ("stop", self.args.stop_after),
                  ("drop", self.args.drop_after), ("stall", self.args.stall_after))
        due = [name for name, after in wanted
               if after is not None and connection.frames >= after and name not in connection.faults]
        connection.faults += due
        for name in due:
            print(f"FAULT {name} connection {connection.number}", file=sys.stderr, flush=True)
        return due

    async def stall(self, ws):
        ws.transport.pause_reading()
        await self.stopping.wait()
        ws.transport.resume_reading()  # so the closing handshake can finish

    async def handle(self, ws):
        kind = DrachtioConnection if self.args.drachtio else Connection
        connection = kind(self, len(self.connections) + 1, ws)
        self.connections.append(connection)
        try:
            async for message in ws:
                connection.on_message(message)
                due = self.faults_due(connection)
                if "no-pong" in due:
                    stop_pongs(ws)
                if "stop" in due:
                    connection.sent_stop = True
                    await ws.send(json.dumps({"type": "stop", "reason": "receiver-test"}))
                if "drop" in due:
                    ws.transport.abort()  # no close frame, like a crash or a cut network
                    break
                if "stall" in due:
                    await self.stall(ws)
                    break  # shutting down: what was never read stays uncounted
                if self.args.slow and isinstance(message, bytes):
                    await asyncio.sleep(0.02 * self.args.slow)
        except ConnectionClosed:
            pass
        finally:
            await ws.wait_closed()
            connection.closed()
            self.closed_count += 1
            if self.closed_count == self.args.max_connections:
                self.stopping.set()

    def summary(self):
        return {
            "connections": [c.summary() for c in self.connections],
            "rejected_401": self.rejected_401,
            "refused": self.refused,
            "violations_total": sum(c.violation_count for c in self.connections),
        }

    async def run(self):
        loop = asyncio.get_running_loop()
        for sig in (signal.SIGINT, signal.SIGTERM):
            loop.add_signal_handler(sig, self.stopping.set)
        async with serve(self.handle, sock=self.listen(),
                         subprotocols=[DRACHTIO if self.args.drachtio else V1], compression=None,
                         ssl=tls_context(self.args), process_request=self.check_bearer,
                         max_size=MAX_MESSAGE, ping_interval=None, close_timeout=2) as server:
            port = server.sockets[0].getsockname()[1]
            print(f"LISTENING {self.args.host} {port}", file=sys.stderr, flush=True)
            await self.stopping.wait()
        for connection in self.connections:
            connection.finish()

    def listen(self):
        family = socket.AF_INET6 if ":" in self.args.host else socket.AF_INET
        sock = socket.socket(family, socket.SOCK_STREAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        rcvbuf = self.args.rcvbuf
        if rcvbuf is None and (self.args.slow or self.args.stall_after is not None):
            rcvbuf = SMALL_RCVBUF
        if rcvbuf:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        sock.bind((self.args.host, self.args.port))
        return sock


def stop_pongs(ws):
    """Keep reading but never answer a ping. websockets (pinned) queues pongs through send_frame."""
    send_frame = ws.protocol.send_frame
    ws.protocol.send_frame = lambda frame: None if frame.opcode is Opcode.PONG else send_frame(frame)


def read_token(args):
    """The bearer token comes from a file or the environment, never the command line (visible in ps)."""
    if args.token_file:
        token = Path(args.token_file).read_text().strip()
        if not token:
            raise ValueError("the file is empty")
        return token
    return os.environ.get("RECEIVER_TOKEN") or None


def read_cred(args):
    """user:password for HTTP Basic, from a file or the environment, like the token."""
    if args.cred_file:
        cred = Path(args.cred_file).read_text().strip()
        if not cred:
            raise ValueError("the file is empty")
    else:
        cred = os.environ.get("RECEIVER_CRED") or None
    if cred is not None and cred.find(":") < 1:
        raise ValueError("not user:password")
    return cred


def tls_context(args):
    if args.insecure:
        return None
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(args.cert, args.key)
    if args.tls12_ciphers:  # TLS 1.2 only, with just these suites
        context.maximum_version = ssl.TLSVersion.TLSv1_2
        context.set_ciphers(args.tls12_ciphers)
    if args.client_ca:
        context.verify_mode = ssl.CERT_REQUIRED
        context.load_verify_locations(args.client_ca)
    return context


def parse_args(argv):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=9300, help="0 picks a free port")
    p.add_argument("--out", default="receiver-out", help="directory for WAV files")
    p.add_argument("--cert", help="server certificate (PEM)")
    p.add_argument("--key", help="server private key (PEM)")
    p.add_argument("--client-ca", help="require a client certificate signed by this CA")
    p.add_argument("--token-file", help="require this bearer token (or set RECEIVER_TOKEN)")
    p.add_argument("--cred-file", help="require HTTP Basic with this user:password (or set RECEIVER_CRED)")
    p.add_argument("--insecure", action="store_true", help="plain ws://")
    p.add_argument("--tls12-ciphers", metavar="LIST", help="offer only TLS 1.2 with these OpenSSL cipher suites")
    p.add_argument("--expect-restart", action="store_true",
                   help="accept resumed:true for a call this process never saw (the receiver was restarted)")
    p.add_argument("--drachtio", action="store_true", help="serve the audio.drachtio.org compatibility protocol")
    p.add_argument("--rate", type=int, choices=RATES, default=16000, help="WAV rate with --drachtio")
    p.add_argument("--channels", type=int, choices=(1, 2), default=2, help="WAV channels with --drachtio")
    p.add_argument("--stall-after", type=int, metavar="N", help="stop reading the socket")
    p.add_argument("--drop-after", type=int, metavar="N", help="abort the connection without a close frame")
    p.add_argument("--no-pong-after", type=int, metavar="N", help="stop answering pings")
    p.add_argument("--stop-after", type=int, metavar="N", help='send {"type":"stop"}')
    p.add_argument("--fault-connections", type=int, default=1, metavar="K",
                   help="apply the faults to the first K connections; 0 means all")
    p.add_argument("--slow", type=float, default=0, metavar="F", help="read F times slower than real time")
    p.add_argument("--rcvbuf", type=int, help=f"socket receive buffer; {SMALL_RCVBUF} with --slow or --stall-after")
    p.add_argument("--no-wav", action="store_true", help="check the audio but write no WAV files (load tests)")
    p.add_argument("--refuse", type=int, choices=(403, 404, 503), metavar="STATUS",
                   help="answer every upgrade with this HTTP status (a 401 comes from --token-file or --cred-file)")
    p.add_argument("--max-connections", type=int, metavar="N", help="exit after N connections have closed")
    args = p.parse_args(argv)
    if args.insecure and (args.cert or args.key or args.client_ca):
        p.error("--insecure excludes --cert, --key and --client-ca")
    if not args.insecure and not (args.cert and args.key):
        p.error("--cert and --key are required (or --insecure)")
    try:
        args.token = read_token(args)
    except (OSError, ValueError) as exc:
        p.error(f"--token-file: {exc}")
    try:
        args.cred = read_cred(args)
    except (OSError, ValueError) as exc:
        p.error(f"--cred-file: {exc}")
    if args.token and args.cred:
        p.error("--token-file excludes --cred-file")
    return args


def main(argv=None):
    args = parse_args(argv)
    logging.basicConfig(level=logging.WARNING)  # Never DEBUG, it logs the Authorization header.
    receiver = Receiver(args)
    asyncio.run(receiver.run())
    summary = receiver.summary()
    print(json.dumps(summary), flush=True)
    return 1 if summary["violations_total"] else 0


if __name__ == "__main__":
    sys.exit(main())
