# SPDX-License-Identifier: MPL-2.0
"""Muted and held mod_conference members, against test/receiver.py.

Two SIP members, A (tapped) and B, send RTP from this process. Each 20 ms PCMU packet is one byte value
repeated, so at 8 kHz a sample can be counted by the value it came from. QUIET decodes to 0.

Tests named test_known_gap_* assert what the module does NOT cover (docs/LIMITS.md). If one fails, the
behaviour changed: update LIMITS.md with it.
"""
import collections
import subprocess
import threading
import time
import uuid as uuidlib

import pytest

import test_module as t
from test_module import (channels, clean, ev, exists, free_port, fs, hangup, no_taps, password,  # noqa: F401
                         receiver, reset, sofia, start, status, wait_for, wss)

QUIET = 0xFF
SPOKEN = 3000  # of the 4800 samples of one 0.6 s phase
LOAD_PROCESSES = 20


class Leg(t.RtpCallee):
    """A SIP callee that sends self.value in every packet and counts the bytes it hears."""

    def __init__(self):
        super().__init__()
        self.value, self.got, self.silent = QUIET, collections.Counter(), False
        self.marks = None  # a list: each packet gets its own value, and (value, send time) is appended
        self.rtp.settimeout(0.2)
        self.stop = False
        self.threads = [threading.Thread(target=f, daemon=True) for f in (self._tx, self._rx)]
        for th in self.threads:
            th.start()

    def _tx(self):
        due = time.monotonic()
        while not self.stop:
            if self.dest and not self.silent:
                marks, value = self.marks, self.value
                if marks is not None:
                    value = 0x10 + len(marks)
                    marks.append((value, time.monotonic()))
                self.send(value)
            due += 0.02
            time.sleep(max(0, due - time.monotonic()))

    def _rx(self):
        while not self.stop:
            try:
                data = self.rtp.recv(2000)
            except OSError:
                continue
            self.got.update(data[12:])

    def speak(self, value, seconds=0.6):
        self.value = value
        time.sleep(seconds)
        self.value = QUIET
        time.sleep(0.3)

    def end(self):
        self.stop = True
        for th in self.threads:
            th.join()
        self.close()


class Room:
    def __init__(self, fs, legs, profile="default"):
        self.fs, self.legs, self.profile = fs, legs, profile
        self.name = f"c{uuidlib.uuid4().hex[:8]}"

    def join(self, flags="", variables="", app=None):
        leg, uuid = Leg(), str(uuidlib.uuid4())
        self.legs.append(leg)
        app = app or f"conference({self.name}@{self.profile}{flags})"
        reply = self.fs.api(f"originate {{origination_uuid={uuid},absolute_codec_string=PCMU{variables}}}"
                            f"sofia/caller/m@127.0.0.1:{leg.sip.getsockname()[1]} &{app}")
        assert reply.startswith("+OK"), reply
        wait_for(lambda: self.member(uuid), what="a conference member")
        time.sleep(0.5)
        return leg, uuid

    def member(self, uuid, name=None):
        rows = self.fs.api(f"conference {name or self.name} list").splitlines()
        return next((r.split(";")[0] for r in rows if uuid in r), None)

    def cmd(self, verb, uuid, name=None):
        reply = self.fs.api(f"conference {name or self.name} {verb} {self.member(uuid, name)}")
        assert "-ERR" not in reply, reply
        time.sleep(0.3)  # the event, then one media callback
        return reply


@pytest.fixture(scope="session")
def conference(sofia):
    if sofia.api("module_exists mod_conference") != "true":
        assert sofia.api("load mod_conference").startswith("+OK")
    return sofia


@pytest.fixture
def rooms(conference):
    legs = []
    yield lambda profile="default": Room(conference, legs, profile)
    conference.api("hupall normal_clearing")
    for leg in legs:
        leg.end()


def tap(fs, uuid, rx, **opts):
    assert start(fs, uuid, wss(rx.port), dict({"rate": 8000}, **opts)) == "+OK"
    time.sleep(0.5)


def finish(fs, ev, rx, *uuids):
    """Hang the calls up and return the receiver's connections, all clean, in the order they began."""
    for uuid in uuids:
        hangup(fs, uuid)
    no_taps(fs)
    return clean(rx.stop())


