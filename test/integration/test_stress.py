# SPDX-License-Identifier: MPL-2.0
"""Stress: the thread pairs behind the helgrind reports, driven at the same moment many times from separate event
socket connections. Each round must end in bounded time; after each test FreeSWITCH answers, no tap is left and a
new tapped call carries both tones. `make stress`.

Overlap evidence: each round records when both requests were in flight on the client side, and what the module
reported (the stop reason, or start's reply), so a run shows both orders were reached."""
import collections
import json
import threading
import time
import uuid as uuidlib

import pytest

import esl
import test_module as t
from test_module import call, channels, clean, ev, fs, hangup, no_taps, password, peak, receiver, reset, sofia  # noqa: F401
from test_module import start, wait_for, wss

ROUND_S = 30  # one round must finish in this time, under any interleaving
SEEN = collections.defaultdict(collections.Counter)  # test -> outcome counts, printed at the end


# A loopback API call takes about 1 ms; a hangup reaches the session thread some ms after uuid_kill returns.
SKEWS = (0, 0, -0.0003, 0.0003, -0.001, 0.001, -0.003, 0.003, -0.01, 0.01, -0.03, 0.03)


def both(a, b, skew=0, timeout=ROUND_S):
    """Runs a and b on two threads, released together, then b held back skew seconds (a, if skew < 0), so a run
    reaches both orders. Returns (a's result, b's result, overlapped)."""
    out, spans, go = [None, None], [None, None], threading.Barrier(2)

    def run(i, f):
        go.wait()
        time.sleep(max(0, skew if i else -skew))
        began = time.monotonic()
        try:
            out[i] = f()
        finally:
            spans[i] = (began, time.monotonic())

    threads = [threading.Thread(target=run, args=(i, f), daemon=True) for i, f in enumerate((a, b))]
    for th in threads:
        th.start()
    for th in threads:
        th.join(timeout)
    assert not any(th.is_alive() for th in threads), "a round did not finish: deadlock or hang"
    (a0, a1), (b0, b1) = spans
    return out[0], out[1], a0 < b1 and b0 < a1


@pytest.fixture
def other(password):
    conn = esl.Connection(password, timeout=ROUND_S)
    yield conn
    conn.close()


@pytest.fixture(autouse=True)
def healthy(request, fs, ev):
    """After each test: FreeSWITCH answers, every tap is freed, and a new tapped call carries audio."""
    yield
    fs.api("hupall normal_clearing")
    if fs.api("module_exists mod_audio_tap") != "true":
        assert fs.api("load mod_audio_tap").startswith("+OK")
    assert "UP" in fs.api("status", timeout=10)
    no_taps(fs, 60)
    rx = receiver(f"after-{request.node.name}")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(2)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    rate, (left, right) = channels(conn["wav"])
    assert abs(peak(left, rate) - 440) <= 10 and abs(peak(right, rate) - 1000) <= 10
    print(f"\nstress {request.node.name}: {dict(SEEN[request.node.name])}")


def note(request, overlapped, outcome):
    SEEN[request.node.name]["overlapped" if overlapped else "serial"] += 1
    SEEN[request.node.name][outcome] += 1


def reason(ev, uuid, tap="default"):
    return json.loads(ev.wait("stopped", uuid, tap=tap, timeout=ROUND_S)[0]["_body"])["reason"]


def test_stop_against_hangup(request, fs, ev, other):
    """audio_tap stop on a second connection, uuid_kill on the first: remove_bug's locate and bug remove against
    the session thread's hangup and bug close (module_lock and remove_bug orders, codec unlock, flags word)."""
    rx = receiver("stress-stop-hangup")
    for i in range(60):
        uuid = call(fs)
        assert start(fs, uuid, wss(rx.port)) == "+OK"
        ev.wait("connect", uuid)
        _, _, overlapped = both(lambda: other.api(f"audio_tap {uuid} stop"), lambda: hangup(fs, uuid),
                                SKEWS[i % len(SKEWS)])
        note(request, overlapped, f"reason={reason(ev, uuid)}")
    clean(rx.stop())


def test_start_against_hangup(request, fs, ev, other):
    """audio_tap start on a second connection while the first hangs the call up: bug add against hangup."""
    rx = receiver("stress-start-hangup")
    for i in range(60):
        uuid = call(fs)
        reply, _, overlapped = both(lambda: start(other, uuid, wss(rx.port)), lambda: hangup(fs, uuid),
                                    SKEWS[i % len(SKEWS)])
        note(request, overlapped, "started" if reply == "+OK" else "refused")
    no_taps(fs, 60)
    clean(rx.stop())


