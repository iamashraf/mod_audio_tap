# SPDX-License-Identifier: MPL-2.0
"""Drives FreeSWITCH running under valgrind through the module's paths once, then shuts it down so valgrind
writes its report. No timing checks: valgrind slows everything down many times."""
import sys
import time

import esl
import test_module as tm


def main():
    password = (tm.IT / "esl.pw").read_text().strip()
    fs = esl.Connection(password, timeout=600)
    tm.wait_for(lambda: fs.api("module_exists mod_audio_tap") == "true", 600, what="mod_audio_tap")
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
    print("steps:", steps)
    for r in (rx, stopper):
        print("receiver:", {k: v for k, v in r.stop().items() if k != "connections"})
    fs.api("fsctl shutdown")
    return 0


if __name__ == "__main__":
    sys.exit(main())