def heard(conn, value, channel=0):
    return count(conn["wav"], value, channel)


def count(wav, value, channel=0):
    return sum(1 for x in channels(wav)[1][channel] if x == t.ulaw(value))


def mutes(conn):
    return [e["event"] for e in conn["events"] if e["event"] in ("mute", "unmute")]


def by_tap(conns, uuid, name="default"):
    return next(c for c in conns if c["start"]["call_uuid"] == uuid and c["start"]["tap"] == name)


def test_tap_then_mute_and_unmute(rooms, conference, ev):
    """While A is muted its audio is silence in the tap, B hears nothing, and no sample goes missing."""
    rx, room = receiver("conf-mute"), rooms()
    (a, ua), (b, ub) = room.join(), room.join()
    began = time.monotonic()
    assert start(conference, ua, wss(rx.port), {"rate": 8000}) == "+OK"
    started = time.monotonic()
    tap(conference, ub, rx)
    before = t.stats(conference)
    a.speak(0x10)
    room.cmd("mute", ua)
    a.speak(0x11)
    assert status(conference, ua)["muted"] is True
    room.cmd("unmute", ua)
    a.speak(0x12)
    after = t.stats(conference)
    assert [after[k] - before[k] for k in ("mutes_applied", "unmutes_applied")] == [1, 1]
    assert after["frames_silenced"] > before["frames_silenced"]
    # the conference itself is unchanged
    assert b.got[0x10] > SPOKEN and b.got[0x11] == 0 and b.got[0x12] > SPOKEN, b.got
    ending = time.monotonic()
    hangup(conference, ua)
    ev.wait("stopped", ua)
    ended = time.monotonic()
    conns = finish(conference, ev, rx, ub)
    mine, other = by_tap(conns, ua), by_tap(conns, ub)
    assert heard(mine, 0x10) > SPOKEN and heard(mine, 0x11) == 0 and heard(mine, 0x12) > SPOKEN
    assert heard(other, 0x11, channel=1) == 0 and heard(other, 0x10, channel=1) > SPOKEN
    assert mutes(mine) == ["mute", "unmute"] and mutes(other) == []
    # same timeline: no hole, nothing dropped, and as long as the call
    seconds = mine["audio_bytes"] / (8000 * 2 * 2)
    assert mine["holes"] == 0 and mine["stop"]["frames_dropped"] == 0
    assert ending - started - 0.25 <= seconds <= ended - began + 0.1, (seconds, ending - started, ended - began)
    # ts_ms of the events marks the silent stretch exactly
    muted_at, unmuted_at = (e["ts_ms"] for e in mine["events"] if e["event"] in ("mute", "unmute"))
    assert 500 < unmuted_at - muted_at < 3000
    assert not any(channels(mine["wav"])[1][0][(muted_at + 1) * 8:unmuted_at * 8])


def test_taps_started_on_a_muted_member_in_every_mix(rooms, conference, ev):
    """A tap that starts on a muted leg says so at ts_ms 0. Only the caller side is silenced: mixed and
    mono-agent keep the other member. A second tap, and a restarted one, take the same state."""
    rx, room = receiver("conf-mixes"), rooms()
    (a, ua), (b, ub) = room.join(), room.join()
    room.cmd("mute", ua)
    for name, mix in (("st", "stereo"), ("mc", "mono-caller"), ("mx", "mixed"), ("ma", "mono-agent")):
        tap(conference, ua, rx, name=name, mix=mix)
    a.speak(0x13)
    b.speak(0x20)
    assert conference.api(f"audio_tap {ua} stop st") == "+OK"
    tap(conference, ua, rx, name="st")
    a.speak(0x14)
    room.cmd("unmute", ua)
    a.speak(0x15)
    conns = finish(conference, ev, rx, ua, ub)
    first, again = (c for c in conns if c["start"]["tap"] == "st")
    mc, mx, ma = (by_tap(conns, ua, n) for n in ("mc", "mx", "ma"))
    assert heard(first, 0x13) == 0 and heard(first, 0x20, channel=1) > SPOKEN
    assert heard(again, 0x14) == 0 and heard(again, 0x15) > SPOKEN
    assert heard(mc, 0x13) == 0 and heard(mc, 0x14) == 0 and heard(mc, 0x15) > SPOKEN
    assert heard(mx, 0x13) == 0 and heard(mx, 0x20) > SPOKEN and heard(mx, 0x15) > SPOKEN
    assert heard(ma, 0x20) > SPOKEN and heard(ma, 0x13) == 0
    assert mutes(first) == ["mute"] and first["events"][0]["ts_ms"] == 0
    for conn in (again, mc, mx, ma):
        assert mutes(conn) == ["mute", "unmute"] and conn["holes"] == 0, mutes(conn)


