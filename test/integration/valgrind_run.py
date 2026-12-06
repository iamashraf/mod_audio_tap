# SPDX-License-Identifier: MPL-2.0
"""Drives FreeSWITCH running under valgrind through the module's paths once, then shuts it down so valgrind
writes its report. No timing checks: valgrind slows everything down many times."""
import sys
import threading
import time
import uuid as uuidlib

import esl
import test_module as tm


FAIL_SERVICE = tm.OUT / "fail-service"  # lws_fail.c


def sip_hold(fs):
    """A tapped SIP call held and unheld: those events come from another FreeSWITCH thread."""
    tm.load_sofia(fs, 600)
    rx = tm.receiver("vg-sip", *tm.tls_receiver_args())
    a, b = tm.sip_call(fs)
    assert tm.start(fs, b, tm.wss(rx.port)) == "+OK"
    time.sleep(8)
    assert fs.api(f"uuid_hold {a}").startswith("+OK")
    time.sleep(5)
    assert fs.api(f"uuid_hold off {a}").startswith("+OK")
    time.sleep(8)
    tm.hangup(fs, a)
    time.sleep(5)
    events = [e["event"] for c in rx.stop()["connections"] for e in c["events"]]
    assert [e for e in events if e in ("hold", "unhold")] == ["hold", "unhold"], events


def conference_mute(fs):
    """A muted conference member tapped, then unmuted, held, unheld and muted: the conference event thread
    and the media thread share the mute state."""
    assert fs.api("load mod_conference").startswith("+OK")
    rx = tm.receiver("vg-conf", *tm.tls_receiver_args())
    uuid = str(uuidlib.uuid4())
    assert fs.api(f"originate {{origination_uuid={uuid}}}loopback/app=conference:vg@default "
                  f"&playback({tm.AGENT_TONE})").startswith("+OK")
    member = tm.other_leg(fs, uuid)
    tm.wait_for(lambda: member in fs.api("conference vg list"), 120, what="a conference member")
    assert "-ERR" not in fs.api("conference vg mute all")
    time.sleep(3)
    assert tm.start(fs, member, tm.wss(rx.port)) == "+OK"
    time.sleep(5)
    for verb in ("unmute", "hold", "unhold", "mute"):
        assert "-ERR" not in fs.api(f"conference vg {verb} all")
        time.sleep(5)
    tm.hangup(fs, uuid)
    time.sleep(5)
    events = [e["event"] for c in rx.stop()["connections"] for e in c["events"]]
    assert events[:5] == ["mute", "unmute", "mute", "unmute", "mute"], events


def dead_thread(fs, rx):
    """The service thread fails under a live tap, so the unload thread has to free it."""
    uuid = tm.call(fs)
    assert tm.start(fs, uuid, tm.wss(rx.port), {"name": "orphan"}) == "+OK"
    tm.wait_for(lambda: tm.status(fs, uuid, "orphan")["state"] == "connected", 60, what="a connected tap")
    FAIL_SERVICE.touch()
    time.sleep(5)
    reply = tm.start(fs, uuid, tm.wss(rx.port), {"name": "refused"})
    assert "network thread failed" in reply, reply
    assert tm.status(fs, uuid, "orphan")["name"] == "orphan"
    FAIL_SERVICE.unlink()
    assert fs.api("unload -f mod_audio_tap").startswith("+OK")
    assert fs.api("load mod_audio_tap").startswith("+OK")
    assert tm.start(fs, uuid, tm.wss(rx.port), {"name": "reloaded"}) == "+OK"
    time.sleep(5)
    tm.hangup(fs, uuid)
    time.sleep(5)