def test_start_and_stop_from_two_connections(request, fs, ev, other):
    """One connection starts a tap while the other stops the one before it, and pauses and reads status, on one
    live call: bug add and bug remove from two API threads, against the media thread."""
    rx = receiver("stress-start-stop")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port), {"name": "t0"}) == "+OK"
    for i in range(1, 40):
        new, old = f"t{i}", f"t{i - 1}"
        reply, stopped, overlapped = both(
            lambda: start(fs, uuid, wss(rx.port), {"name": new}),
            lambda: (other.api(f"audio_tap {uuid} pause {old}"), other.api(f"audio_tap {uuid} status {old}"),
                     other.api(f"audio_tap {uuid} stop {old}"))[-1], SKEWS[i % len(SKEWS)])
        assert reply == "+OK" and stopped == "+OK", (reply, stopped)
        note(request, overlapped, "ok")
    hangup(fs, uuid)
    no_taps(fs, 60)
    clean(rx.stop())


def test_unload_against_start(request, fs, ev, other):
    """unload -f on one connection while the other starts taps: module shutdown against bug add."""
    rx = receiver("stress-unload")
    for i in range(10):
        uuids = [call(fs) for _ in range(3)]

        def starts():
            return [start(other, u, wss(rx.port)) for u in uuids]

        replies, unloaded, overlapped = both(starts, lambda: fs.api("unload -f mod_audio_tap"), 0.003 * i)
        assert unloaded.startswith("+OK"), unloaded
        note(request, overlapped, f"started={sum(r == '+OK' for r in replies)}")
        assert fs.api("load mod_audio_tap").startswith("+OK")
        for u in uuids:
            hangup(fs, u)
    no_taps(fs, 60)
    clean(rx.stop())


def test_transfer_against_start_stop(request, fs, ev, other):
    """uuid_transfer on one connection while the other starts and stops taps on a bridged loopback call."""
    rx = receiver("stress-transfer")
    uuid = str(uuidlib.uuid4())
    assert fs.api(f"originate {{origination_uuid={uuid},loopback_bowout=false}}loopback/tone440/it "
                  f"&bridge({{loopback_bowout=false}}loopback/tone1000/it)").startswith("+OK")
    for i in range(15):
        def tap():
            return start(other, uuid, wss(rx.port), {"name": f"x{i}"}), other.api(f"audio_tap {uuid} stop x{i}")

        replies, moved, overlapped = both(tap, lambda: fs.api(f"uuid_transfer {uuid} tone440 XML it"),
                                          SKEWS[i % len(SKEWS)])
        assert moved.startswith("+OK"), moved
        note(request, overlapped, "+".join(replies))
    hangup(fs, uuid)
    no_taps(fs, 60)
    clean(rx.stop())


def send_event(conn, name, headers):
    with conn.lock:
        conn.sock.sendall((f"sendevent {name}\n" + "".join(f"{k}: {v}\n" for k, v in headers.items())
                           + "\n").encode())
        while conn.read()[0].get("Content-Type") != "command/reply":
            pass


def test_event_flood_against_start_stop(request, fs, ev, other, password):
    """A third connection floods DTMF, hold and unhold events for the tapped call while two connections start and
    stop taps on it: event creation and the module's event handler against bug add and remove."""
    rx = receiver("stress-events")
    uuid = call(fs)
    flood, done = esl.Connection(password), threading.Event()

    def fire():
        n = 0
        while not done.is_set():
            for name, extra in (("DTMF", {"DTMF-Digit": "5"}), ("CHANNEL_HOLD", {}), ("CHANNEL_UNHOLD", {})):
                send_event(flood, name, dict({"Unique-ID": uuid}, **extra))
                n += 1
        return n

    firing = threading.Thread(target=fire, daemon=True)
    firing.start()
    for i in range(30):
        reply, stopped, overlapped = both(lambda: start(fs, uuid, wss(rx.port), {"name": f"e{i}"}),
                                          lambda: other.api(f"audio_tap {uuid} stop e{i - 1}"), SKEWS[i % len(SKEWS)])
        assert reply == "+OK", reply
        note(request, overlapped, "stopped" if stopped == "+OK" else "nothing")
    done.set()
    firing.join(ROUND_S)
    assert not firing.is_alive()
    flood.close()
    hangup(fs, uuid)
    no_taps(fs, 60)
    clean(rx.stop())