def test_join_muted(rooms, conference, ev):
    """Joining muted sends only add-member with Speak false."""
    rx, room = receiver("conf-join"), rooms()
    (a, ua), _ = room.join("+flags{mute}"), room.join()
    tap(conference, ua, rx)
    a.speak(0x16)
    room.cmd("unmute", ua)
    a.speak(0x17)
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x16) == 0 and heard(conn, 0x17) > SPOKEN and mutes(conn) == ["mute", "unmute"]


def test_mute_detect_and_tmute(rooms, conference, ev):
    """mute-detect members are never hard muted by FreeSWITCH; the tap silences them all the same."""
    rx, room = receiver("conf-detect"), rooms()
    (a, ua), _ = room.join("+flags{mute-detect}"), room.join()
    tap(conference, ua, rx)
    room.cmd("tmute", ua)
    a.speak(0x18)
    room.cmd("tmute", ua)
    a.speak(0x19)
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x18) == 0 and heard(conn, 0x19) > SPOKEN and mutes(conn) == ["mute", "unmute"]


def test_conference_hold(rooms, conference, ev):
    """Held is silent too. Unhold of a member who is also muted stays silent."""
    rx, room = receiver("conf-hold"), rooms()
    (a, ua), (b, _) = room.join(), room.join()
    tap(conference, ua, rx)
    room.cmd("hold", ua)
    a.speak(0x1A)
    room.cmd("unhold", ua)
    a.speak(0x1B)
    room.cmd("mute", ua)
    room.cmd("hold", ua)
    room.cmd("unhold", ua)
    a.speak(0x1C)
    assert b.got[0x1A] == 0 and b.got[0x1C] == 0 and b.got[0x1B] > SPOKEN
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x1A) == 0 and heard(conn, 0x1B) > SPOKEN and heard(conn, 0x1C) == 0
    assert mutes(conn) == ["mute", "unmute", "mute"]


def test_mute_while_paused(rooms, conference, ev):
    """Pause still sends no audio. The mute event is sent, and the audio after resume is silent."""
    rx, room = receiver("conf-pause"), rooms()
    (a, ua), _ = room.join(), room.join()
    tap(conference, ua, rx)
    assert conference.api(f"audio_tap {ua} pause") == "+OK"
    a.speak(0x1D)
    room.cmd("mute", ua)
    assert conference.api(f"audio_tap {ua} resume") == "+OK"
    a.speak(0x1E)
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x1D) == 0 and heard(conn, 0x1E) == 0
    assert [e["event"] for e in conn["events"]] == ["pause", "mute", "resume"]


def test_mute_is_announced_again_after_a_reconnect(rooms, conference, ev):
    rx, room = receiver("conf-reconnect", "--drop-after", "100"), rooms()
    (a, ua), _ = room.join(), room.join()
    room.cmd("mute", ua)
    tap(conference, ua, rx)
    ev.wait("reconnect", ua, timeout=30)
    a.speak(0x1F)
    first, second = finish(conference, ev, rx, ua)
    assert mutes(first) == ["mute"] and mutes(second) == ["mute"]
    assert heard(second, 0x1F) == 0