def network_faults(fs, ev):
    """Error and race paths against bad receivers. ev.wait timeouts are long: valgrind is slow."""
    slow = 120
    # a long ping timeout, so a slow run does not drop the connection while a server's messages are read
    assert tm.configure(fs, ping_interval_s=5, ping_timeout_s=60) == "+OK"
    hostile, flood = tm.odd("hostile"), tm.odd("flood")
    for server, count in ((hostile, 2), (flood, 100)):
        uuid = tm.call(fs)
        assert tm.start(fs, uuid, tm.wss(server.port)) == "+OK"
        tm.wait_for(lambda: tm.status(fs, uuid)["server_messages"] >= count, slow, what="server messages")
        time.sleep(3)
        tm.hangup(fs, uuid)
        ev.wait("stopped", uuid, timeout=slow)
        server.stop()
    assert tm.configure(fs) == "+OK"
    for name, args, events in (("vg-drop", ("--drop-after", "50"), ("disconnect", "reconnect")),
                               ("vg-nopong", ("--no-pong-after", "10"), ("disconnect", "reconnect")),
                               ("vg-mtls", ("--client-ca", str(tm.PKI / "ca.crt")), ("connect_failed",))):
        before = tm.stats(fs)["ping_timeouts"]
        rx = tm.receiver(name, *args)
        uuid = tm.call(fs)
        assert tm.start(fs, uuid, tm.wss(rx.port)) == "+OK"
        for event in events:
            ev.wait(event, uuid, timeout=slow)
        if name == "vg-nopong":
            assert tm.stats(fs)["ping_timeouts"] > before
        tm.hangup(fs, uuid)
        ev.wait("stopped", uuid, timeout=slow)
        rx.stop()
    # Stop and hangup at the same moment. Stop stays on the connection that started the tap: from another one,
    # helgrind reports FreeSWITCH's own locks as taken on one thread and released on another.
    rx = tm.receiver("vg-race")
    other = esl.Connection((tm.IT / "esl.pw").read_text().strip())
    for _ in range(5):
        uuid = tm.call(fs)
        assert tm.start(fs, uuid, tm.wss(rx.port)) == "+OK"
        ev.wait("connect", uuid, timeout=slow)
        t = threading.Thread(target=tm.hangup, args=(other, uuid))
        t.start()
        fs.api(f"audio_tap {uuid} stop")
        t.join()
        ev.wait("stopped", uuid, timeout=slow)
    other.close()
    tm.no_taps(fs, slow)
    rx.stop()


def run(fs):
    tm.write_tone(tm.AGENT_TONE, 1000, 120)
    rx = tm.cred_receiver("vg", *tm.tls_receiver_args())  # its taps send the config cred as HTTP Basic
    assert tm.configure(fs, cred=tm.CRED, default_url=tm.wss(rx.port)) == "+OK"
    stopper = tm.receiver("vg-stop", "--stop-after", "100")
    uuid = tm.call(fs)
    steps = [
        tm.start(fs, uuid, tm.wss(rx.port), {"metadata": {"vg": True}}),
        tm.start(fs, uuid, tm.wss(stopper.port), {"name": "second", "mix": "mixed", "rate": 8000}),
    ]
    time.sleep(8)
    steps += [fs.api(f"audio_tap {uuid} pause")]
    time.sleep(2)
    steps += [fs.api(f"audio_tap {uuid} resume"), fs.api(f"audio_tap {uuid} status"), fs.api("audio_tap stats")]
    time.sleep(8)
    steps += [fs.api("audio_tap reload")]
    time.sleep(3)
    tm.hangup(fs, uuid)
    time.sleep(5)
    # a tap left running across unload -f, then load again
    uuid = tm.call(fs)
    steps.append(tm.start(fs, uuid, tm.wss(1)))
    time.sleep(3)
    steps += [fs.api("unload -f mod_audio_tap"), fs.api("load mod_audio_tap")]
    time.sleep(3)
    steps.append(tm.start(fs, uuid, tm.wss(rx.port), {"name": "after-load"}))
    time.sleep(5)
    tm.hangup(fs, uuid)
    time.sleep(5)
    # a tap stopped while its DNS lookup runs: the answer comes after the tap is freed
    dns = tm.FakeDns(["late.test"], delay=5)
    uuid = tm.call(fs)
    steps.append(tm.start(fs, uuid, "wss://late.test/tap"))
    tm.wait_for(lambda: dns.lookups("late.test"), 60, what="a DNS query")
    steps.append(fs.api(f"audio_tap {uuid} stop"))
    tm.wait_for(lambda: dns.answered, 60, what="the late answer")
    time.sleep(3)
    dns.close()
    tm.hangup(fs, uuid)
    time.sleep(3)
    sip_hold(fs)
    conference_mute(fs)
    dead_thread(fs, rx)
    network_faults(fs, esl.Listener((tm.IT / "esl.pw").read_text().strip()))
    print("steps:", steps)
    for r in (rx, stopper):
        print("receiver:", {k: v for k, v in r.stop().items() if k != "connections"})


def main():
    password = (tm.IT / "esl.pw").read_text().strip()
    fs = esl.Connection(password, timeout=600)
    tm.wait_for(lambda: fs.api("module_exists mod_audio_tap") == "true", 600, what="mod_audio_tap")
    try:
        run(fs)
    finally:
        FAIL_SERVICE.unlink(missing_ok=True)
        fs.api("fsctl shutdown")
    return 0


if __name__ == "__main__":
    sys.exit(main())