def test_originate_against_start_stop(request, fs, ev, other):
    """New loopback calls on one connection while the other starts and stops taps: originate's read locks, the
    loopback frame queue and flag word, against bug add and remove."""
    rx = receiver("stress-originate")
    uuid = call(fs)
    made = []
    for i in range(20):
        def tap():
            return start(other, uuid, wss(rx.port), {"name": f"o{i}"}), other.api(f"audio_tap {uuid} stop o{i}")

        replies, new, overlapped = both(tap, lambda: call(fs), SKEWS[i % len(SKEWS)])
        made.append(new)
        note(request, overlapped, "+".join(replies))
    for u in made + [uuid]:
        hangup(fs, u)
    no_taps(fs, 60)
    clean(rx.stop())


def test_hold_against_start(request, sofia, ev, other):
    """SIP hold and unhold on one connection while the other starts and stops taps on the held leg: mod_sofia's
    mutex and the session lock against bug add's hard mute (sip session and codec lock orders)."""
    rx = receiver("stress-hold")
    a, b = t.sip_call(sofia)
    for i in range(20):
        verb = "uuid_hold" if i % 2 == 0 else "uuid_hold off"

        def tap():
            return start(other, b, wss(rx.port), {"name": f"h{i}"}), other.api(f"audio_tap {b} stop h{i}")

        replies, held, overlapped = both(tap, lambda: sofia.api(f"{verb} {a}"), SKEWS[i % len(SKEWS)])
        assert held.startswith("+OK"), held
        note(request, overlapped, "+".join(replies))
    hangup(sofia, a)
    no_taps(sofia, 60)
    clean(rx.stop())


STALL_S = 10  # the API must answer within this while the window is open


def test_slow_codec_write_hold_start_hangup(request, sofia, ev, other, password):
    """codec_write_slow.so holds each API thread's codec write lock 200 ms before mod_sofia takes sofia_mutex
    (mod_sofia.c 1604-1605). SIP hold and unhold (real re-INVITEs), tap starts and stops on both legs, and a
    hangup run together on each call, while a watchdog on its own connection times status and uuid_dump. A
    lock cycle through that window would stall the API: helgrind's sofia-codec-write-then-sofia-mutex report."""
    rx = receiver("stress-slow-codec")
    flag, hits = t.OUT / "slow-codec-write", t.OUT / "slow-codec-write.hits"
    hits.unlink(missing_ok=True)
    watch, done, worst, failed = esl.Connection(password, timeout=STALL_S), threading.Event(), [0.0], []
    target = [None]

    def watchdog():
        try:
            while not done.is_set():
                began = time.monotonic()
                assert "UP" in watch.api("status", timeout=STALL_S)
                if target[0]:
                    watch.api(f"uuid_dump {target[0]}", timeout=STALL_S)
                worst[0] = max(worst[0], time.monotonic() - began)
                time.sleep(0.05)
        except Exception as e:  # a socket timeout here is the stall this test looks for
            failed.append(repr(e))

    dog = threading.Thread(target=watchdog, daemon=True)
    flag.touch()
    dog.start()
    try:
        for i in range(10):
            a, b = t.sip_call(sofia)
            target[0] = a

            def hold():
                for j in range(6):
                    sofia.api(f"uuid_hold {'off ' if j % 2 else ''}{a}")

            def taps():
                for k, leg in enumerate((a, b, a, b)):
                    start(other, leg, wss(rx.port), {"name": f"s{i}{k}"})
                    other.api(f"audio_tap {leg} stop s{i}{k}")

            def kill():
                time.sleep(0.4 + 0.2 * (i % 5))
                killer = esl.Connection(password, timeout=ROUND_S)
                hangup(killer, a)
                killer.close()

            threads = [threading.Thread(target=f, daemon=True) for f in (hold, taps, kill)]
            for th in threads:
                th.start()
            for th in threads:
                th.join(ROUND_S)
            assert not any(th.is_alive() for th in threads), "a round did not finish: deadlock or hang"
            assert not failed, f"the API stalled: {failed}"
            hangup(sofia, b)
            note(request, True, "round")
    finally:
        flag.unlink(missing_ok=True)
        done.set()
        dog.join(STALL_S * 2)
        watch.close()
    assert not dog.is_alive() and not failed, f"the API stalled: {failed}"
    n = len(hits.read_text().splitlines()) if hits.exists() else 0
    assert n > 0, "codec_write_slow.so never slept: not preloaded, or mod_sofia took no codec write lock"
    assert worst[0] < STALL_S, worst[0]
    SEEN[request.node.name][f"slowed={n} worst_api_s={worst[0]:.2f}"] += 1
    no_taps(sofia, 60)
    clean(rx.stop())