def test_a_full_event_queue_keeps_the_mute_state(rooms, conference, ev):
    """Mute and unmute get into a full queue, so a receiver that connects late is told the truth."""
    port, room = free_port(), rooms()
    (a, ua), _ = room.join(), room.join()
    assert start(conference, ua, wss(port), {"rate": 8000}) == "+OK"
    conference.api(f"uuid_recv_dtmf {ua} {'A' * 80}@100")
    wait_for(lambda: status(conference, ua)["events_dropped"] > 0, 40, what="a full event queue")
    for verb in ("mute", "unmute", "mute"):
        room.cmd(verb, ua)
    rx = receiver("conf-full", port=port)
    ev.wait("connect", ua, timeout=30)
    a.speak(0x21)
    conn, = finish(conference, ev, rx, ua)
    assert mutes(conn) == ["mute"] and heard(conn, 0x21) == 0


def test_leaving_the_conference_while_muted(rooms, conference, ev):
    """del-member ends the mute: the call goes on and is heard. Joining muted again mutes again."""
    rx, room = receiver("conf-leave"), rooms()
    (a, ua), _ = room.join(), room.join()
    tap(conference, ua, rx)
    room.cmd("mute", ua)
    assert conference.api(f"uuid_transfer {ua} park inline").startswith("+OK")
    time.sleep(1)
    assert exists(conference, ua) and not room.member(ua)
    a.speak(0x22)
    assert conference.api(f"uuid_transfer {ua} conference:{room.name}@default+flags{{mute}} inline").startswith("+OK")
    wait_for(lambda: room.member(ua), what="a member again")
    time.sleep(0.5)
    a.speak(0x23)
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x22) > SPOKEN and heard(conn, 0x23) == 0
    assert mutes(conn) == ["mute", "unmute", "mute"]


def test_transfer_between_conferences_while_muted(rooms, conference, ev):
    """The mute does not follow a transfer: the member arrives unmuted, and the tap follows."""
    rx, room = receiver("conf-transfer"), rooms()
    (a, ua), _ = room.join(), room.join()
    other = rooms()
    other.join()
    tap(conference, ua, rx)
    room.cmd("mute", ua)
    reply = conference.api(f"conference {room.name} transfer {other.name} {room.member(ua)}")
    assert "OK" in reply, reply
    wait_for(lambda: other.member(ua), what="the member in the other conference")
    time.sleep(1)
    a.speak(0x24)
    row = next(r for r in conference.api(f"conference {other.name} list").splitlines() if ua in r).split(";")
    conn, = finish(conference, ev, rx, ua)
    assert "speak" in row[5].split("|"), row
    assert heard(conn, 0x24) > SPOKEN and mutes(conn) == ["mute", "unmute"]


def leak(rooms, conference, ev, name, trials=20):
    """Speech runs on, every 20 ms packet with its own value, and A is muted in the middle of it. Returns per
    trial the send time of the last packet the tap heard, in ms after the mute command was sent. Positive:
    speech spoken after the command leaked. Negative: speech spoken before it was silenced too."""
    rx, room = receiver(name), rooms()
    (a, ua), _ = room.join(), room.join()
    tap(conference, ua, rx)
    mid = room.member(ua)
    sent = []
    for i in range(trials):
        marks = []
        a.marks = marks
        time.sleep(0.5 + i * 0.001)  # spread the command over the 20 ms packet period
        began = time.monotonic()
        assert "OK" in conference.api(f"conference {room.name} mute {mid}")
        time.sleep(0.3)
        a.marks = None
        time.sleep(0.3)
        room.cmd("unmute", ua)
        sent.append((began, marks))
    conn, = finish(conference, ev, rx, ua)
    # one run of speech per trial, cut off by the mute
    runs, quiet = [], 1000
    for x in channels(conn["wav"])[1][0]:
        if abs(x) > 1:  # -1 is FreeSWITCH's fill for a read it has no audio for
            if quiet >= 1000:
                runs.append([])
            runs[-1].append(x)
            quiet = 0
        else:
            quiet += 1
    assert len(runs) == trials, [len(r) for r in runs]
    out = []
    for run, (began, marks) in zip(runs, sent):
        values = {t.ulaw(value): when for value, when in marks}
        out.append(round((values[run[-1]] - began) * 1000))
    return out


