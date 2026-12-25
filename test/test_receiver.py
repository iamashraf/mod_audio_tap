# SPDX-License-Identifier: MPL-2.0
"""Tests for the test receiver: the real CLI in a subprocess, driven by a real WebSocket client."""
import base64
import json
import os
import queue
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
import wave
from pathlib import Path

import pytest
from websockets.exceptions import ConnectionClosed, InvalidHandshake, InvalidStatus
from websockets.sync.client import connect

HERE = Path(__file__).parent
V1 = "audio-tap.v1"
FRAME = 1280  # 20 ms, 16 kHz, stereo


class Receiver:
    def __init__(self, tmp_path, *args, scheme="ws", env=None):
        self.out = tmp_path / "out"
        if scheme == "ws":
            args = ("--insecure", *args)
        self.proc = subprocess.Popen(
            [sys.executable, str(HERE / "receiver.py"), "--port", "0", "--out", str(self.out), *args],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        self.log = []
        lines = self.lines = queue.Queue()

        def pump():
            for line in self.proc.stderr:
                self.log.append(line)
                lines.put(line)
            lines.put("")

        self.pump = threading.Thread(target=pump, daemon=True)
        self.pump.start()
        line = self.wait_for("LISTENING ")
        self.url = f"{scheme}://localhost:{int(line.split()[-1])}/tap"
        self.summary = None

    def wait_for(self, prefix):
        while True:
            line = self.lines.get(timeout=30)
            assert line, f"receiver exited before {prefix!r}: " + "".join(self.log)
            if line.startswith(prefix):
                return line

    def stop(self):
        if self.summary is None:
            self.proc.terminate()
            stdout = self.proc.stdout.read()
            self.code = self.proc.wait(10)
            self.pump.join(5)
            self.summary = json.loads(stdout)
        return self.summary


@pytest.fixture
def receiver(tmp_path):
    started = []

    def start(*args, **kw):
        started.append(Receiver(tmp_path, *args, **kw))
        return started[-1]

    yield start
    for r in started:
        if r.proc.poll() is None:
            r.proc.kill()
            r.proc.wait()


def client(r, **kw):
    kw.setdefault("subprotocols", [V1])
    kw.setdefault("ping_interval", None)
    kw.setdefault("compression", None)
    return connect(r.url, **kw)


def fmt(rate=16000, channels=2, layout=("caller", "agent"), **over):
    return {"encoding": "L16", "rate": rate, "channels": channels, "layout": list(layout), "frame_ms": 20, **over}


def event_msg(event, ts_ms=0, **extra):
    return json.dumps({"type": "event", "event": event, "ts_ms": ts_ms, **extra})


def start_msg(**over):
    msg = {"type": "start", "version": 1, "tap": "default", "call_uuid": "6f1c", "sip_call_id": "a84b",
           "caller": "1001", "callee": "1000", "started_at": "2026-12-02T10:00:00Z",
           "format": fmt(),
           "resumed": False, "last_seq": None, "metadata": {}}
    msg.update(over)
    return json.dumps(msg)


def frame(seq, flags=0, ts=None, version=1, reserved=0, size=FRAME, fill=1):
    ts = seq * 20 if ts is None else ts
    return struct.pack(">BBHIQ", version, flags, reserved, seq, ts) + struct.pack("<h", fill) * (size // 2)


def stop_msg(reason="api", sent=1000, dropped=0):
    return json.dumps({"type": "stop", "reason": reason, "frames_sent": sent, "frames_dropped": dropped})


def run(r, *messages, **kw):
    """Send messages on one connection, close, return that connection's summary."""
    with client(r, **kw) as ws:
        for m in messages:
            ws.send(m)
    return r.stop()["connections"][-1]


# run() closes with 1000; a v1 session that never sent stop is flagged for that as well.
NO_STOP = "closed with 1000 without stop"



def test_clean_session_is_summarised_and_written_to_wav(receiver):
    r = receiver()
    conn = run(r, start_msg(), frame(0, fill=100), frame(1, fill=200), stop_msg(sent=2))
    assert conn["violations"] == [] and r.summary["violations_total"] == 0 and r.code == 0
    assert (conn["frames"], conn["first_seq"], conn["last_seq"], conn["missing_frames"]) == (2, 0, 1, 0)
    assert conn["start"]["call_uuid"] == "6f1c"
    assert conn["stop"] == {"type": "stop", "reason": "api", "frames_sent": 2, "frames_dropped": 0}
    assert conn["close_code"] == 1000
    with wave.open(conn["wav"]) as w:
        assert (w.getnchannels(), w.getframerate(), w.getsampwidth(), w.getnframes()) == (2, 16000, 2, 640)
        assert w.readframes(1) == struct.pack("<hh", 100, 100)


@pytest.mark.parametrize("over,expected", [
    ({"version": 2}, "start: version must be 1"),
    ({"version": True}, "start: version must be 1"),
    ({"tap": "a b"}, "start: bad tap name"),
    ({"tap": "x" * 65}, "start: bad tap name"),
    ({"call_uuid": ""}, "start: bad call_uuid"),
    ({"caller": 5}, "start: bad caller"),
    ({"started_at": "2026-12-02 10:00:00"}, "start: started_at is not RFC 3339 UTC"),
    ({"started_at": "2026-13-02T10:00:00Z"}, "start: started_at is not RFC 3339 UTC"),
    ({"format": fmt(rate=44100)}, "start: unsupported rate"),
    ({"format": fmt(rate=[1])}, "start: unsupported rate"),
    ({"format": fmt(layout=["caller"])}, "start: layout and channels do not match"),
    ({"format": fmt(layout=["agent", "caller"])}, "start: layout and channels do not match"),
    ({"format": fmt(encoding="PCMU")}, "start: encoding must be L16"),
    ({"format": fmt(frame_ms=10)}, "start: frame_ms must be 20"),
    ({"format": "L16"}, "start: format is not an object"),
    ({"resumed": "no"}, "start: resumed is not a boolean"),
    ({"last_seq": 4}, "start: last_seq without resumed"),
    ({"metadata": []}, "start: metadata is not an object"),
])
def test_bad_start_is_a_violation(receiver, over, expected):
    assert run(receiver(), start_msg(**over))["violations"] == [expected, NO_STOP]


BAD_DTMF = ["event: missing digit", "event: missing duration_ms", "event: bad digit", "event: bad duration_ms"]


@pytest.mark.parametrize("messages,expected", [
    ([frame(0)], ["audio before start"]),
    ([stop_msg()], ["stop before start"]),
    ([event_msg("pause")], ["event before start"]),
    (['{"type":"later"}'], ["'later' before start"]),
    (["not json"], ["invalid JSON: Expecting value: line 1 column 1 (char 0)"]),
    (["[1]"], ["text message is not a JSON object"]),
    ([start_msg(), '{"type":"stop","type":"stop"}', stop_msg()], ["invalid JSON: duplicate key"]),
    ([start_msg(), start_msg(), stop_msg()], ["second start"]),
    ([start_msg(), '{"type":["x"]}', stop_msg()], ["message without a string type"]),
    ([start_msg(), "{}", stop_msg()], ["message without a string type"]),
    ([start_msg(), event_msg("boo"), stop_msg()], ["event: unknown event"]),
    ([start_msg(), event_msg(["x"]), stop_msg()], ["event: unknown event"]),
    ([start_msg(), '{"type":"event","event":"pause"}', stop_msg()], ["event: missing ts_ms"]),
    ([start_msg(), event_msg("pause", ts_ms=-1), stop_msg()], ["event: bad ts_ms"]),
    ([start_msg(), event_msg("dtmf"), stop_msg()], BAD_DTMF),
    ([start_msg(), event_msg("dtmf", digit="55", duration_ms=1), stop_msg()], ["event: bad digit"]),
    ([start_msg(), '{"type":"stop","reason":"api","frames_sent":1}'], ["stop: missing frames_dropped"]),
    ([start_msg(), frame(0, size=640), stop_msg()], ["audio: bad length 656"]),
    ([start_msg(), b"\x01\x00", stop_msg()], ["audio: bad length 2"]),
    ([start_msg(), frame(0, version=2), stop_msg()], ["audio: header version is not 1"]),
    ([start_msg(), frame(0, reserved=1), stop_msg()], ["audio: reserved is not 0"]),
    ([start_msg(), frame(0, flags=2), stop_msg()], ["audio: unknown flag bits"]),
    ([start_msg(), frame(3), stop_msg()], ["audio: first seq is 3 without gap flag"]),
    ([start_msg(), frame(0), frame(2), stop_msg()], ["audio: hole before seq 2 without gap flag"]),
    ([start_msg(), frame(1, flags=1), frame(1), stop_msg()], ["audio: seq 1 does not follow 1"]),
    ([start_msg(), frame(0, ts=40), frame(1, ts=59), stop_msg()], ["audio: ts_ms advanced too little at seq 1"]),
    ([start_msg(), frame(0), frame(3, flags=1, ts=59), stop_msg()], ["audio: ts_ms advanced too little at seq 3"]),
    ([start_msg(), stop_msg(), frame(0)], ["message after stop"]),
    ([start_msg(), frame(0), frame(1), stop_msg(sent=1)], ["stop: frames_sent 1 is below the 2 received"]),
    # a pause older than audio already received means paused audio was sent
    ([start_msg(), frame(0), frame(1), frame(2), event_msg("pause", 30), stop_msg()],
     ["event: pause at ts_ms 30 is before audio already received (ts_ms 40)"]),
    # a later pause and resume do not cancel the gap flag still owed to the earlier resume
    ([start_msg(), event_msg("pause", 20), event_msg("resume", 100), event_msg("pause", 200),
      event_msg("resume", 300), frame(0, ts=150), frame(1, flags=1, ts=300), stop_msg()],
     ["audio: first frame after resume without gap flag"]),
    ([start_msg(), event_msg("pause", 20), event_msg("resume", 100), event_msg("pause", 200),
      event_msg("resume", 300), frame(0, flags=1, ts=150), frame(1, ts=300), stop_msg()],
     ["audio: first frame after resume without gap flag"]),
    # pause, resume and hold alternate
    ([start_msg(), event_msg("pause"), event_msg("pause"), stop_msg()], ["event: pause while paused"]),
    ([start_msg(), event_msg("resume"), stop_msg()], ["event: resume while not paused"]),
    ([start_msg(), event_msg("hold"), event_msg("hold"), stop_msg()], ["event: hold while held"]),
    ([start_msg(), event_msg("unhold"), stop_msg()], ["event: unhold while not held"]),
    ([start_msg(), event_msg("mute"), event_msg("mute"), stop_msg()], ["event: mute while muted"]),
    ([start_msg(), event_msg("unmute"), stop_msg()], ["event: unmute while not muted"]),
    # audio captured during a pause, whether sent during it or after resume
    ([start_msg(), event_msg("pause", 20), frame(0, ts=40), stop_msg()], ["audio captured while paused (ts_ms 40)"]),
    ([start_msg(), event_msg("pause", 20), event_msg("hold", 30), frame(0, ts=40), stop_msg()],
     ["audio captured while paused (ts_ms 40)"]),
    ([start_msg(), frame(0), event_msg("pause", 20), event_msg("resume", 900), frame(1, ts=500),
      frame(2, flags=1, ts=900), stop_msg()], ["audio captured while paused (ts_ms 500)"]),
    ([start_msg(), frame(0), event_msg("pause", 20), event_msg("resume", 900), frame(1, ts=900), stop_msg()],
     ["audio: first frame after resume without gap flag"]),
])
def test_protocol_violations(receiver, messages, expected):
    r = receiver()
    assert run(r, *messages)["violations"] == expected
    assert r.code == 1


def test_frames_in_flight_when_pause_was_sent_are_accepted(receiver):
    conn = run(receiver(), start_msg(), event_msg("pause", 40), frame(0), frame(1), frame(2),
               event_msg("resume", 900), frame(3, flags=1, ts=900), stop_msg())
    assert conn["violations"] == []


def test_gaps_are_counted(receiver):
    conn = run(receiver(), start_msg(), frame(0), frame(4, flags=1), frame(5, flags=1), stop_msg(sent=3, dropped=3))
    assert conn["violations"] == []
    assert (conn["holes"], conn["missing_frames"], conn["gap_flags"]) == (1, 3, 2)


def test_unknown_types_and_fields_are_ignored_and_recorded(receiver):
    later = {"type": "later", "x": 1}
    conn = run(receiver(), start_msg(extra=1, format=fmt(bits=16)), json.dumps(later), stop_msg())
    assert conn["violations"] == []
    assert (conn["ignored"], conn["ignored_count"]) == ([later], 1)
    assert conn["unknown_fields"] == ["format.bits", "start.extra"]


def test_events_pause_and_resume(receiver):
    messages = [start_msg(), frame(0), event_msg("pause", 20), event_msg("hold", 30), event_msg("unhold", 40),
                event_msg("resume", 900), frame(1, flags=1, ts=900),
                event_msg("dtmf", 910, digit="#", duration_ms=160), stop_msg()]
    conn = run(receiver(), *messages)
    assert conn["violations"] == []
    assert [e["event"] for e in conn["events"]] == ["pause", "hold", "unhold", "resume", "dtmf"]


@pytest.mark.parametrize("rate,layout", [(8000, ["caller"]), (24000, ["agent"]), (48000, ["mixed"]),
                                         (48000, ["caller", "agent"])])
def test_other_rates_and_layouts(receiver, rate, layout):
    size = rate // 50 * len(layout) * 2
    conn = run(receiver(), start_msg(tap="vendor-2", format=fmt(rate, len(layout), layout)),
               frame(0, size=size), stop_msg())
    assert conn["violations"] == []
    with wave.open(conn["wav"]) as w:
        assert (w.getframerate(), w.getnchannels(), w.getnframes()) == (rate, len(layout), rate // 50)


def test_named_taps_are_tracked_separately(receiver):
    r = receiver()
    with client(r) as ws:
        ws.send(start_msg(tap="a"))
        ws.send(frame(0))
    assert run(r, start_msg(tap="b"), stop_msg())["violations"] == []


def reconnect(r, second_start, *frames):
    with client(r) as ws:
        ws.send(start_msg())
        ws.send(frame(0))
        ws.send(frame(1))
    return run(r, second_start, *frames)


def test_resume_after_reconnect(receiver):
    conn = reconnect(receiver(), start_msg(resumed=True, last_seq=2), frame(5, flags=1), stop_msg())
    assert conn["violations"] == []
    assert (conn["resumed"], conn["claimed_last_seq"], conn["first_seq"]) == (True, 2, 5)


@pytest.mark.parametrize("start,frames,expected", [
    (start_msg(), [], "start: reconnect without resumed"),
    (start_msg(resumed=True, last_seq=0), [], "start: last_seq 0 is behind received seq 1"),
    (start_msg(resumed=True, last_seq=1), [frame(2)], "audio: first frame after reconnect without gap flag"),
    (start_msg(resumed=True, last_seq=4), [frame(4, flags=1)], "audio: seq 4 does not follow last_seq 4"),
])
def test_bad_resume(receiver, start, frames, expected):
    assert reconnect(receiver(), start, *frames)["violations"] == [expected, NO_STOP]


def test_restart_after_stop_needs_no_resume(receiver):
    r = receiver()
    with client(r) as ws:
        ws.send(start_msg())
        ws.send(stop_msg())
    assert run(r, start_msg(), stop_msg())["violations"] == []


def test_a_message_the_receiver_refuses_is_a_violation(receiver):
    r = receiver()
    with client(r) as ws:
        ws.send(start_msg())
        ws.send(bytes(70 * 1024))
        with pytest.raises(ConnectionClosed):
            ws.recv(timeout=10)
    assert r.stop()["connections"][0]["violations"] == ["receiver refused a message and closed with 1009"]
    assert r.code == 1


def test_stop_without_close_1000_is_a_violation(receiver):
    r = receiver()
    with client(r) as ws:
        ws.send(start_msg())
        ws.send(stop_msg())
        ws.close(4000)
    assert r.stop()["connections"][0]["violations"] == ["closed with 4000 after stop, expected 1000"]


def dtmf(ts_ms):
    return event_msg("dtmf", ts_ms, digit="5", duration_ms=160)


def first_connection(r, *messages, start=None):
    """A connection that carried messages and then died without a close frame."""
    with client(r) as ws:
        for m in (start or start_msg(), *messages):
            ws.send(m)
        assert ws.ping().wait(10)
        ws.socket.shutdown(socket.SHUT_RDWR)


ANNOUNCE = "reconnect after a pause: pause or resume event not sent right after start"
RESUMED = start_msg(resumed=True, last_seq=0)


@pytest.mark.parametrize("messages,expected", [
    ([RESUMED, event_msg("pause", 20), event_msg("resume", 900), frame(1, flags=1, ts=900), stop_msg()], []),
    ([RESUMED, event_msg("resume", 900), frame(1, flags=1, ts=900), stop_msg()], []),
    ([RESUMED, stop_msg()], [ANNOUNCE]),
    ([RESUMED, event_msg("hold", 30), event_msg("pause", 40), stop_msg()], [ANNOUNCE, "event: pause while paused"]),
    ([RESUMED, event_msg("pause", 20), frame(1, flags=1, ts=500), stop_msg()],
     ["audio captured while paused (ts_ms 500)"]),
    # A later ts_ms is a newer pause: audio buffered between the two was legitimately captured.
    ([RESUMED, event_msg("pause", 800), frame(1, flags=1, ts=500), stop_msg()], []),
])
def test_pause_survives_reconnect(receiver, messages, expected):
    r = receiver()
    first_connection(r, frame(0), event_msg("pause", 20))
    assert run(r, *messages)["violations"] == expected


ANNOUNCE_MUTE = "reconnect after a mute: mute or unmute event not sent right after start"


@pytest.mark.parametrize("messages,expected", [
    ([RESUMED, event_msg("mute", 20), stop_msg()], []),
    ([RESUMED, event_msg("unmute", 500), dtmf(600), stop_msg()], []),
    ([RESUMED, stop_msg()], [ANNOUNCE_MUTE]),
])
def test_mute_survives_reconnect(receiver, messages, expected):
    r = receiver()
    first_connection(r, event_msg("mute", 20), dtmf(400))
    assert run(r, *messages)["violations"] == expected


def test_pause_is_announced_before_mute(receiver):
    r = receiver()
    first_connection(r, event_msg("mute", 20), event_msg("pause", 40))
    assert run(r, RESUMED, event_msg("pause", 40), event_msg("mute", 20), stop_msg())["violations"] == []


def test_a_resume_the_receiver_already_saw_is_repeated_after_reconnect(receiver):
    r = receiver()
    first_connection(r, event_msg("pause", 20), event_msg("resume", 900), frame(0, flags=1, ts=900))
    assert run(r, RESUMED, event_msg("resume", 900), frame(1, flags=1, ts=920), stop_msg())["violations"] == []


def stale(event, ts_ms, last):
    return f"event: {event} at ts_ms {ts_ms} is older than the last pause or resume (ts_ms {last})"


AUDIO_920 = frame(1, flags=1, ts=920)


@pytest.mark.parametrize("messages,expected", [
    ([RESUMED, AUDIO_920, stop_msg()], [ANNOUNCE]),
    ([RESUMED, event_msg("resume", 800), AUDIO_920, stop_msg()], [stale("resume", 800, 900)]),
    ([RESUMED, event_msg("pause", 20), AUDIO_920, stop_msg()], [stale("pause", 20, 900)]),
    ([RESUMED, event_msg("pause", 900), AUDIO_920, stop_msg()], [stale("pause", 900, 900)]),
])
def test_a_finished_pause_is_repeated_after_reconnect_too(receiver, messages, expected):
    r = receiver()
    first_connection(r, event_msg("pause", 20), event_msg("resume", 900), frame(0, flags=1, ts=900))
    assert run(r, *messages)["violations"] == expected


def test_a_repeated_pause_cannot_move_backwards(receiver):
    r = receiver()
    first_connection(r, event_msg("pause", 20))
    assert run(r, start_msg(resumed=True), event_msg("pause", 10), stop_msg())["violations"] == [
        stale("pause", 10, 20)]


@pytest.mark.parametrize("before,after", [
    ([dtmf(7000)], [dtmf(10)]),
    ([event_msg("pause", 20), event_msg("resume", 7000)], [event_msg("resume", 7000), dtmf(10)]),
])
def test_the_event_clock_survives_reconnect_without_audio(receiver, before, after):
    r = receiver()
    first_connection(r, *before)
    assert run(r, start_msg(resumed=True), *after, stop_msg())["violations"] == [
        "event: ts_ms went back to 10 after a reconnect (was 7000)"]


@pytest.mark.parametrize("over", [{}, {"call_uuid": "other"}])
def test_resumed_without_anything_to_resume(receiver, over):
    r = receiver()
    if over:
        first_connection(r)
    assert run(r, start_msg(resumed=True, **over), stop_msg())["violations"] == [
        "start: resumed, but this call and tap have no unfinished connection"]


@pytest.mark.parametrize("over", [{}, {"resumed": True}, {"resumed": True, "started_at": "2026-12-02T10:00:09Z"}])
def test_no_reconnect_after_obeying_the_receivers_stop(receiver, over):
    r = receiver("--stop-after", "0")
    with client(r) as ws:
        ws.send(start_msg())
        ws.recv(timeout=10)
        ws.send(stop_msg("server"))
    assert run(r, start_msg(**over), stop_msg())["violations"] == [
        "start: reconnect after the receiver's stop"]


RESTARTED = start_msg(resumed=True, last_seq=41)


@pytest.mark.parametrize("messages,expected", [
    ([RESTARTED, frame(45, flags=1), stop_msg()], []),
    # the tap may have paused or been held before the receiver restarted
    ([RESTARTED, event_msg("resume", 500), event_msg("unhold", 600), frame(45, flags=1), stop_msg()], []),
    ([RESTARTED, event_msg("pause", 500), stop_msg()], []),
    ([RESTARTED, frame(45), stop_msg()], ["audio: first frame after reconnect without gap flag"]),
    ([RESTARTED, frame(41, flags=1), stop_msg()], ["audio: seq 41 does not follow last_seq 41"]),
    ([start_msg(resumed=True, last_seq=-1), stop_msg()], ["start: bad last_seq"]),
])
def test_expected_restart_accepts_an_unknown_resumed_tap(receiver, messages, expected):
    conn = run(receiver("--expect-restart"), *messages)
    assert conn["violations"] == expected
    assert conn["claimed_last_seq"] == json.loads(messages[0])["last_seq"]


def test_expected_restart_does_not_revive_a_stopped_tap(receiver):
    r = receiver("--expect-restart")
    with client(r) as ws:
        ws.send(start_msg())
        ws.send(stop_msg())
    assert run(r, start_msg(resumed=True), stop_msg())["violations"] == [
        "start: resumed, but this call and tap have no unfinished connection"]


LATER = "2026-12-02T10:00:09Z"


def test_a_new_start_after_a_server_stop_is_accepted(receiver):
    r = receiver("--stop-after", "0")
    with client(r) as ws:
        ws.send(start_msg())
        ws.recv(timeout=10)
        ws.send(stop_msg("server"))
    assert run(r, start_msg(started_at=LATER), stop_msg())["violations"] == []


def test_a_silent_reconnect_while_paused_is_a_violation(receiver):
    r = receiver()
    first_connection(r, event_msg("pause", 20))
    with client(r) as ws:
        ws.send(start_msg(resumed=True))
        assert ws.ping().wait(10)
        conn = r.stop()["connections"][1]
    assert conn["violations"] == [ANNOUNCE]


@pytest.mark.parametrize("second,expected", [
    ([RESUMED, frame(1, flags=1, ts=10), stop_msg()], ["audio: ts_ms advanced too little at seq 1"]),
    ([start_msg(resumed=True, last_seq=0, started_at="2026-12-02T10:00:09Z"), stop_msg()],
     ["start: started_at changed across connections"]),
])
def test_the_tap_clock_survives_reconnect(receiver, second, expected):
    r = receiver()
    first_connection(r, frame(0))
    assert run(r, *second)["violations"] == expected


def test_a_connection_without_frames_keeps_the_tap_state(receiver):
    r = receiver()
    first_connection(r, frame(0), frame(1))
    first_connection(r, start=start_msg(resumed=True, last_seq=1))
    assert run(r, start_msg(resumed=True), stop_msg())["violations"] == [
        "start: last_seq None is behind received seq 1"]


def test_two_open_connections_for_one_call_and_tap(receiver):
    r = receiver()
    with client(r) as ws:
        ws.send(start_msg())
        assert ws.ping().wait(10)
        with client(r) as second:
            second.send(start_msg(resumed=True))
            second.send(stop_msg())
        ws.send(stop_msg())
    assert r.stop()["connections"][1]["violations"] == ["second connection for this call and tap while one is open"]


def test_death_without_a_close_frame_is_not_a_violation(receiver):
    r = receiver()
    first_connection(r, frame(0))
    assert r.stop()["violations_total"] == 0


@pytest.mark.parametrize("code", [1000, 1001, 4000])
def test_close_with_any_code_without_stop_is_a_violation(receiver, code):
    r = receiver()
    with client(r) as ws:
        ws.send(start_msg())
        ws.close(code)
    assert r.stop()["connections"][0]["violations"] == [f"closed with {code} without stop"]


def test_offering_compression_is_a_violation(receiver):
    conn = run(receiver(), start_msg(), stop_msg(), compression="deflate")
    assert conn["violations"] == ["client offered permessage-deflate"]


@pytest.mark.parametrize("reply,expected", [
    ([], ["the receiver sent stop and got no stop back"]),
    ([stop_msg("api")], ["answered the receiver's stop with reason 'api', not 'server'"]),
])
def test_the_receivers_stop_must_be_obeyed(receiver, reply, expected):
    r = receiver("--stop-after", "0")
    with client(r) as ws:
        ws.send(start_msg())
        assert json.loads(ws.recv(timeout=10)) == {"type": "stop", "reason": "receiver-test"}
        for m in reply:
            ws.send(m)
    assert r.stop()["connections"][0]["violations"] == expected
    assert r.code == 1



TOKEN = "s3cret-token"


def test_wrong_or_missing_subprotocol_is_refused(receiver):
    r = receiver()
    for offered in ([], ["other"]):
        with pytest.raises(InvalidStatus):
            client(r, subprotocols=offered)
    assert r.stop()["connections"] == []


def test_compression_is_never_negotiated(receiver):
    r = receiver()
    with client(r, compression="deflate") as ws:
        assert ws.subprotocol == V1
        assert "Sec-WebSocket-Extensions" not in ws.response.headers


@pytest.mark.parametrize("headers", [
    {}, {"Authorization": "Bearer wrong"}, {"Authorization": TOKEN}, {"Authorization": "Bearer \u00e9"},
])
def test_bad_bearer_gets_401_before_the_upgrade(receiver, headers):
    r = receiver(env={**os.environ, "RECEIVER_TOKEN": TOKEN})
    with pytest.raises(InvalidStatus) as refused:
        client(r, additional_headers=headers)
    assert refused.value.response.status_code == 401
    summary = r.stop()
    assert (summary["rejected_401"], summary["connections"]) == (1, [])


@pytest.mark.parametrize("status", [403, 404, 503])
def test_refuse_answers_every_upgrade_with_that_status(receiver, status):
    r = receiver("--refuse", str(status))
    for _ in range(2):
        with pytest.raises(InvalidStatus) as refused:
            client(r)
        assert refused.value.response.status_code == status
    summary = r.stop()
    assert (summary["refused"], summary["rejected_401"], summary["connections"]) == (2, 0, [])


def test_refuse_takes_only_a_status_the_tests_use(receiver):
    with pytest.raises(AssertionError):
        receiver("--refuse", "200")


def test_good_bearer_from_a_file_is_accepted_and_never_printed(receiver, tmp_path):
    (tmp_path / "token").write_text(TOKEN + "\n")
    r = receiver("--token-file", str(tmp_path / "token"))
    with client(r, additional_headers={"Authorization": f"Bearer {TOKEN}"}) as ws:
        ws.send(start_msg())
        ws.send(stop_msg())
    assert r.stop()["violations_total"] == 0
    assert TOKEN not in json.dumps(r.summary) + "".join(r.log)


CRED = "rx-user:pa ss:word"
BASIC = "Basic " + base64.b64encode(CRED.encode()).decode()


@pytest.mark.parametrize("headers", [
    {}, {"Authorization": f"Bearer {CRED}"}, {"Authorization": "Basic " + base64.b64encode(b"rx-user:wrong").decode()},
    {"Authorization": BASIC.lower()}, {"Authorization": "Basic \u00e9"},
])
def test_bad_basic_gets_401_with_a_basic_challenge(receiver, headers):
    r = receiver(env={**os.environ, "RECEIVER_CRED": CRED})
    with pytest.raises(InvalidStatus) as refused:
        client(r, additional_headers=headers)
    assert refused.value.response.status_code == 401
    assert refused.value.response.headers["WWW-Authenticate"] == "Basic"
    summary = r.stop()
    assert (summary["rejected_401"], summary["connections"]) == (1, [])


def test_good_basic_from_a_file_is_accepted_and_never_printed(receiver, tmp_path):
    (tmp_path / "cred").write_text(CRED + "\n")
    r = receiver("--cred-file", str(tmp_path / "cred"))
    with client(r, additional_headers={"Authorization": BASIC}) as ws:
        ws.send(start_msg())
        ws.send(stop_msg())
    assert r.stop()["violations_total"] == 0
    printed = json.dumps(r.summary) + "".join(r.log)
    assert CRED not in printed and "pa ss:word" not in printed and BASIC[6:] not in printed


@pytest.fixture(scope="module")
def pki(tmp_path_factory):
    path = tmp_path_factory.mktemp("pki")
    subprocess.run(["sh", str(HERE / "pki" / "gen.sh"), str(path)], check=True, capture_output=True)
    return path


def tls_context(pki, ca="ca", cert=None):
    context = ssl.create_default_context(cafile=pki / f"{ca}.crt")
    if cert:
        context.load_cert_chain(pki / f"{cert}.crt", pki / f"{cert}.key")
    return context


def tls_receiver(receiver, pki, *args, server="server"):
    return receiver("--cert", str(pki / f"{server}.crt"), "--key", str(pki / f"{server}.key"), *args, scheme="wss")


def session(r, context):
    with client(r, ssl=context) as ws:
        ws.send(start_msg())
        ws.send(stop_msg())


def test_tls_with_the_test_ca(receiver, pki):
    r = tls_receiver(receiver, pki)
    session(r, tls_context(pki))
    assert r.stop()["violations_total"] == 0


@pytest.mark.parametrize("ca,server", [("wrong-ca", "server"), ("ca", "wrong-host")])
def test_tls_client_can_reject_the_server(receiver, pki, ca, server):
    r = tls_receiver(receiver, pki, server=server)
    with pytest.raises(ssl.SSLCertVerificationError):
        session(r, tls_context(pki, ca=ca))


@pytest.mark.filterwarnings("ignore::DeprecationWarning")
def test_tls_below_1_2_is_refused(receiver, pki):
    r = tls_receiver(receiver, pki)
    context = tls_context(pki)
    context.set_ciphers("DEFAULT:@SECLEVEL=0")
    context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_1
    with pytest.raises(ssl.SSLError):
        session(r, context)


def test_tls12_ciphers_limits_what_is_offered(receiver, pki):
    r = tls_receiver(receiver, pki, "--tls12-ciphers", "ECDHE-ECDSA-AES128-SHA")
    context = tls_context(pki)
    context.set_ciphers("ECDHE-ECDSA-AES128-SHA")
    with client(r, ssl=context) as ws:
        assert ws.socket.version() == "TLSv1.2" and ws.socket.cipher()[0] == "ECDHE-ECDSA-AES128-SHA"
        ws.send(start_msg())
        ws.send(stop_msg())
    context = tls_context(pki)
    context.set_ciphers("ECDHE-ECDSA-AES128-GCM-SHA256")
    with pytest.raises(ssl.SSLError):
        session(r, context)


def test_mtls_accepts_a_client_cert_and_reports_it(receiver, pki):
    r = tls_receiver(receiver, pki, "--client-ca", str(pki / "ca.crt"))
    session(r, tls_context(pki, cert="client"))
    assert r.stop()["connections"][0]["client_cn"] == "client"


@pytest.mark.parametrize("cert", [None, "wrong-client"])
def test_mtls_rejects(receiver, pki, cert):
    r = tls_receiver(receiver, pki, "--client-ca", str(pki / "ca.crt"))
    with pytest.raises((ssl.SSLError, ConnectionError, InvalidHandshake, ConnectionClosed)):
        session(r, tls_context(pki, cert=cert))
    assert r.stop()["connections"] == []


def test_pki_keys_are_private_and_nothing_else_is_left(pki):
    assert {p.stat().st_mode & 0o777 for p in pki.glob("*.key")} == {0o600}
    assert {p.suffix for p in pki.iterdir()} == {".crt", ".key"}


@pytest.mark.parametrize("args,reason", [
    ([], "--cert and --key are required"),
    (["--cert", "x.crt"], "--cert and --key are required"),
    (["--insecure", "--client-ca", "x.crt"], "--insecure excludes"),
    (["--insecure", "--token-file", "/dev/null"], "--token-file: the file is empty"),
    (["--insecure", "--token-file", "/nonexistent"], "--token-file: "),
    (["--insecure", "--cred-file", "/dev/null"], "--cred-file: the file is empty"),
])
def test_bad_options_do_not_start(tmp_path, args, reason):
    done = subprocess.run([sys.executable, str(HERE / "receiver.py"), "--port", "0", "--out", str(tmp_path), *args],
                          capture_output=True, text=True, timeout=30)
    assert done.returncode == 2 and reason in done.stderr and "LISTENING" not in done.stderr


@pytest.mark.parametrize("cred,token,reason", [
    (":no-user", None, "--cred-file: not user:password"), ("no-colon", None, "--cred-file: not user:password"),
    (CRED, TOKEN, "--token-file excludes --cred-file"),
])
def test_bad_cred_options_do_not_start(tmp_path, cred, token, reason):
    (tmp_path / "cred").write_text(cred)
    extra = ["--token-file", str(tmp_path / "cred")] if token else []
    done = subprocess.run([sys.executable, str(HERE / "receiver.py"), "--port", "0", "--out", str(tmp_path),
                           "--insecure", "--cred-file", str(tmp_path / "cred"), *extra],
                          capture_output=True, text=True, timeout=30)
    assert done.returncode == 2 and reason in done.stderr and "LISTENING" not in done.stderr
    assert cred not in done.stderr


def test_request_headers_are_reported_without_authorization(receiver):
    r = receiver(env={**os.environ, "RECEIVER_TOKEN": TOKEN})
    conn = run(r, start_msg(), additional_headers={"Authorization": f"Bearer {TOKEN}", "X-Tenant": "a"})
    assert conn["path"] == "/tap" and conn["headers"]["x-tenant"] == "a"
    assert "authorization" not in conn["headers"] and TOKEN not in json.dumps(r.summary)



def ping_answered(ws, timeout=3):
    return ws.ping().wait(timeout)


def test_stall_stops_reading(receiver):
    r = receiver("--stall-after", "2")
    with client(r, close_timeout=1) as ws:
        for m in (start_msg(), frame(0), frame(1)):
            ws.send(m)
        r.wait_for("FAULT stall")
        ws.send(frame(2))
        assert not ping_answered(ws, 1)
        conn = r.stop()["connections"][0]
    assert (conn["frames"], conn["faults"]) == (2, ["stall"])


def test_slow_reads_slower_than_real_time(receiver):
    r = receiver("--slow", "5", "--max-connections", "1")
    began = time.monotonic()
    with client(r, close_timeout=20) as ws:
        ws.send(start_msg())
        for seq in range(20):
            ws.send(frame(seq))
        ws.send(stop_msg())
    assert r.proc.wait(20) == 0  # --max-connections ends the run without a signal
    assert time.monotonic() - began >= 2.0
    assert r.stop()["connections"][0]["frames"] == 20


def test_drop_aborts_without_a_close_frame_once(receiver):
    r = receiver("--drop-after", "2")
    with client(r) as ws:
        for m in (start_msg(), frame(0), frame(1)):
            ws.send(m)
        with pytest.raises(ConnectionClosed) as closed:
            ws.recv(timeout=5)
        assert closed.value.rcvd is None
    # Only the first connection gets the fault, so the reconnect works.
    conn = run(r, start_msg(resumed=True, last_seq=1), frame(2, flags=1), frame(3), frame(4), stop_msg())
    assert (conn["violations"], conn["faults"], conn["frames"]) == ([], [], 3)
    assert r.summary["connections"][0]["faults"] == ["drop"]


def test_no_pong_keeps_reading(receiver):
    r = receiver("--no-pong-after", "1")
    with client(r, close_timeout=5) as ws:
        ws.send(start_msg())
        assert ping_answered(ws)
        ws.send(frame(0))
        r.wait_for("FAULT no-pong")
        assert not ping_answered(ws, 1)
        for seq in range(1, 6):
            ws.send(frame(seq))
        ws.send(stop_msg())
    conn = r.stop()["connections"][0]
    assert (conn["frames"], conn["faults"], conn["violations"]) == (6, ["no-pong"], [])


def test_server_stop(receiver):
    r = receiver("--stop-after", "2")
    with client(r) as ws:
        for m in (start_msg(), frame(0), frame(1)):
            ws.send(m)
        assert json.loads(ws.recv(timeout=5)) == {"type": "stop", "reason": "receiver-test"}
        ws.send(stop_msg("server", sent=2))
    conn = r.stop()["connections"][0]
    assert (conn["faults"], conn["stop"]["reason"], conn["violations"]) == (["stop"], "server", [])


def test_faults_can_apply_to_every_connection(receiver):
    r = receiver("--stop-after", "0", "--fault-connections", "0")
    for call in ("first", "second"):
        with client(r) as ws:
            ws.send(start_msg(call_uuid=call))
            assert json.loads(ws.recv(timeout=5))["type"] == "stop"
            ws.send(stop_msg("server"))
    conns = r.stop()["connections"]
    assert [(c["faults"], c["violations"]) for c in conns] == [(["stop"], []), (["stop"], [])]


def test_sigterm_with_an_open_connection_still_writes_wav_and_summary(receiver):
    r = receiver()
    with client(r, close_timeout=1) as ws:
        ws.send(start_msg())
        ws.send(frame(0))
        assert ping_answered(ws)  # everything sent before the ping has been read
        reader = threading.Thread(target=lambda: list(ws), daemon=True)
        reader.start()
        conn = r.stop()["connections"][0]
    assert (conn["frames"], conn["close_code"] is not None, r.code) == (1, True, 0)
    with wave.open(conn["wav"]) as w:
        assert w.getnframes() == 320



DRACHTIO = "audio.drachtio.org"


def test_drachtio_metadata_then_raw_pcm(receiver):
    r = receiver("--drachtio", "--rate", "8000", "--channels", "1")
    conn = run(r, '{"call":"1"}', b"\x01\x00" * 160, b"\x01\x00" * 160, subprotocols=[DRACHTIO])
    assert (conn["violations"], conn["metadata"], conn["frames"]) == ([], {"call": "1"}, 2)
    with wave.open(conn["wav"]) as w:
        assert (w.getframerate(), w.getnchannels(), w.getnframes()) == (8000, 1, 320)


@pytest.mark.parametrize("messages,expected", [
    ([b"\x00\x00"], "audio before metadata"),
    (["[1]"], "text message is not a JSON object"),
    (["{}", "{}"], "text after metadata"),
    (["{}", b"\x00\x00\x00"], "audio: bad length 3"),
    (["{}", b""], "audio: bad length 0"),
])
def test_drachtio_violations(receiver, messages, expected):
    conn = run(receiver("--drachtio"), *messages, subprotocols=[DRACHTIO])
    assert conn["violations"] == [expected]


def test_drachtio_mode_refuses_v1(receiver):
    with pytest.raises(InvalidStatus):
        client(receiver("--drachtio"))