def test_known_gap_leak_after_mute(rooms, conference, ev):
    """Known gap: the tap learns of a mute from an event, so audio read before it arrives gets through.
    Idle and with busy processes. The bound is loose on purpose; the numbers are printed."""
    idle = leak(rooms, conference, ev, "conf-leak-idle")
    busy = [subprocess.Popen(["sha256sum", "/dev/zero"], stdout=subprocess.DEVNULL) for _ in range(LOAD_PROCESSES)]
    try:
        time.sleep(1)
        assert all(p.poll() is None for p in busy)
        loaded = leak(rooms, conference, ev, "conf-leak-load")
    finally:
        for p in busy:
            p.kill()
            p.wait()
    print(f"leak: last heard packet, ms after the mute command, idle: {idle}")
    print(f"leak: last heard packet, ms after the mute command, {LOAD_PROCESSES} busy processes: {loaded}")
    assert max(idle + loaded) < 500, (idle, loaded)


def test_known_gap_suppressed_mute_events(rooms, conference, ev):
    """suppress-events mute-member,hold-member also hides unmute and unhold: FreeSWITCH has one flag for each
    pair. A start still finds the member muted or held. Known gap: a change after the start is not heard of
    until another start on the call."""
    rx, room = receiver("conf-suppressed"), rooms("suppressed")
    (a, ua), (b, _) = room.join(), room.join()
    room.cmd("mute", ua)
    tap(conference, ua, rx)
    a.speak(0x25)
    room.cmd("unmute", ua)
    a.speak(0x31)  # the gap: still silent
    tap(conference, ua, rx, name="again")  # this start finds the unmute, for every tap on the call
    a.speak(0x32)
    room.cmd("hold", ua)
    a.speak(0x26)  # the gap: real audio
    tap(conference, ua, rx, name="held")
    a.speak(0x34)
    assert b.got[0x25] == 0 and b.got[0x26] == 0 and b.got[0x34] == 0
    assert b.got[0x31] > SPOKEN and b.got[0x32] > SPOKEN
    conns = finish(conference, ev, rx, ua)
    first, again, held = (by_tap(conns, ua, n) for n in ("default", "again", "held"))
    assert heard(first, 0x25) == 0 and heard(first, 0x31) == 0
    assert heard(first, 0x32) > SPOKEN and heard(first, 0x26) > SPOKEN
    assert [heard(c, 0x34) for c in (first, again, held)] == [0, 0, 0]
    assert mutes(first) == ["mute", "unmute", "mute"] and mutes(again) == ["mute"] and mutes(held) == ["mute"]
    assert first["events"][0]["ts_ms"] == 0


def test_known_gap_suppressed_del_member(rooms, conference, ev):
    """Known gap: without del-member a member who leaves while muted stays silent in the tap."""
    rx, room = receiver("conf-nodel"), rooms("nodel")
    (a, ua), _ = room.join(), room.join()
    tap(conference, ua, rx)
    room.cmd("mute", ua)
    assert conference.api(f"uuid_transfer {ua} park inline").startswith("+OK")
    time.sleep(1)
    a.speak(0x27)
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x27) == 0 and mutes(conn) == ["mute"]


def test_silent_entry_joined_muted(rooms, conference, ev):
    """With conference_silent_entry there is no add-member event. The start asks the conference."""
    rx, room = receiver("conf-silent"), rooms()
    room.join()
    a, ua = room.join("+flags{mute}", variables=",conference_silent_entry=true")
    tap(conference, ua, rx)
    a.speak(0x28)
    room.cmd("unmute", ua)
    a.speak(0x33)
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x28) == 0 and heard(conn, 0x33) > SPOKEN and mutes(conn) == ["mute", "unmute"]
    assert conn["events"][0]["ts_ms"] == 0


@pytest.mark.parametrize("verb", ["mute", "hold"])
@pytest.mark.parametrize("how", ["reload", "unload -f and load"])
def test_muted_before_module_load(rooms, conference, ev, how, verb):
    """A member muted or held before the load sent its event to nobody. The start asks the conference."""
    rx, room = receiver(f"conf-load-{len(how)}-{verb}"), rooms()
    (a, ua), _ = room.join(), room.join()
    room.cmd(verb, ua)
    if how == "reload":
        assert conference.api("reload mod_audio_tap").startswith("+OK")
    else:
        assert conference.api("unload -f mod_audio_tap").startswith("+OK")
        assert conference.api("load mod_audio_tap").startswith("+OK")
    assert t.configure(conference) == "+OK"
    tap(conference, ua, rx)
    a.speak(0x29)
    room.cmd("un" + verb, ua)
    a.speak(0x2A)
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x29) == 0 and heard(conn, 0x2A) > SPOKEN and mutes(conn) == ["mute", "unmute"]


def test_known_gap_relate_nospeak(rooms, conference, ev):
    """Known gap: `conference relate` stops one member hearing another without muting. The tap hears it."""
    rx, room = receiver("conf-relate"), rooms()
    (a, ua), (b, ub) = room.join(), room.join()
    tap(conference, ua, rx)
    reply = conference.api(f"conference {room.name} relate {room.member(ua)} {room.member(ub)} nospeak")
    assert "-ERR" not in reply, reply
    time.sleep(0.3)
    a.speak(0x2B)
    assert b.got[0x2B] == 0, b.got
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x2B) > SPOKEN and mutes(conn) == []


def test_known_gap_uuid_record_of_a_muted_member(rooms, conference):
    """Known gap: only this module's taps are silenced. A recording of a muted member holds real audio."""
    room = rooms()
    (a, ua), (b, _) = room.join(), room.join()
    room.cmd("mute", ua)
    path = str(t.OUT / f"rec-{room.name}.wav")
    conference.api(f"uuid_setvar {ua} RECORD_READ_ONLY true")
    assert conference.api(f"uuid_record {ua} start {path}").startswith("+OK")
    time.sleep(0.3)
    a.speak(0x2C)
    conference.api(f"uuid_record {ua} stop {path}")
    time.sleep(0.5)
    assert b.got[0x2C] == 0
    assert count(path, 0x2C) > SPOKEN


def test_known_gap_a_media_bug_clears_the_hard_mute(rooms, conference, ev, password):
    """Known gap, FreeSWITCH behaviour: adding any media bug clears the RTP hard mute flag, a later hard mute
    is refused, and removing the bug does not restore it. The conference still leaves the member out of the
    mix. Read with mod_muteprobe (test/integration/mod_muteprobe.c)."""
    rx, room = receiver("conf-flag"), rooms()
    (a, ua), (b, _) = room.join(), room.join()
    assert conference.api("module_exists mod_muteprobe") == "true" or \
        conference.api("load mod_muteprobe").startswith("+OK")
    flag = lambda: conference.api(f"rtpmute {ua}")
    room.cmd("mute", ua)
    assert flag() == "1"
    tap(conference, ua, rx)
    assert flag() == "0"
    before = len(ev.log_text())
    room.cmd("unmute", ua)
    room.cmd("mute", ua)
    wait_for(lambda: "has a media bug, hard mute not allowed" in ev.log_text()[before:], what="the refusal")
    assert flag() == "0"
    assert conference.api(f"audio_tap {ua} stop") == "+OK"
    no_taps(conference)
    assert flag() == "0"
    a.speak(0x2D)
    assert b.got[0x2D] == 0
    finish(conference, ev, rx, ua)


def test_uuid_audio_mute_is_silent_without_an_event(rooms, conference, ev):
    """`uuid_audio ... mute` replaces the audio before the tap reads it. No mute event: only mod_conference's
    mute and hold are announced."""
    rx, room = receiver("conf-uuid-audio"), rooms()
    (a, ua), (b, _) = room.join(), room.join()
    tap(conference, ua, rx)
    assert conference.api(f"uuid_audio {ua} start read mute -1").startswith("+OK")
    time.sleep(0.3)
    a.speak(0x2E)
    assert conference.api(f"uuid_audio {ua} stop").startswith("+OK")
    a.speak(0x2F)
    assert b.got[0x2E] == 0
    conn, = finish(conference, ev, rx, ua)
    assert heard(conn, 0x2E) == 0 and heard(conn, 0x2F) > SPOKEN and mutes(conn) == []


def test_known_gap_loopback_far_leg(rooms, conference, ev):
    """Known gap: mute is per call UUID. With a loopback leg as the member, a tap on the other leg of the pair
    carries the same speech, unsilenced, on its agent side. A tap on the member leg is silent."""
    rx, room = receiver("conf-loopback"), rooms()
    near = str(uuidlib.uuid4())
    reply = conference.api(f"originate {{origination_uuid={near}}}loopback/app=conference:{room.name}@default "
                           f"&playback({t.CALLER_TONE})")
    assert reply.startswith("+OK"), reply
    member = t.other_leg(conference, near)
    wait_for(lambda: room.member(member), what="the loopback leg as a member")
    b, ub = room.join()
    time.sleep(0.5)
    room.cmd("mute", member)
    tap(conference, near, rx, name="far")
    tap(conference, member, rx, name="member")
    time.sleep(2)
    conns = finish(conference, ev, rx, near, ub)
    far, mine = by_tap(conns, near, "far"), by_tap(conns, member, "member")
    loud = lambda c, ch: sum(1 for x in channels(c["wav"])[1][ch] if abs(x) > 1000)
    print("loopback: far leg loud samples caller/agent", loud(far, 0), loud(far, 1),
          "member leg", loud(mine, 0), loud(mine, 1), "events", mutes(far), mutes(mine))
    assert loud(mine, 0) == 0 and mutes(mine)[0] == "mute"
    assert loud(far, 1) > 8000 and mutes(far) == []


def test_known_gap_tap_on_a_loopback_member_unmutes_the_far_leg(rooms, conference, ev):
    """Known gap, FreeSWITCH behaviour: when a loopback leg running an app is the member, mod_loopback passes
    its HARD_MUTE to the leg bridged to the other half of the pair. Tapping the member leg (any media bug)
    clears that far leg's hard mute. The member leg's tap is silent; the far leg is not muted at all for the
    module, so its own tap carries the speech."""
    rx, room = receiver("conf-farleg"), rooms()
    room.join()
    far, far_uuid = Leg(), str(uuidlib.uuid4())
    room.legs.append(far)
    reply = conference.api(f"originate {{origination_uuid={far_uuid},absolute_codec_string=PCMU}}"
                           f"sofia/caller/m@127.0.0.1:{far.sip.getsockname()[1]} "
                           f"&bridge(loopback/app=conference:{room.name}@default)")
    assert reply.startswith("+OK"), reply

    def loopback_member():
        rows = conference.api(f"conference {room.name} list").splitlines()
        return next((r.split(";")[2] for r in rows if "loopback/" in r), None)

    member = wait_for(loopback_member, what="the loopback leg as a member")
    assert conference.api("module_exists mod_muteprobe") == "true" or \
        conference.api("load mod_muteprobe").startswith("+OK")
    time.sleep(1)
    room.cmd("mute", member)
    muted_flag = conference.api(f"rtpmute {far_uuid}")
    tap(conference, member, rx, name="member")
    tapped_flag = conference.api(f"rtpmute {far_uuid}")
    tap(conference, far_uuid, rx, name="far")
    far.speak(0x30)
    print("loopback far leg hard mute flag: after mute", muted_flag, "after tapping the member", tapped_flag)
    assert (muted_flag, tapped_flag) == ("1", "0")
    conns = finish(conference, ev, rx, far_uuid)
    mine, theirs = by_tap(conns, member, "member"), by_tap(conns, far_uuid, "far")
    assert heard(mine, 0x30) == 0 and mutes(mine)[0] == "mute"
    assert heard(theirs, 0x30) > SPOKEN and mutes(theirs) == []


def test_media_timeout_on_a_muted_tapped_member(rooms, conference, ev):
    """media_timeout on a muted member behaves with a tap as without: RTP keeps the call up."""
    rx, room = receiver("conf-timeout"), rooms()
    _, tapped = room.join(variables=",media_timeout=3000")
    _, plain = room.join(variables=",media_timeout=3000")
    a, b = room.legs[-2:]
    room.cmd("mute", tapped)
    room.cmd("mute", plain)
    tap(conference, tapped, rx)
    time.sleep(6)
    up = exists(conference, tapped), exists(conference, plain)
    a.silent = b.silent = True
    time.sleep(8)
    gone = not exists(conference, tapped), not exists(conference, plain)
    print("media_timeout: up while RTP flows (tapped, plain)", up, "gone after RTP stops", gone)
    assert up == (True, True)
    assert gone == (True, True)
    finish(conference, ev, rx, tapped, plain)
