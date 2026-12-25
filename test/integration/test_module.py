# SPDX-License-Identifier: MPL-2.0
"""Integration test: mod_audio_tap in FreeSWITCH against test/receiver.py.

Runs inside a container that shares the network namespace of a FreeSWITCH container (see mk/module.mk,
`make integration`). Calls are loopback pairs: the tapped leg reads a 440 Hz tone (caller, left) and
plays a 1000 Hz tone (agent, right). Every receiver run must end with zero protocol violations.
"""
import base64
import collections
import contextlib
import importlib.util
import json
import math
import os
import re
import signal
import socket
import subprocess
import sys
import threading
import time
import urllib.request
import uuid as uuidlib
import wave
from pathlib import Path

import pytest

import esl

HERE = Path(__file__).resolve().parent
RECEIVER = HERE.parent / "receiver.py"
ODD = HERE / "odd_server.py"
IT = Path("/it")
PKI = IT / "pki"
CONF = IT / "conf" / "autoload_configs" / "audio_tap.conf.xml"
OUT = IT / "out"
CALL_SECONDS = float(os.environ.get("IT_CALL_SECONDS", "30"))
# Most tests expect a 401 or a bad certificate to be retried, so they turn the give-up off. The tests of that
# default (test_permanent_error) remove the key.
BASE = {"ssl-cacert-file": str(PKI / "ca.crt"), "ping-interval-s": "1", "ping-timeout-s": "3",
        "reconnect-min-ms": "100", "reconnect-max-ms": "1000", "give-up-on-permanent-error": "false"}
TOKEN = "it-token-7f3a9c0e5b"
CRED = "it-user:pa ss:7f3a9c"  # also set in mk/module.mk as IT_CRED, for test_cred_from_environment
CRED_FORMS = (CRED, CRED.split(":", 1)[1], base64.b64encode(CRED.encode()).decode())



def wait_for(pred, timeout=15, step=0.1, what="condition"):
    deadline = time.monotonic() + timeout
    while True:
        value = pred()
        if value:
            return value
        if time.monotonic() > deadline:
            raise AssertionError(f"timed out waiting for {what}")
        time.sleep(step)


class Proc:
    """A server subprocess that prints 'LISTENING ... <port>' on stderr and JSON on stdout at SIGTERM."""

    def __init__(self, argv):
        self.p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.lines = []
        self.cond = threading.Condition()
        self.port = None
        threading.Thread(target=self._read, daemon=True).start()
        line = self.wait_line(r"^LISTENING")
        self.port = int(line.split()[-1])

    def _read(self):
        for line in self.p.stderr:
            with self.cond:
                self.lines.append(line)
                self.cond.notify_all()

    def wait_line(self, pattern, timeout=20):
        deadline = time.monotonic() + timeout
        with self.cond:
            while True:
                for line in self.lines:
                    if re.search(pattern, line):
                        return line
                left = deadline - time.monotonic()
                if left <= 0 or self.p.poll() is not None:
                    raise AssertionError(f"no line {pattern!r}; stderr: {''.join(self.lines)[-2000:]}")
                self.cond.wait(min(left, 0.5))

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        out, _ = self.p.communicate(timeout=30)
        return json.loads(out.strip().splitlines()[-1])

    def kill(self):
        self.p.kill()
        self.p.wait(timeout=10)


def receiver(name, *args, port=0):
    out = OUT / name
    out.mkdir(parents=True, exist_ok=True)
    return Proc([sys.executable, "-B", str(RECEIVER), "--port", str(port), "--out", str(out),
                 "--cert", str(PKI / "server.crt"), "--key", str(PKI / "server.key"), *args])


def odd(mode, *args):
    return Proc([sys.executable, "-B", str(ODD), "--mode", mode, "--cert", str(PKI / "server.crt"),
                 "--key", str(PKI / "server.key"), *args])


def wss(port, path="/tap"):
    return f"wss://localhost:{port}{path}"


def write_conf(**params):
    values = dict(BASE)
    for key, value in params.items():
        key = key.replace("_", "-")
        if value is None:
            values.pop(key, None)
        else:
            values[key] = str(value)
    lines = "\n".join(f'    <param name="{k}" value="{v}"/>' for k, v in values.items())
    CONF.write_text(f'<configuration name="audio_tap.conf" description="Audio Tap">\n  <settings>\n{lines}\n'
                    f"  </settings>\n</configuration>\n")


def configure(fs, **params):
    write_conf(**params)
    assert fs.api("reloadxml").startswith("+OK")
    return fs.api("audio_tap reload")


AGENT_TONE = OUT / "tone1000.wav"


def write_tone(path, freq, seconds, rate=8000):
    """A continuous tone file. tone_stream played on the originating leg has gaps of its own. Played with
    playback, which takes DTMF off the channel (and so fires DTMF events); endless_playback does not."""
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(b"".join(int(8000 * math.sin(2 * math.pi * freq * i / rate)).to_bytes(2, "little", signed=True)
                               for i in range(rate * seconds)))


def call(fs):
    uuid = str(uuidlib.uuid4())
    reply = fs.api(f"originate {{origination_uuid={uuid},origination_caller_id_number=1001,"
                   f"sip_call_id=it-{uuid[:8]}}}loopback/tone440/it &playback({AGENT_TONE})")
    assert reply.startswith("+OK"), reply
    return uuid


def other_leg(fs, uuid):
    return fs.api(f"uuid_getvar {uuid} other_loopback_leg_uuid")


def start(fs, uuid, url, opts=None):
    return fs.api(f"audio_tap {uuid} start {url}" + (f" {json.dumps(opts)}" if opts is not None else ""))


def status(fs, uuid, name=None):
    reply = fs.api(f"audio_tap {uuid} status" + (f" {name}" if name else ""))
    return json.loads(reply) if reply.startswith("{") else reply


def stats(fs):
    return json.loads(fs.api("audio_tap stats"))


def hangup(fs, uuid):
    fs.api(f"uuid_kill {uuid}")


def exists(fs, uuid):
    return fs.api(f"uuid_exists {uuid}") == "true"


def no_taps(fs, timeout=15):
    wait_for(lambda: stats(fs)["active_taps"] == 0, timeout, what="all taps freed")
    assert stats(fs)["connected_taps"] == 0


def clean(summary):
    """The receiver's verdict, with the violations shown on failure."""
    bad = [v for c in summary["connections"] for v in c["violations"]]
    assert summary["violations_total"] == 0, bad
    return summary["connections"]


def channels(path):
    with wave.open(str(path)) as w:
        rate, n, data = w.getframerate(), w.getnchannels(), w.readframes(w.getnframes())
    samples = memoryview(data).cast("h")
    return rate, [samples[i::n] for i in range(n)]


def power(samples, rate, freq):
    """Goertzel power at freq."""
    k = 2 * math.cos(2 * math.pi * freq / rate)
    s1 = s2 = 0.0
    for x in samples:
        s1, s2 = x + k * s1 - s2, s1
    return s1 * s1 + s2 * s2 - k * s1 * s2


def peak(samples, rate):
    window = samples[rate:2 * rate]  # one second, past any start-up
    return max(range(200, 2001, 10), key=lambda f: power(window, rate, f))



@pytest.fixture(scope="session")
def password():
    return (IT / "esl.pw").read_text().strip()


@pytest.fixture(scope="session")
def fs(password):
    write_tone(AGENT_TONE, 1000, 120)
    conn = esl.Connection(password, timeout=120)
    wait_for(lambda: conn.api("module_exists mod_audio_tap") == "true", 60, what="mod_audio_tap")
    yield conn
    conn.close()


@pytest.fixture(scope="session")
def ev(password, fs):
    return esl.Listener(password)


@pytest.fixture(autouse=True)
def reset(fs):
    assert configure(fs) == "+OK"
    yield
    fs.api("hupall normal_clearing")
    if fs.api("module_exists mod_audio_tap") != "true":
        fs.api("load mod_audio_tap")
    configure(fs)
    no_taps(fs)



def test_metrics_exporter(fs, ev):
    """contrib/audio_tap_exporter.py against the real event socket: /metrics follows one tap."""
    path = HERE.parent.parent / "contrib" / "audio_tap_exporter.py"
    spec = importlib.util.spec_from_file_location("audio_tap_exporter", path)
    exporter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(exporter)
    proc = Proc([sys.executable, "-B", str(path), "--port", "0", "--esl-password-file", str(IT / "esl.pw"), "--cache-seconds", "0"])
    try:
        def scrape():
            with urllib.request.urlopen(f"http://127.0.0.1:{proc.port}/metrics", timeout=20) as response:
                text = response.read().decode()
            return dict(line.split() for line in text.splitlines() if not line.startswith("#"))

        rx = receiver("metrics")
        uuid = call(fs)
        assert start(fs, uuid, wss(rx.port)) == "+OK"
        ev.wait("connect", uuid)
        assert status(fs, uuid)["muted"] is False
        live = scrape()
        assert live["audio_tap_up"] == "1"
        assert live["audio_tap_active_taps"] == "1" and live["audio_tap_connected_taps"] == "1"
        # Every field of the running module is known; "probe" is only in probe builds.
        assert set(stats(fs)) - {"probe"} == set(exporter.FIELDS)
        assert len(live) == len(exporter.FIELDS) + 1
        hangup(fs, uuid)
        no_taps(fs)
        assert scrape()["audio_tap_connected_taps"] == "0"
        clean(rx.stop())
    finally:
        proc.kill()


def test_version_and_usage(fs):
    assert re.fullmatch(r"\d+\.\d+\.\d+", fs.api("audio_tap version"))
    assert fs.api("audio_tap").startswith("-USAGE")
    assert fs.api("audio_tap 00000000-0000-0000-0000-000000000000 status").startswith("-ERR")
    assert fs.api("audio_tap 00000000-0000-0000-0000-000000000000 start wss://localhost:1/x").startswith("-ERR")


def test_tone_call(fs, ev):
    """30 s over wss with the test CA: one frame per media callback, nothing dropped, 440 Hz left, 1 kHz right.
    The wall clock only brackets the length: uuid_kill returns before capture ends, and FreeSWITCH's timer skips
    the ticks a late media thread missed (switch_time.c timer_next), so a slow host delivers less audio."""
    rx = receiver("tone")
    uuid = call(fs)
    calls = stats(fs)["media_calls"]
    began = time.monotonic()
    assert start(fs, uuid, wss(rx.port), {"metadata": {"case": "tone"}}) == "+OK"
    started = time.monotonic()
    ev.wait("connect", uuid)
    time.sleep(CALL_SECONDS)
    st = status(fs, uuid)
    assert st["state"] == "connected" and st["frames_dropped"] == 0 and st["last_ping_rtt_ms"] is not None
    assert st["url"] == wss(rx.port) and st["subprotocol"] == "audio-tap.v1" and st["rate"] == 16000
    ending = time.monotonic()
    hangup(fs, uuid)
    stopped = ev.wait("stopped", uuid)[0]
    ended = time.monotonic()
    calls = stats(fs)["media_calls"] - calls
    assert json.loads(stopped["_body"])["reason"] == "hangup"
    conn, = clean(rx.stop())
    start_msg = conn["start"]
    # caller and callee come from the channel's caller profile, whatever the endpoint put there
    assert start_msg["call_uuid"] == uuid and start_msg["metadata"] == {"case": "tone"}
    assert isinstance(start_msg["caller"], str) and isinstance(start_msg["callee"], str)
    assert start_msg["sip_call_id"] == f"it-{uuid[:8]}" and start_msg["format"]["rate"] == 16000
    assert conn["stop"]["reason"] == "hangup" and conn["stop"]["frames_dropped"] == 0 and conn["close_code"] == 1000
    assert conn["holes"] == 0 and conn["first_seq"] == 0
    received = conn["audio_bytes"] / (16000 * 2 * 2)
    assert abs(conn["audio_bytes"] // 1280 - calls) <= 1, (conn["audio_bytes"] // 1280, calls)
    assert ending - started - 0.25 <= received <= ended - began + 0.02, (received, ending - started, ended - began)
    rate, (left, right) = channels(conn["wav"])
    assert abs(peak(left, rate) - 440) <= 10 and abs(peak(right, rate) - 1000) <= 10
    no_taps(fs)


def test_wrong_ca(fs, ev):
    """A server certificate the configured CA did not sign: connect_failed with a TLS reason, slow retries."""
    assert configure(fs, ssl_cacert_file=PKI / "wrong-ca.crt") == "+OK"
    rx = receiver("wrong-ca")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    failed = ev.wait("connect_failed", uuid)[0]
    reason = json.loads(failed["_body"])["reason"]
    assert "cert" in reason or "tls" in reason, reason
    time.sleep(3)
    # refused handshakes wait reconnect-max-ms (here 1 s, jittered from 0.5 s): no fast retries
    assert len(ev.matching("connect_failed", uuid)) <= 8
    assert status(fs, uuid)["state"] in ("reconnecting", "connecting")
    hangup(fs, uuid)
    assert all(c["start"] is None for c in rx.stop()["connections"])


def test_wrong_host(fs, ev):
    """A certificate for another name, signed by the trusted CA: refused by the hostname check."""
    rx = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "wrong-host"),
               "--cert", str(PKI / "wrong-host.crt"), "--key", str(PKI / "wrong-host.key")])
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    assert "tls=hostname" in reason, reason
    hangup(fs, uuid)
    rx.stop()


@pytest.mark.parametrize("cert,suite,ok", [
    ("server", "ECDHE-ECDSA-AES128-GCM-SHA256", True),
    ("server", "ECDHE-ECDSA-CHACHA20-POLY1305", True),
    ("rsa-server", "ECDHE-RSA-AES256-GCM-SHA384", True),
    ("server", "ECDHE-ECDSA-AES128-SHA", False),     # ECDHE, but CBC
    ("server", "ECDHE-ECDSA-AES256-SHA384", False),  # ECDHE, but CBC
    ("rsa-server", "AES128-GCM-SHA256", False),       # AEAD, but RSA key exchange: no forward secrecy
])
def test_tls12_cipher_suites(fs, ev, cert, suite, ok):
    """Over TLS 1.2 the module offers only ECDHE with AES-GCM or ChaCha20-Poly1305. A receiver that allows
    only another suite cannot complete the handshake."""
    rx = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / f"suite-{suite}"),
               "--cert", str(PKI / f"{cert}.crt"), "--key", str(PKI / f"{cert}.key"), "--tls12-ciphers", suite])
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    if ok:
        ev.wait("connect", uuid)
    else:
        reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
        time.sleep(1)
        assert not ev.matching("connect", uuid), reason
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    assert [c["start"] is not None for c in rx.stop()["connections"]] == ([True] if ok else [])


def test_system_trust_store(fs, ev):
    """No ssl-cacert-file: the system store decides. The FreeSWITCH container's SSL_CERT_FILE holds only sys-ca
    (mk/module.mk). A receiver signed by sys-ca connects; one signed by the test CA, not in that store, is
    refused."""
    assert configure(fs, ssl_cacert_file=None) == "+OK"
    trusted = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "sys-trusted"),
                    "--cert", str(PKI / "sys-server.crt"), "--key", str(PKI / "sys-server.key")])
    untrusted = receiver("sys-untrusted")
    uuid = call(fs)
    assert start(fs, uuid, wss(trusted.port)) == "+OK"
    ev.wait("connect", uuid)
    assert start(fs, uuid, wss(untrusted.port), {"name": "untrusted"}) == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid, tap="untrusted")[0]["_body"])["reason"]
    assert "cert" in reason or "tls" in reason, reason
    assert not ev.matching("connect", uuid, tap="untrusted")
    hangup(fs, uuid)
    ev.wait("stopped", uuid, count=2)
    assert [c["start"] is not None for c in clean(trusted.stop())] == [True]
    assert all(c["start"] is None for c in untrusted.stop()["connections"])


def test_mtls(fs, ev):
    """mTLS: accepted with the client certificate, refused without it."""
    rx = receiver("mtls", "--client-ca", str(PKI / "ca.crt"))
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect_failed", uuid)
    hangup(fs, uuid)
    assert configure(fs, ssl_cert_path=PKI / "client.crt", ssl_key_path=PKI / "client.key") == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conns = clean(rx.stop())
    assert [c["client_cn"] for c in conns if c["start"]] == ["client"]


def test_key_permissions(fs):
    """A client key other users can read is refused at reload, and the old config stays."""
    loose = OUT / "loose.key"
    loose.write_bytes((PKI / "client.key").read_bytes())
    loose.chmod(0o644)
    reply = configure(fs, ssl_cert_path=PKI / "client.crt", ssl_key_path=loose)
    assert reply.startswith("-ERR") and "ssl-key-path" in reply


def test_bearer(fs, ev):
    """Bearer: right token connects, wrong one gets 401 without fast retries; the token is never logged."""
    token_file = OUT / "token"
    token_file.write_text(TOKEN)
    rx = receiver("bearer", "--token-file", str(token_file))
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port), {"auth": {"bearer": "wrong-" + TOKEN}}) == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    assert "unauthorized" in reason, reason
    time.sleep(3)
    hangup(fs, uuid)
    rejected_during_wrong = len(ev.matching("connect_failed", uuid))
    assert rejected_during_wrong <= 8
    # the right token from the config, sent because the start URL has default-url's origin
    assert configure(fs, auth_bearer=TOKEN, default_url=wss(rx.port, "/other")) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    st = json.dumps(status(fs, uuid))
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    summary = rx.stop()
    clean(summary)
    assert rejected_during_wrong <= summary["rejected_401"] <= rejected_during_wrong + 1
    assert TOKEN not in st
    assert TOKEN not in ev.log_text()
    # API events carry api arguments, options included: see test_api_arguments_reach_api_events
    assert all(TOKEN not in json.dumps(e) for e in ev.events if e.get("Event-Name") != "API")


def test_config_bearer_only_to_default_origin(fs, ev):
    """The config token goes only to default-url's scheme, host and port: a start naming another receiver
    still starts, without it, and logs one warning."""
    token_file = OUT / "token"
    token_file.write_text(TOKEN)
    home = receiver("bearer-home", "--token-file", str(token_file))
    other = receiver("bearer-other", "--token-file", str(token_file))
    assert configure(fs, auth_bearer=TOKEN, default_url=wss(home.port)) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(other.port)) == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    assert "unauthorized" in reason, reason
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    wait_for(lambda: "auth-bearer withheld" in ev.log_text(), what="withheld warning")
    assert ev.log_text().count("auth-bearer withheld") == 1
    # the same origin with another path, the port written out, and the host in capitals still gets it
    uuid = call(fs)
    assert start(fs, uuid, f"wss://LocalHost:{home.port}/elsewhere?x=1") == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    # no default-url: the config token is never sent
    assert configure(fs, auth_bearer=TOKEN) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(home.port)) == "+OK"
    ev.wait("connect_failed", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    assert other.stop()["rejected_401"] >= 1
    clean(home.stop())
    assert TOKEN not in ev.log_text()


def withheld_after(ev, before, port):
    """The withheld warnings logged since `before`, once the start to `port` has logged its started line."""
    wait_for(lambda: f"started to wss://localhost:{port}/" in ev.log_text()[before:], what="started line")
    return [line for line in ev.log_text()[before:].splitlines() if "auth-bearer withheld" in line]


def test_own_bearer_to_any_origin(fs, ev):
    """A per-start bearer and audio_tap_bearer go to any origin, with no withheld warning."""
    own = "own-" + TOKEN
    token_file = OUT / "own-token"
    token_file.write_text(own)
    rx = receiver("bearer-own", "--token-file", str(token_file))
    assert configure(fs, auth_bearer=TOKEN, default_url="wss://localhost:1/tap") == "+OK"
    before = len(ev.log_text())
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port), {"auth": {"bearer": own}}) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    uuid = call(fs)
    assert fs.api(f"uuid_setvar {uuid} audio_tap_bearer {own}").startswith("+OK")
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    assert len([c for c in clean(rx.stop()) if c["start"]]) == 2
    assert withheld_after(ev, before, rx.port) == []


def test_global_bearer_ignored(fs, ev):
    """audio_tap_bearer set only as a FreeSWITCH global variable is never sent: any event socket user can
    read it with global_getvar. The start runs without it and logs a warning. Set on the channel, it is sent."""
    token_file = OUT / "token"
    token_file.write_text(TOKEN)
    rx = receiver("bearer-global", "--token-file", str(token_file))
    assert fs.api(f"global_setvar audio_tap_bearer={TOKEN}").startswith("+OK")
    try:
        before = len(ev.log_text())
        uuid = call(fs)
        assert start(fs, uuid, wss(rx.port)) == "+OK"
        assert "unauthorized" in json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
        wait_for(lambda: "audio_tap_bearer is not a channel variable (a global or scope one): ignored"
                 in ev.log_text()[before:], what="warning")
        hangup(fs, uuid)
        ev.wait("stopped", uuid)
        # on the channel it is sent, in any letter case: FreeSWITCH variable names ignore case
        for name in ("audio_tap_bearer", "AUDIO_TAP_BEARER"):
            before = len(ev.log_text())
            uuid = call(fs)
            assert fs.api(f"uuid_setvar {uuid} {name} {TOKEN}").startswith("+OK")
            assert start(fs, uuid, wss(rx.port)) == "+OK"
            ev.wait("connect", uuid)
            hangup(fs, uuid)
            ev.wait("stopped", uuid)
            assert "not a channel variable" not in ev.log_text()[before:]
    finally:
        fs.api("global_setvar audio_tap_bearer=")
    assert rx.stop()["rejected_401"] >= 1
    assert TOKEN not in ev.log_text()


def test_url_variable_withholds_config_bearer(fs, ev):
    """audio_tap_url naming another origin does not get the config token: one warning, and a 401."""
    token_file = OUT / "token"
    token_file.write_text(TOKEN)
    other = receiver("bearer-var", "--token-file", str(token_file))
    assert configure(fs, auth_bearer=TOKEN, default_url="wss://localhost:1/tap") == "+OK"
    before = len(ev.log_text())
    uuid = call(fs)
    assert fs.api(f"uuid_setvar {uuid} audio_tap_url {wss(other.port)}").startswith("+OK")
    assert start(fs, uuid, "default") == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    assert "unauthorized" in reason, reason
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    warned, = withheld_after(ev, before, other.port)
    assert "not default-url's" in warned
    assert other.stop()["rejected_401"] >= 1
    assert TOKEN not in ev.log_text()


def test_withheld_warning_wording(fs, ev):
    """A refused start logs no withheld warning. With no default-url, the warning says so."""
    rx = receiver("bearer-nodefault")
    assert configure(fs, auth_bearer=TOKEN, default_url="wss://localhost:1/tap") == "+OK"
    before = len(ev.log_text())
    uuid = call(fs)
    assert start(fs, uuid, f"ws://localhost:{rx.port}/tap").startswith("-ERR")  # allow-insecure is off
    assert configure(fs, auth_bearer=TOKEN) == "+OK"
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    warned, = withheld_after(ev, before, rx.port)
    assert "default-url is not set" in warned
    clean(rx.stop())


def cred_receiver(name, *args):
    cred_file = OUT / "cred"
    cred_file.write_text(CRED)
    return Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / name),
                 "--cred-file", str(cred_file), *args])


def cred_withheld_after(ev, before, url):
    """The cred withheld warnings logged since `before`, once the start to `url` has logged its started line."""
    wait_for(lambda: f"started to {url}" in ev.log_text()[before:], what="started line")
    return [line for line in ev.log_text()[before:].splitlines() if "cred withheld" in line]


def assert_cred_hidden(ev, *texts):
    """No form of the cred in the log, in any event, or in the given texts."""
    seen = ev.log_text() + "".join(json.dumps(e) for e in ev.events) + "".join(texts)
    assert [form for form in CRED_FORMS if form in seen] == []


def tls_receiver_args():
    return ["--cert", str(PKI / "server.crt"), "--key", str(PKI / "server.key")]


def test_basic_cred(fs, ev):
    """The config cred goes as HTTP Basic over wss:// to default-url's origin. A wrong password gets a 401 and
    slow retries, as a wrong bearer does. No form of the cred shows in the log, events, status or stats."""
    rx = cred_receiver("basic", *tls_receiver_args())
    assert configure(fs, cred=CRED, default_url=wss(rx.port, "/other")) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    seen = json.dumps(status(fs, uuid)) + json.dumps(stats(fs))
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    # a reload brings the new cred to new taps
    assert configure(fs, cred="it-user:wrong", default_url=wss(rx.port)) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    assert "unauthorized" in reason, reason
    time.sleep(3)
    seen += json.dumps(status(fs, uuid))
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    assert len(ev.matching("connect_failed", uuid)) <= 8
    summary = rx.stop()
    assert [c["start"] is not None for c in clean(summary)] == [True]
    assert summary["rejected_401"] >= 1
    assert_cred_hidden(ev, seen)


def test_cred_withheld_cross_origin(fs, ev):
    """A start to another origin runs without the cred and logs one warning."""
    rx = cred_receiver("basic-other", *tls_receiver_args())
    assert configure(fs, cred=CRED, default_url="wss://localhost:1/tap") == "+OK"
    before = len(ev.log_text())
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    assert "unauthorized" in reason, reason
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    warned, = cred_withheld_after(ev, before, wss(rx.port))
    assert "not default-url's" in warned
    assert rx.stop()["rejected_401"] >= 1
    assert_cred_hidden(ev)


@pytest.mark.parametrize("secret", [{"cred": CRED}, {"auth_bearer": TOKEN}])
def test_config_secret_refused_with_ws_default(fs, secret):
    """A config cred or auth-bearer with a ws:// default-url would travel in clear text: reload fails, naming
    the reason and not the secret."""
    reply = configure(fs, default_url="ws://127.0.0.1:1/tap", allow_insecure="true", **secret)
    assert reply.startswith("-ERR") and "ws://" in reply, reply
    assert not [s for s in (*CRED_FORMS, TOKEN) if s in reply]


def test_bearer_never_over_ws(fs, ev):
    """A bearer from the start options or audio_tap_bearer is refused for a ws:// URL. The config token, which
    goes only to a wss:// default-url, is withheld from a ws:// start with a warning, and the tap runs."""
    rx = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "ws-bearer"), "--insecure"])
    url = f"ws://127.0.0.1:{rx.port}/tap"
    assert configure(fs, allow_insecure="true", auth_bearer=TOKEN, default_url=f"wss://127.0.0.1:{rx.port}/tap") == "+OK"
    uuid = call(fs)
    refused = stats(fs)["taps_refused"]
    reply = start(fs, uuid, url, {"auth": {"bearer": "opt-" + TOKEN}})
    assert reply == "-ERR a bearer token is never sent over ws://: use wss://", reply
    assert fs.api(f"uuid_setvar {uuid} audio_tap_bearer var-{TOKEN}").startswith("+OK")
    assert start(fs, uuid, url) == "-ERR a bearer token is never sent over ws://: use wss://"
    assert stats(fs)["taps_refused"] == refused + 2
    assert fs.api(f"uuid_setvar {uuid} audio_tap_bearer").startswith("+OK")  # unset
    before = len(ev.log_text())
    assert start(fs, uuid, url) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    clean(rx.stop())
    wait_for(lambda: f"started to {url}" in ev.log_text()[before:], what="started line")
    warned, = [line for line in ev.log_text()[before:].splitlines() if "auth-bearer withheld" in line]
    assert "not default-url's" in warned


def secret_file(name, text, mode=0o600):
    path = OUT / name
    path.write_text(text)
    path.chmod(mode)
    return path


def test_secret_files(fs, ev):
    """auth-bearer-file and cred-file: the secret is read from the file, one trailing newline dropped, and
    read again at reload. The token and cred never show in a reply, the log or an event."""
    token_file = OUT / "token"
    token_file.write_text(TOKEN)
    rx = receiver("bearer-file", "--token-file", str(token_file))
    bearer = secret_file("auth-bearer.secret", "old-" + TOKEN + "\n")
    assert configure(fs, auth_bearer_file=bearer, default_url=wss(rx.port)) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    assert "unauthorized" in json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    secret_file("auth-bearer.secret", TOKEN + "\n")
    assert configure(fs, auth_bearer_file=bearer, default_url=wss(rx.port)) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    assert [c["start"] is not None for c in clean(rx.stop())][-1:] == [True]
    basic = cred_receiver("cred-file", *tls_receiver_args())
    cred = secret_file("cred.secret", CRED + "\n")
    assert configure(fs, cred_file=cred, default_url=wss(basic.port)) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(basic.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    assert [c["start"] is not None for c in clean(basic.stop())] == [True]
    assert_cred_hidden(ev)
    assert TOKEN not in ev.log_text()


@pytest.mark.parametrize("params,why", [
    ({"auth_bearer_file": "loose"}, "auth-bearer-file must not be accessible to other users"),
    ({"cred_file": "loose"}, "cred-file must not be accessible to other users"),
    ({"auth_bearer_file": "/it/out/none.secret"}, "auth-bearer-file cannot be read"),
    ({"cred_file": "empty"}, "cred-file is empty"),
    ({"auth_bearer_file": "good", "auth_bearer": TOKEN}, "auth-bearer and auth-bearer-file cannot both be set"),
    ({"cred_file": "cred", "cred": CRED}, "cred and cred-file cannot both be set"),
    ({"auth_bearer_file": "good", "cred_file": "cred"}, "cred and auth-bearer cannot both be set"),
    ({"auth_bearer_file": "good", "default_url": "ws://127.0.0.1:1/tap"}, "ws://"),
    ({"auth_bearer_file": "spaced"}, "auth-bearer has a character a header cannot carry"),
])
def test_secret_file_refused(fs, params, why):
    """A bad secret file fails reload with a reason that names the param and never the secret."""
    files = {"loose": ("x" + TOKEN, 0o644), "empty": ("\n", 0o600), "good": (TOKEN, 0o600),
             "cred": (CRED, 0o600), "spaced": ("a " + TOKEN, 0o600)}
    for key, value in params.items():
        if key.endswith("_file") and value in files:
            params[key] = secret_file(f"{value}.secret", *files[value])
    reply = configure(fs, **{"default_url": "wss://localhost:1/tap", "allow_insecure": "true", **params})
    assert reply.startswith("-ERR") and why in reply, reply
    assert not [s for s in (*CRED_FORMS, TOKEN) if s in reply]


@pytest.mark.parametrize("params,good", [({"ssl_cacert_file": None}, "ca.crt"),
                                         ({"ssl_cert_path": None, "ssl_key_path": PKI / "client.key"}, "client.crt")])
def test_damaged_certificate_refused(fs, params, good):
    """A damaged certificate after a good one fails reload, as OpenSSL's own file loaders do, with OpenSSL's
    reason and nothing of the file."""
    params, param = dict(params), next(iter(params))
    params[param] = secret_file(f"damaged-{good}", (PKI / good).read_text() +
                                "-----BEGIN CERTIFICATE-----\nMIIBdamaged!!\n-----END CERTIFICATE-----\n", 0o644)
    reply = configure(fs, **params)
    name = param.replace("_", "-")
    assert reply.startswith("-ERR") and f"{name} has a damaged certificate: bad base64 decode" in reply, reply
    assert "MIIB" not in reply


@pytest.mark.parametrize("params,param", [
    ({"ssl_cacert_file": "FIFO"}, "ssl-cacert-file"),
    ({"ssl_cert_path": "FIFO", "ssl_key_path": PKI / "client.key"}, "ssl-cert-path"),
    ({"ssl_cert_path": PKI / "client.crt", "ssl_key_path": "FIFO"}, "ssl-key-path"),
    ({"auth_bearer_file": "FIFO", "default_url": "wss://localhost:1/tap"}, "auth-bearer-file"),
    ({"cred_file": "FIFO", "default_url": "wss://localhost:1/tap"}, "cred-file"),
])
def test_fifo_file_refused_at_once(fs, params, param):
    """A FIFO named as a file param: opening it for reading would wait for a writer and hang the reload. It is
    refused at once as not a file."""
    fifo = OUT / f"fifo-{param}"
    if fifo.exists():
        fifo.unlink()
    os.mkfifo(fifo, 0o600)
    params = {k: (fifo if v == "FIFO" else v) for k, v in params.items()}
    values = dict(BASE)
    values.update({k.replace("_", "-"): str(v) for k, v in params.items()})
    CONF.write_text('<configuration name="audio_tap.conf" description="Audio Tap">\n  <settings>\n'
                    + "\n".join(f'    <param name="{k}" value="{v}"/>' for k, v in values.items())
                    + "\n  </settings>\n</configuration>\n")
    assert fs.api("reloadxml").startswith("+OK")
    try:
        began = time.monotonic()
        reply = fs.api("audio_tap reload", timeout=10)
        assert reply == f"-ERR {param} is not a file", reply
        assert time.monotonic() - began < 2
    finally:
        # a reader stuck in open() is let go, so a failed run does not leave FreeSWITCH hanging
        try:
            os.close(os.open(fifo, os.O_WRONLY | os.O_NONBLOCK))
        except OSError:
            pass


def test_own_bearer_replaces_cred(fs, ev):
    """A per-start bearer or audio_tap_bearer replaces the config cred for that tap, with no warning."""
    own = "own-" + TOKEN
    token_file = OUT / "own-token"
    token_file.write_text(own)
    rx = receiver("basic-own", "--token-file", str(token_file))
    assert configure(fs, cred=CRED, default_url=wss(rx.port)) == "+OK"
    before = len(ev.log_text())
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port), {"auth": {"bearer": own}}) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    uuid = call(fs)
    assert fs.api(f"uuid_setvar {uuid} audio_tap_bearer {own}").startswith("+OK")
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    summary = rx.stop()
    assert len([c for c in clean(summary) if c["start"]]) == 2 and summary["rejected_401"] == 0
    assert cred_withheld_after(ev, before, wss(rx.port)) == []


def test_cred_from_environment(fs, ev):
    """cred="$${it_cred}": env-set in freeswitch.xml copies it from the FreeSWITCH container's environment."""
    rx = cred_receiver("basic-env", *tls_receiver_args())
    assert configure(fs, cred="$${it_cred}", default_url=wss(rx.port)) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    assert [c["start"] is not None for c in clean(rx.stop())] == [True]


@pytest.mark.parametrize("params,why", [
    ({"cred": "no-colon"}, "cred must be user:password"), ({"cred": ":no-user"}, "cred needs a user"),
    ({"cred": "u:tab&#9;here"}, "cred must be printable ASCII"), ({"cred": "u:" + "x" * 1100}, "cred is too long"),
    ({"cred": CRED, "auth_bearer": TOKEN}, "auth-bearer"),
    ({"auth_scheme": "digest"}, "digest"), ({"cred": CRED, "auth_scheme": "NTLM"}, "ntlm"),
])
def test_cred_config_refused(fs, params, why):
    """A bad cred or auth-scheme fails reload with a reason that never quotes the secret."""
    reply = configure(fs, **params)
    assert reply.startswith("-ERR") and why in reply, reply
    assert not [s for s in (*CRED_FORMS, TOKEN, "no-colon", "no-user", "here") if s in reply]


def test_reconnect_and_resume(fs, ev):
    """Receiver killed for 3 s: the call stays up, reconnect events fire, start is resumed with last_seq,
    and the frames lost to the 1 s buffer show as a hole in seq."""
    assert configure(fs, buffer_seconds=1) == "+OK"
    rx = receiver("kill-1")
    port = rx.port
    uuid = call(fs)
    assert start(fs, uuid, wss(port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(2)
    rx.kill()
    ev.wait("disconnect", uuid)
    time.sleep(3)
    assert exists(fs, uuid)
    rx2 = receiver("kill-2", "--expect-restart", port=port)
    ev.wait("reconnect", uuid)
    time.sleep(2)
    st = status(fs, uuid)
    assert st["reconnects"] == 1 and st["frames_dropped"] > 0
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx2.stop())
    assert conn["resumed"] is True and isinstance(conn["claimed_last_seq"], int)
    assert conn["first_seq"] > conn["claimed_last_seq"] + 1  # the hole: audio the 1 s buffer could not keep
    assert conn["gap_flags"] >= 1 and conn["stop"]["reason"] == "hangup"


def getvar(fs, uuid, name):
    return fs.api(f"uuid_getvar {uuid} {name}")


def words(event):
    """The Reason and State headers of an event, and None for one that has none."""
    return event.get("Reason"), event.get("State")


@contextlib.contextmanager
def watch_vars(fs, ev, uuid, name="default"):
    """Reads the tap's two channel variables the moment each of its events arrives. Yields {event name: (state,
    stop_reason)}. A variable written after its event would show up here as the old value."""
    seen = {}

    def hook(event):
        if event.get("Unique-ID") == uuid and event.get("Tap-Name") == name:
            seen[event["Event-Subclass"].split("::")[1]] = (getvar(fs, uuid, f"audio_tap_{name}_state"),
                                                           getvar(fs, uuid, f"audio_tap_{name}_stop_reason"))

    ev.hook = hook
    try:
        yield seen
    finally:
        ev.hook = None


def test_give_up_never_reached(fs, ev):
    """give-up-ms 2000 and nothing listening: give_up, then stopped with receiver_lost, and the dialplan sees failed."""
    assert configure(fs, give_up_ms=2000) == "+OK"
    gave_up = stats(fs)["give_ups"]
    uuid = call(fs)
    began = time.monotonic()
    assert start(fs, uuid, wss(free_port())) == "+OK"
    assert getvar(fs, uuid, "audio_tap_default_state") == "connecting"
    give_up = ev.wait("give_up", uuid)[0]
    body = json.loads(give_up["_body"])
    assert body["attempts"] >= 1 and body["down_ms"] >= 2000 and body["reason"]
    stopped = ev.wait("stopped", uuid)[0]
    assert json.loads(stopped["_body"])["reason"] == "receiver_lost"
    assert words(give_up) == words(stopped) == ("receiver_lost", "failed")
    assert time.monotonic() - began < 5
    assert getvar(fs, uuid, "audio_tap_default_state") == "failed"
    assert getvar(fs, uuid, "audio_tap_default_stop_reason") == "receiver_lost"
    no_taps(fs, 5)
    assert stats(fs)["give_ups"] == gave_up + 1
    assert exists(fs, uuid)


def test_give_up_after_connection_lost(fs, ev):
    """The budget counts from the loss of a connection that stayed open 10 s: a receiver killed and never back."""
    assert configure(fs, give_up_ms=2000) == "+OK"
    rx = receiver("give-up-lost")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(11)  # longer than the budget and than 10 s: a connected tap must not give up, and the outage is over
    assert not ev.matching("give_up", uuid)
    rx.kill()
    ev.wait("disconnect", uuid)
    lost = time.monotonic()
    assert getvar(fs, uuid, "audio_tap_default_state") == "reconnecting"
    give_up = ev.wait("give_up", uuid)[0]
    body = json.loads(give_up["_body"])
    assert body["down_ms"] >= 2000 and body["attempts"] >= 1
    stopped = ev.wait("stopped", uuid)[0]
    assert json.loads(stopped["_body"])["reason"] == "receiver_lost"
    assert words(give_up) == words(stopped) == ("receiver_lost", "failed")
    assert time.monotonic() - lost < 6
    assert getvar(fs, uuid, "audio_tap_default_state") == "failed"
    assert getvar(fs, uuid, "audio_tap_default_stop_reason") == "receiver_lost"
    no_taps(fs, 5)
    assert exists(fs, uuid)


def test_give_up_receiver_that_drops_at_once(fs, ev):
    """A receiver that accepts each connection and drops it at once does not reset the budget: the tap gives up
    give-up-ms after the outage began, not after the last open connection."""
    rx = receiver("give-up-flap", "--drop-after", "0", "--fault-connections", "0")
    uuid = call(fs)
    began = time.monotonic()
    assert start(fs, uuid, wss(rx.port), {"give_up_ms": 3000}) == "+OK"
    give_up = ev.wait("give_up", uuid, timeout=10)[0]
    assert time.monotonic() - began < 3 + 1 + 1  # the budget, one backoff (reconnect-max-ms 1000), slack
    body = json.loads(give_up["_body"])
    assert body["down_ms"] >= 3000 and body["attempts"] >= 2
    assert words(give_up) == ("receiver_lost", "failed")
    assert len(ev.matching("disconnect", uuid)) >= 2  # it did connect, again and again
    assert exists(fs, uuid)
    no_taps(fs, 5)
    rx.stop()


def test_give_up_default_is_60_seconds(fs, ev):
    """No give-up-ms anywhere: a tap to a dead port retries for 60 s, then gives up. The call stays up."""
    uuid = call(fs)
    began = time.monotonic()
    assert start(fs, uuid, wss(free_port())) == "+OK"
    time.sleep(4)
    assert status(fs, uuid)["state"] in ("connecting", "reconnecting")
    assert not ev.matching("give_up", uuid)
    give_up = ev.wait("give_up", uuid, timeout=75)[0]
    assert 59 <= time.monotonic() - began < 70
    body = json.loads(give_up["_body"])
    assert body["down_ms"] >= 60000 and body["attempts"] > 10
    assert words(give_up) == ("receiver_lost", "failed")
    assert exists(fs, uuid)
    no_taps(fs, 5)


@pytest.mark.parametrize("value", ["0", "999", "86400001", "-1000", "abc"])
def test_give_up_ms_out_of_range_refused(fs, value):
    """0 is not "never": the config refuses it and every other value outside 1000..86400000, and names only the
    parameter."""
    reply = configure(fs, give_up_ms=value)
    assert reply.startswith("-ERR") and "give-up-ms" in reply, reply
    assert not re.search(rf"(?<![\w-]){re.escape(value)}(?![\w-])", reply), reply


def test_give_up_ms_zero_refused_at_load(fs, ev):
    """The same check runs when the module loads: it does not load, and the log names the parameter."""
    assert fs.api("unload mod_audio_tap").startswith("+OK")
    try:
        CONF.write_text(CONF.read_text().replace("</settings>", '<param name="give-up-ms" value="0"/></settings>'))
        assert fs.api("reloadxml").startswith("+OK")
        assert "-ERR" in fs.api("load mod_audio_tap")
        assert fs.api("module_exists mod_audio_tap") == "false"
        wait_for(lambda: "mod_audio_tap not loaded: invalid give-up-ms" in ev.log_text(), what="the load error")
    finally:
        write_conf()
        assert fs.api("reloadxml").startswith("+OK")
        assert fs.api("load mod_audio_tap").startswith("+OK")


def test_give_up_ms_option_overrides_config(fs, ev):
    """The start options (the argument, or audio_tap_options when there is none) beat the config, both ways."""
    assert configure(fs, give_up_ms=600000) == "+OK"
    dead = wss(free_port())
    uuid = call(fs)
    began = time.monotonic()
    assert start(fs, uuid, dead, {"give_up_ms": 2000}) == "+OK"
    body = json.loads(ev.wait("give_up", uuid)[0]["_body"])
    assert body["down_ms"] >= 2000 and time.monotonic() - began < 6
    uuid = call(fs)
    assert fs.api(f"uuid_setvar {uuid} audio_tap_options {json.dumps({'give_up_ms': 2000})}").startswith("+OK")
    assert fs.api(f"audio_tap {uuid} start {dead}") == "+OK"
    ev.wait("give_up", uuid)
    assert exists(fs, uuid)
    # the argument wins over the variable
    uuid = call(fs)
    assert fs.api(f"uuid_setvar {uuid} audio_tap_options {json.dumps({'give_up_ms': 2000})}").startswith("+OK")
    assert start(fs, uuid, dead, {"give_up_ms": 600000}) == "+OK"
    # and a long option beats a short config
    assert configure(fs, give_up_ms=1000) == "+OK"
    other = call(fs)
    assert start(fs, other, dead, {"give_up_ms": 600000}) == "+OK"
    time.sleep(4)
    assert not ev.matching("give_up", uuid) and not ev.matching("give_up", other)
    assert status(fs, other)["state"] in ("connecting", "reconnecting")
    hangup(fs, uuid)
    hangup(fs, other)
    # out of range, or the wrong type: refused whole, naming the field and not the value
    uuid = call(fs)
    for bad in (0, 999, 86400001, 1000.5, "60000", True, None):
        reply = start(fs, uuid, dead, {"give_up_ms": bad})
        assert reply.startswith("-ERR") and "give_up_ms" in reply, (bad, reply)
        assert "60000" not in reply and "86400001" not in reply
    assert status(fs, uuid) == "-ERR no such tap"


def test_give_up_on_permanent_error_option_refused(fs):
    uuid = call(fs)
    for bad in (0, 1, "true", None):
        reply = start(fs, uuid, wss(free_port()), {"give_up_on_permanent_error": bad})
        assert reply.startswith("-ERR") and "give_up_on_permanent_error" in reply, (bad, reply)
    assert configure(fs, give_up_on_permanent_error="maybe").startswith("-ERR")


PERMANENT = ["401", "403", "wrong-ca", "wrong-host"]
NOT_PERMANENT = ["404", "503", "no-subprotocol", "dead-port", "client-cert-required"]
# what each failure says, in the last error that give_up and connect_failed carry
SAYS = {"401": "unauthorized", "403": "not 101", "wrong-ca": "cert", "wrong-host": "tls=hostname"}


def refuser(fs, kind, **conf):
    """Applies the config and starts a receiver that fails the way kind says: (receiver, url, start options)."""
    assert configure(fs, **conf, **({"ssl_cacert_file": PKI / "wrong-ca.crt"} if kind == "wrong-ca" else {})) == "+OK"
    opts = None
    if kind == "401":
        (OUT / "token").write_text(TOKEN)
        rx = receiver("refuse-401", "--token-file", str(OUT / "token"))
        opts = {"auth": {"bearer": "wrong-" + TOKEN}}
    elif kind in ("403", "404", "503"):
        rx = receiver(f"refuse-{kind}", "--refuse", kind)
    elif kind == "wrong-ca":
        rx = receiver("refuse-wrong-ca")
    elif kind == "wrong-host":
        rx = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "refuse-wrong-host"),
                   "--cert", str(PKI / "wrong-host.crt"), "--key", str(PKI / "wrong-host.key")])
    elif kind == "no-subprotocol":
        rx = odd("noproto")
    elif kind == "client-cert-required":
        rx = receiver("refuse-mtls", "--client-ca", str(PKI / "ca.crt"))
    else:
        return None, wss(free_port()), None
    return rx, wss(rx.port), opts


def nothing_secret(ev, fs, uuid):
    """No bearer in an event, a variable or the status, and no URL userinfo."""
    for secret in (TOKEN, "wrong-" + TOKEN):
        assert secret not in ev.log_text()
        assert all(secret not in json.dumps(e) for e in ev.events if e.get("Event-Name") != "API")
    for name in ("state", "stop_reason"):
        assert TOKEN not in getvar(fs, uuid, f"audio_tap_default_{name}")


@pytest.mark.parametrize("kind", PERMANENT)
def test_permanent_error_gives_up_at_once(fs, ev, kind):
    """A 401, a 403 or a bad server certificate cannot be cured by retrying: with the default (true) the tap gives
    up at the first attempt, stop_reason error, state failed. The call is not touched."""
    rx, url, opts = refuser(fs, kind, give_up_on_permanent_error=None)
    gave_up = stats(fs)["give_ups"]
    uuid = call(fs)
    with watch_vars(fs, ev, uuid) as seen:
        assert start(fs, uuid, url, opts) == "+OK"
        give_up = ev.wait("give_up", uuid, timeout=2)[0]
        stopped = ev.wait("stopped", uuid, timeout=2)[0]
        wait_for(lambda: len(seen) == 2, what="both events read")
    body = json.loads(give_up["_body"])
    assert body["attempts"] == 1 and SAYS[kind] in body["reason"], body
    assert json.loads(stopped["_body"])["reason"] == "error"
    assert words(give_up) == words(stopped) == ("error", "failed")
    assert seen == {"give_up": ("failed", "error"), "stopped": ("failed", "error")}
    assert getvar(fs, uuid, "audio_tap_default_state") == "failed"
    assert getvar(fs, uuid, "audio_tap_default_stop_reason") == "error"
    assert stats(fs)["give_ups"] == gave_up + 1
    assert exists(fs, uuid)
    no_taps(fs, 5)
    time.sleep(1.5)
    assert len(ev.matching("give_up", uuid)) == 1 and not ev.matching("connect", uuid)
    nothing_secret(ev, fs, uuid)
    summary = rx.stop()
    assert all(c["start"] is None for c in summary["connections"])
    if kind in ("401", "403"):
        assert summary["rejected_401"] + summary["refused"] == 1  # one attempt, not a second
    assert exists(fs, uuid)


@pytest.mark.parametrize("kind", PERMANENT)
def test_permanent_error_retries_when_off(fs, ev, kind):
    """With give-up-on-permanent-error false the same failures follow the slow backoff."""
    rx, url, opts = refuser(fs, kind, give_up_on_permanent_error="false")
    uuid = call(fs)
    assert start(fs, uuid, url, opts) == "+OK"
    failed = ev.wait("connect_failed", uuid, count=3, timeout=20)
    assert SAYS[kind] in json.loads(failed[0]["_body"])["reason"]
    assert not ev.matching("give_up", uuid)
    assert status(fs, uuid)["state"] in ("connecting", "reconnecting")
    assert getvar(fs, uuid, "audio_tap_default_state") != "failed"
    hangup(fs, uuid)
    stopped = ev.wait("stopped", uuid)[0]
    assert words(stopped) == ("hangup", "stopped")
    rx.stop()


def test_permanent_error_off_follows_the_budget(fs, ev):
    """Off, a 401 still ends with the give-up-ms budget, as a receiver that stays unreachable does."""
    rx, url, opts = refuser(fs, "401", give_up_on_permanent_error="false", give_up_ms=3000)
    uuid = call(fs)
    began = time.monotonic()
    assert start(fs, uuid, url, opts) == "+OK"
    give_up = ev.wait("give_up", uuid)[0]
    body = json.loads(give_up["_body"])
    assert body["attempts"] >= 2 and body["down_ms"] >= 3000 and "unauthorized" in body["reason"]
    assert words(give_up) == ("receiver_lost", "failed")
    assert time.monotonic() - began < 8
    assert exists(fs, uuid)
    rx.stop()


@pytest.mark.parametrize("kind", NOT_PERMANENT)
def test_other_errors_are_not_permanent(fs, ev, kind):
    """A 404 or 5xx, a refused subprotocol, a dead port, a peer that wants a client certificate: retried, as before."""
    rx, url, opts = refuser(fs, kind, give_up_on_permanent_error=None)
    uuid = call(fs)
    assert start(fs, uuid, url, opts) == "+OK"
    ev.wait("connect_failed", uuid, count=3, timeout=20)
    assert not ev.matching("give_up", uuid)
    assert status(fs, uuid)["state"] in ("connecting", "reconnecting")
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    if rx:
        rx.stop()


def test_permanent_error_option_overrides_config(fs, ev):
    """The option beats the config both ways, and audio_tap_options carries it when start has no JSON."""
    rx, url, _ = refuser(fs, "403", give_up_on_permanent_error=None)
    uuid = call(fs)
    assert start(fs, uuid, url, {"give_up_on_permanent_error": False}) == "+OK"
    ev.wait("connect_failed", uuid, count=3, timeout=20)
    assert not ev.matching("give_up", uuid)
    hangup(fs, uuid)
    assert configure(fs, give_up_on_permanent_error="false") == "+OK"
    uuid = call(fs)
    assert fs.api(f"uuid_setvar {uuid} audio_tap_options {json.dumps({'give_up_on_permanent_error': True})}").startswith("+OK")
    assert fs.api(f"audio_tap {uuid} start {url}") == "+OK"
    assert words(ev.wait("give_up", uuid, timeout=2)[0]) == ("error", "failed")
    assert exists(fs, uuid)
    rx.stop()


def test_variables_are_set_before_the_events(fs, ev):
    """The dialplan reads the right state the moment an event arrives. An API stop keeps its own words for the
    receiver and the event body, while the variable and the Reason header say api."""
    rx = receiver("order-1")
    port = rx.port
    uuid = call(fs)
    with watch_vars(fs, ev, uuid) as seen:
        assert start(fs, uuid, wss(port)) == "+OK"
        ev.wait("connect", uuid)
        rx.kill()
        ev.wait("disconnect", uuid)
        rx2 = receiver("order-2", "--expect-restart", port=port)
        ev.wait("reconnect", uuid)
        assert fs.api(f"audio_tap {uuid} stop default caller-asked") == "+OK"
        stopped = ev.wait("stopped", uuid)[0]
        wait_for(lambda: "stopped" in seen, what="stopped read")
    # connect_failed also comes while the receiver is down: its variable is the same as disconnect's
    assert seen.pop("connect_failed", ("reconnecting", "_undef_")) == ("reconnecting", "_undef_")
    assert seen == {"connect": ("connected", "_undef_"), "disconnect": ("reconnecting", "_undef_"),
                    "reconnect": ("connected", "_undef_"), "stopped": ("stopped", "api")}
    assert words(stopped) == ("api", "stopped")
    assert json.loads(stopped["_body"])["reason"] == "caller-asked"
    conn = clean(rx2.stop())[0]
    assert conn["stop"]["reason"] == "caller-asked"
    assert exists(fs, uuid)


@pytest.mark.parametrize("how", ["hangup", "api", "server"])
def test_stop_reasons(fs, ev, how):
    """The reasons that are not about a lost receiver: variable, Reason header and event body agree."""
    rx = receiver(f"reason-{how}", *(["--stop-after", "5"] if how == "server" else []))
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    if how == "hangup":
        hangup(fs, uuid)
    elif how == "api":
        assert fs.api(f"audio_tap {uuid} stop") == "+OK"
    stopped = ev.wait("stopped", uuid)[0]
    assert words(stopped) == (how, "stopped")
    assert json.loads(stopped["_body"])["reason"] == how
    if how != "hangup":  # the channel is gone
        assert getvar(fs, uuid, "audio_tap_default_stop_reason") == how
        assert getvar(fs, uuid, "audio_tap_default_state") == "stopped"
        assert exists(fs, uuid)
    rx.stop()


def test_channel_variables(fs, ev):
    """The dialplan sees the tap's state: connected, reconnecting after a receiver loss, connected again, stopped."""
    rx = receiver("vars-1")
    port = rx.port
    uuid = call(fs)
    assert start(fs, uuid, wss(port), {"name": "main"}) == "+OK"
    # The service thread writes connecting a moment after +OK, and the receiver can answer before this read.
    assert getvar(fs, uuid, "audio_tap_main_state") in ("_undef_", "connecting", "connected")
    ev.wait("connect", uuid)
    assert getvar(fs, uuid, "audio_tap_main_state") == "connected"
    rx.kill()
    ev.wait("disconnect", uuid)
    assert getvar(fs, uuid, "audio_tap_main_state") == "reconnecting"
    rx2 = receiver("vars-2", "--expect-restart", port=port)
    ev.wait("reconnect", uuid)
    assert getvar(fs, uuid, "audio_tap_main_state") == "connected"
    assert getvar(fs, uuid, "audio_tap_main_stop_reason") == "_undef_"
    assert fs.api(f"audio_tap {uuid} stop main") == "+OK"
    ev.wait("stopped", uuid)
    assert getvar(fs, uuid, "audio_tap_main_state") == "stopped"
    assert getvar(fs, uuid, "audio_tap_main_stop_reason") == "api"
    assert getvar(fs, uuid, "audio_tap_default_state") == "_undef_"
    clean(rx2.stop())


def test_restart_same_name_keeps_state(fs, ev):
    """A stopped tap that finishes late must not overwrite the variables of a new tap of the same name."""
    rx = receiver("vars-restart")
    uuid = call(fs)
    for _ in range(5):
        assert start(fs, uuid, wss(rx.port), {"name": "x"}) == "+OK"
        wait_for(lambda: status(fs, uuid, "x")["state"] == "connected", what="the tap connected")
        assert fs.api(f"audio_tap {uuid} stop x") == "+OK"
        assert start(fs, uuid, wss(rx.port), {"name": "x"}) == "+OK"
        wait_for(lambda: status(fs, uuid, "x")["state"] == "connected", what="the new tap connected")
        wait_for(lambda: stats(fs)["active_taps"] == 1, what="the old tap freed")
        assert getvar(fs, uuid, "audio_tap_x_state") == "connected"
        assert getvar(fs, uuid, "audio_tap_x_stop_reason") == "_undef_"
        assert fs.api(f"audio_tap {uuid} stop x") == "+OK"
        wait_for(lambda: stats(fs)["active_taps"] == 0, what="all taps freed")
    hangup(fs, uuid)
    clean(rx.stop())


def test_restart_same_name_failed_start_keeps_state(fs, ev):
    """An old tap that drains after a new tap of its name already failed must not overwrite the failed state."""
    rx_bad, bad_url, opts = refuser(fs, "401", give_up_on_permanent_error=None)
    rx = receiver("vars-late-old")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port), {"name": "x"}) == "+OK"
    wait_for(lambda: status(fs, uuid, "x")["state"] == "connected", what="the tap connected")
    assert fs.api(f"audio_tap {uuid} stop x") == "+OK"
    assert start(fs, uuid, bad_url, {"name": "x", **opts}) == "+OK"
    ev.wait("give_up", uuid)
    ev.wait("stopped", uuid, count=2)
    no_taps(fs, 5)
    assert getvar(fs, uuid, "audio_tap_x_state") == "failed"
    assert getvar(fs, uuid, "audio_tap_x_stop_reason") == "error"
    hangup(fs, uuid)
    clean(rx.stop())
    rx_bad.stop()


def test_drop_resume_no_loss(fs, ev):
    """A dropped connection with the default buffer: resumed, nothing missing after last_seq."""
    rx = receiver("drop", "--drop-after", "50")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("reconnect", uuid)
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    first, second = clean(rx.stop())
    assert second["resumed"] is True and second["first_seq"] == second["claimed_last_seq"] + 1
    assert second["claimed_last_seq"] >= first["last_seq"]


def test_ping_timeout(fs, ev):
    """No pongs: the tap reconnects after ping-timeout-s (3 s here)."""
    rx = receiver("nopong", "--no-pong-after", "10")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    rx.wait_line("FAULT no-pong")
    fault = time.monotonic()
    gone = ev.wait("disconnect", uuid, timeout=15)[0]
    assert json.loads(gone["_body"])["reason"] == "ping timeout"
    assert 2.0 <= time.monotonic() - fault <= 6.0
    ev.wait("reconnect", uuid)
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    clean(rx.stop())
    assert stats(fs)["ping_timeouts"] >= 1


def test_server_stop(fs, ev):
    """The receiver's stop ends the tap cleanly, the call goes on, and a new tap of the name can start."""
    rx = receiver("srvstop", "--stop-after", "25")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    stopped = ev.wait("stopped", uuid)[0]
    assert json.loads(stopped["_body"])["reason"] == "server"
    time.sleep(1)
    assert exists(fs, uuid)
    assert status(fs, uuid).startswith("-ERR")
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid, count=2)
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid, count=2)
    first, second = clean(rx.stop())
    assert first["stop"]["reason"] == "server" and second["resumed"] is False


def test_slow_receiver(fs, ev):
    """A receiver 10x slower than real time: overrun events, drops counted, call audio untouched."""
    assert configure(fs, buffer_seconds=1, ping_interval_s=5, ping_timeout_s=30, allow_insecure="true") == "+OK"
    rx = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "slow"), "--insecure",
               "--slow", "10"])
    uuid = call(fs)
    rec = OUT / f"slow-{uuid}.wav"
    assert fs.api(f"uuid_record {uuid} start {rec}").startswith("+OK")
    began = time.monotonic()
    assert start(fs, uuid, f"ws://127.0.0.1:{rx.port}/tap") == "+OK"
    time.sleep(8)
    overruns = ev.matching("overrun", uuid)
    assert overruns and len(overruns) <= 9  # at most one a second
    assert status(fs, uuid)["frames_dropped"] > 0
    hangup(fs, uuid)
    ended = time.monotonic()
    ev.wait("stopped", uuid)
    clean(rx.stop())
    wait_for(lambda: rec.exists() and rec.stat().st_size > 0, what="recording")
    with wave.open(str(rec)) as w:
        recorded = w.getnframes() / w.getframerate()
    assert recorded >= (ended - began) - 0.5, (recorded, ended - began)


def test_two_named_taps(fs, ev):
    """Two named taps on one channel to two receivers get identical audio."""
    rx_a, rx_b = receiver("two-a"), receiver("two-b")
    uuid = call(fs)
    rate = int(fs.api(f"uuid_getvar {uuid} read_rate") or 8000)
    opts = {"rate": rate if rate in (8000, 16000, 24000, 48000) else 16000}
    assert start(fs, uuid, wss(rx_a.port), {**opts, "name": "a"}) == "+OK"
    assert start(fs, uuid, wss(rx_b.port), {**opts, "name": "b"}) == "+OK"
    assert start(fs, uuid, wss(rx_b.port), {**opts, "name": "b"}).startswith("-ERR")
    ev.wait("connect", uuid, tap="a")
    ev.wait("connect", uuid, tap="b")
    time.sleep(4)
    assert status(fs, uuid, "a")["name"] == "a" and status(fs, uuid, "b")["name"] == "b"
    hangup(fs, uuid)
    ev.wait("stopped", uuid, count=2)
    (a,), (b,) = clean(rx_a.stop()), clean(rx_b.stop())
    assert a["start"]["tap"] == "a" and b["start"]["tap"] == "b"
    pcm_a, pcm_b = (Path(c["wav"]).read_bytes()[44:] for c in (a, b))
    frame = opts["rate"] // 50 * 4
    window = pcm_b[50 * frame:60 * frame]
    at = pcm_a.find(window)
    assert at >= 0 and at % 4 == 0, "tap b's audio is not in tap a's"
    # From one second into tap b (the first reads of each bug may pad) to the end of either.
    start_b = 50 * frame
    frames = (min(len(pcm_a) - at, len(pcm_b) - start_b) // frame) - 1
    same = sum(pcm_a[at + i * frame:at + (i + 1) * frame] == pcm_b[start_b + i * frame:start_b + (i + 1) * frame]
               for i in range(frames))
    assert frames > 100 and same == frames, (same, frames)


def test_drachtio_compat(fs, ev):
    """audio.drachtio.org: metadata first, then raw L16 with no header."""
    rx = receiver("drachtio", "--drachtio", "--rate", "16000", "--channels", "2")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port), {"subprotocol": "audio.drachtio.org", "metadata": {"a": 1}}) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(2)
    assert status(fs, uuid)["subprotocol"] == "audio.drachtio.org"
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    assert conn["metadata"] == {"a": 1} and conn["frames"] > 50 and conn["close_code"] == 1000


def test_mixes_and_rates(fs, ev):
    """Each mix and rate yields the layout and frame size it announces (the receiver checks both)."""
    rx = receiver("mixes")
    uuid = call(fs)
    cases = [("stereo", 8000), ("mono-caller", 24000), ("mono-agent", 48000), ("mixed", 16000)]
    for name, (mix, rate) in zip("abcd", cases):
        assert start(fs, uuid, wss(rx.port), {"name": name, "mix": mix, "rate": rate}) == "+OK"
    ev.wait("connect", uuid, count=4)
    time.sleep(3)
    hangup(fs, uuid)
    ev.wait("stopped", uuid, count=4)
    conns = {c["start"]["tap"]: c for c in clean(rx.stop())}
    for name, (mix, rate) in zip("abcd", cases):
        fmt = conns[name]["start"]["format"]
        assert fmt["rate"] == rate and fmt["channels"] == (2 if mix == "stereo" else 1)
        file_rate, chans = channels(conns[name]["wav"])
        want = {"stereo": None, "mono-caller": 440, "mono-agent": 1000, "mixed": None}[mix]
        if want:
            assert abs(peak(chans[0], file_rate) - want) <= 10, (mix, peak(chans[0], file_rate))


def test_bridge_and_transfer(fs, ev):
    """The agent side written by a bridge (another thread), then a transfer mid-tap: one stream, no holes."""
    rx = receiver("bridge")
    uuid = str(uuidlib.uuid4())
    reply = fs.api(f"originate {{origination_uuid={uuid},loopback_bowout=false}}loopback/tone440/it "
                   f"&bridge({{loopback_bowout=false}}loopback/tone1000/it)")
    assert reply.startswith("+OK"), reply
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(3)
    assert fs.api(f"uuid_transfer {uuid} tone440 XML it").startswith("+OK")
    time.sleep(3)
    assert status(fs, uuid)["state"] == "connected"
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    assert conn["holes"] == 0 and conn["frames"] >= 250
    rate, (left, right) = channels(conn["wav"])
    assert abs(peak(left, rate) - 440) <= 10 and abs(peak(right, rate) - 1000) <= 10


def test_largest_handshake(fs, ev):
    """The largest handshake allowed: a 2 KiB URL, a 4 KiB bearer token and 16 headers, filling the 16 KiB
    options limit."""
    token = "t" * 4096
    token_file = OUT / "big-token"
    token_file.write_text(token)
    rx = receiver("big", "--token-file", str(token_file))
    base = wss(rx.port, "/")
    url = base + "p" * (2048 - len(base))
    headers = {f"X-Big-{i:02d}": "v" * 740 for i in range(16)}
    assert len(json.dumps({"auth": {"bearer": token}, "headers": headers})) <= 16384
    uuid = call(fs)
    assert start(fs, uuid, url, {"auth": {"bearer": token}, "headers": headers}) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    assert len(conn["path"]) == 2048 - len(base) + 1
    assert all(conn["headers"].get(k.lower()) == v for k, v in headers.items())


def test_restart_right_after_stop(fs, ev):
    """stop then start with the same name at once: the old tap drains while the new one starts."""
    rx = receiver("restart")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(1)
    assert fs.api(f"audio_tap {uuid} stop") == "+OK"
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid, count=2)
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid, count=2)
    first, second = clean(rx.stop())
    assert first["stop"]["reason"] == "api" and second["resumed"] is False


def test_dialplan_application(fs, ev):
    """The audio_tap application, with options from the audio_tap_options channel variable."""
    rx = receiver("app")
    uuid = str(uuidlib.uuid4())
    assert fs.api(f"originate {{origination_uuid={uuid}}}loopback/tap_{rx.port}/it &playback({AGENT_TONE})").startswith("+OK")
    connected = ev.wait("connect", tap="app")[0]
    time.sleep(2)
    hangup(fs, uuid)
    ev.wait("stopped", connected["Unique-ID"])
    conn, = clean(rx.stop())
    assert conn["start"]["tap"] == "app" and conn["start"]["metadata"] == {"from": "dialplan"}
    assert conn["frames"] > 50


def test_concurrent_calls(fs, ev):
    """Many calls with a tap each at once: nothing dropped, and the media callback stays short."""
    count = int(os.environ.get("IT_CONCURRENT", "20"))
    rx = receiver("concurrent")
    uuids = [call(fs) for _ in range(count)]
    for uuid in uuids:
        assert start(fs, uuid, wss(rx.port)) == "+OK"
    for uuid in uuids:
        ev.wait("connect", uuid)
    time.sleep(10)
    s = stats(fs)
    for uuid in uuids:
        hangup(fs, uuid)
    for uuid in uuids:
        ev.wait("stopped", uuid)
    conns = clean(rx.stop())
    assert len(conns) == count and all(c["stop"]["frames_dropped"] == 0 for c in conns)
    mean = s["media_us_total"] / max(s["media_calls"], 1)
    print(f"{count} calls: media callback mean {mean:.1f} us, max {s['media_us_max']} us, {s['media_calls']} calls")
    assert mean < 1000



def test_pause_resume_dtmf_hold(fs, ev):
    """Paused audio never leaves; DTMF keyed while paused is suppressed; DTMF and hold are evented once."""
    rx = receiver("pause")
    uuid = call(fs)
    b_leg = other_leg(fs, uuid)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(1)
    assert fs.api(f"audio_tap {uuid} pause") == "+OK"
    assert status(fs, uuid)["paused"] is True
    fs.api(f"uuid_send_dtmf {b_leg} 4")
    time.sleep(1.5)
    assert fs.api(f"audio_tap {uuid} resume") == "+OK"
    time.sleep(0.5)
    fs.api(f"uuid_send_dtmf {b_leg} 7")
    time.sleep(0.5)
    fs.api(f"uuid_hold {uuid}")
    time.sleep(0.5)
    fs.api(f"uuid_hold {uuid}")
    time.sleep(1)
    st = status(fs, uuid)
    assert st["dtmf_suppressed"] == 1 and st["paused"] is False
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    events = [e["event"] for e in conn["events"]]
    assert events[:2] == ["pause", "resume"], events
    assert [e for e in events if e in ("hold", "unhold")] == ["hold"], events
    assert "dtmf" in events, events
    dtmf = [e for e in conn["events"] if e["event"] == "dtmf"]
    assert [e["digit"] for e in dtmf] == ["7"]



CALLER_TONE = OUT / "tone440.wav"


@pytest.fixture(scope="session")
def sofia(fs):
    """mod_sofia with the two loopback profiles of sofia.conf.xml, loaded once for the SIP tests."""
    return load_sofia(fs)


def load_sofia(fs, timeout=30):
    write_tone(CALLER_TONE, 440, 120)
    if fs.api("module_exists mod_sofia") != "true":
        assert fs.api("load mod_sofia").startswith("+OK")
    def running():
        lines = fs.api("sofia status").splitlines()
        return all(any(p in line and "RUNNING" in line for line in lines) for p in ("caller", "callee"))
    wait_for(running, timeout, what=f"sofia profiles: {fs.api('sofia status')}")
    return fs


def channel_rows(fs):
    reply = fs.api("show channels as json")
    return json.loads(reply).get("rows", []) if reply.startswith("{") else []


def callstate(fs, uuid):
    return next((r["callstate"] for r in channel_rows(fs) if r["uuid"] == uuid), None)


def callee_leg(fs, dest):
    def find():
        return next((r["uuid"] for r in channel_rows(fs) if r.get("dest") == dest and r.get("direction") == "inbound"),
                    None)
    return wait_for(find, what=f"the callee leg of {dest}")


def sip_call(fs, kind="sip", codec="PCMU"):
    """A SIP call from the caller profile to the callee profile, over loopback. Returns the caller and callee
    uuids. As in call(), the callee leg reads 440 Hz (caller, left) and plays 1 kHz (agent, right). A ring-*
    call is never answered, so it is placed in the background."""
    a = str(uuidlib.uuid4())
    dest = f"{kind}-{a[:8]}"
    cmd = (f"originate {{origination_uuid={a},origination_caller_id_number=1001,absolute_codec_string={codec}}}"
           f"sofia/caller/{dest}@127.0.0.1:5080 &playback({CALLER_TONE})")
    reply = fs.api(("bgapi " if kind == "ring" else "") + cmd)
    assert reply.startswith("+OK"), reply
    return a, callee_leg(fs, dest)


def test_sip_tone_call(sofia, ev):
    """test_tone_call over a real SIP call: SIP signalling and RTP through mod_sofia, PCMU on the wire. Length
    within 100 ms, nothing dropped, no hole, 440 Hz left and 1 kHz right, and the start carries the SIP
    Call-ID and the caller's number."""
    rx = receiver("sip-tone")
    a, b = sip_call(sofia)
    call_id = sofia.api(f"uuid_getvar {b} sip_call_id")
    began = time.monotonic()
    assert start(sofia, b, wss(rx.port)) == "+OK"
    ev.wait("connect", b)
    time.sleep(10)
    st = status(sofia, b)
    assert st["state"] == "connected" and st["frames_dropped"] == 0
    hangup(sofia, a)
    ended = time.monotonic()
    assert json.loads(ev.wait("stopped", b)[0]["_body"])["reason"] == "hangup"
    conn, = clean(rx.stop())
    assert conn["start"]["sip_call_id"] == call_id and call_id and conn["start"]["caller"] == "1001"
    assert conn["stop"]["frames_dropped"] == 0 and conn["holes"] == 0 and conn["close_code"] == 1000
    received = conn["audio_bytes"] / (16000 * 2 * 2)
    assert abs(received - (ended - began)) <= 0.1, (received, ended - began)
    rate, (left, right) = channels(conn["wav"])
    assert abs(peak(left, rate) - 440) <= 10 and abs(peak(right, rate) - 1000) <= 10


def test_sip_hold_unhold(sofia, ev):
    """The caller puts a SIP call on hold and takes it off (re-INVITE sendonly, then sendrecv). The tapped
    callee leg sends hold, then unhold, once each, and audio flows after the unhold."""
    rx = receiver("sip-hold")
    a, b = sip_call(sofia)
    assert start(sofia, b, wss(rx.port)) == "+OK"
    ev.wait("connect", b)
    time.sleep(1)
    assert sofia.api(f"uuid_hold {a}").startswith("+OK")
    time.sleep(1.5)
    assert sofia.api(f"uuid_hold off {a}").startswith("+OK")
    time.sleep(3)
    hangup(sofia, a)
    ev.wait("stopped", b)
    conn, = clean(rx.stop())
    held = [e for e in conn["events"] if e["event"] in ("hold", "unhold")]
    assert [e["event"] for e in held] == ["hold", "unhold"], conn["events"]
    assert held[0]["ts_ms"] <= held[1]["ts_ms"]
    rate, (left, _) = channels(conn["wav"])
    tail = left[-2 * rate:]  # the last two seconds, after the unhold
    assert abs(peak(tail, rate) - 440) <= 10


def test_sip_codec_and_ptime_change(sofia, ev):
    """Mid-call re-INVITEs change the callee leg's ptime (PCMU 20 ms to 30 ms), then its codec and rate
    (L16 at 16 kHz). The tap stays connected with no hole and no format error, and the tones stay where
    they were."""
    rx = receiver("sip-reneg")
    a, b = sip_call(sofia)
    errors = stats(sofia)["format_errors"]
    assert start(sofia, b, wss(rx.port)) == "+OK"
    ev.wait("connect", b)
    time.sleep(2)
    for codec, logged in (("PCMU@30i", "PCMU/8000 30 ms"), ("L16@16000h@20i", "L16/16000 20 ms")):
        before = len(ev.log_text())
        assert sofia.api(f"uuid_media_reneg {a} ={codec}").startswith("+OK")
        wait_for(lambda: re.search(rf"Set Codec sofia/callee/\S+ {logged}", ev.log_text()[before:]),
                 what=f"callee on {codec}")
        time.sleep(3)
    st = status(sofia, b)
    assert st["state"] == "connected" and st["reconnects"] == 0
    hangup(sofia, a)
    ev.wait("stopped", b)
    conn, = clean(rx.stop())
    assert conn["holes"] == 0 and stats(sofia)["format_errors"] == errors
    rate, (left, right) = channels(conn["wav"])
    tail = slice(-2 * rate, None)  # on L16 at 16 kHz
    assert abs(peak(left[tail], rate) - 440) <= 10 and abs(peak(right[tail], rate) - 1000) <= 10


def test_sip_start_before_answer(sofia, ev):
    """A start on a SIP leg that is still ringing: FreeSWITCH pre-answers it to attach the bug (183 with
    SDP, early media), and never answers it. The tap connects at once, and streams the call once answered."""
    rx = receiver("sip-ring")
    a, b = sip_call(sofia, kind="ring")
    wait_for(lambda: callstate(sofia, b) == "RINGING", what="the callee ringing")
    assert start(sofia, b, wss(rx.port)) == "+OK"
    ev.wait("connect", b)
    # pre-answered, not answered (src/switch_core_media_bug.c switch_core_media_bug_add)
    wait_for(lambda: callstate(sofia, b) == "EARLY", what="the callee pre-answered")
    time.sleep(1)
    assert sofia.api(f"uuid_answer {b}").startswith("+OK")
    wait_for(lambda: callstate(sofia, b) == "ACTIVE", what="the callee answered")
    time.sleep(3)
    assert status(sofia, b)["state"] == "connected"
    hangup(sofia, a)
    ev.wait("stopped", b)
    conn, = clean(rx.stop())
    assert conn["start"]["call_uuid"] == b and conn["holes"] == 0
    rate, (left, _) = channels(conn["wav"])
    assert abs(peak(left[-2 * rate:], rate) - 440) <= 10  # the caller's playback starts at answer


def test_pause_survives_reconnect(fs, ev):
    """Paused, then the connection dies: the new connection repeats pause right after start."""
    rx = receiver("pause-reconnect", "--no-pong-after", "0")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(1)
    assert fs.api(f"audio_tap {uuid} pause") == "+OK"
    ev.wait("reconnect", uuid, timeout=15)
    time.sleep(1)
    assert fs.api(f"audio_tap {uuid} resume") == "+OK"
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    first, second = clean(rx.stop())
    assert [e["event"] for e in second["events"]][:2] == ["pause", "resume"]
    assert second["frames"] > 0 and second["gap_flags"] >= 1


def test_no_subprotocol_refused(fs, ev):
    """A server that selects no subprotocol is refused (libwebsockets alone would accept it)."""
    server = odd("noproto")
    uuid = call(fs)
    assert start(fs, uuid, wss(server.port)) == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    assert "subprotocol" in reason, reason
    hangup(fs, uuid)
    assert server.stop()["received"] == 0


def test_hostile_server(fs, ev):
    """Unknown, binary, oversized, broken and fragmented server messages: counted, evented or ignored;
    a stop with a non-string reason is invalid and does not stop the tap."""
    server = odd("hostile")
    uuid = call(fs)
    assert start(fs, uuid, wss(server.port)) == "+OK"
    wait_for(lambda: status(fs, uuid)["server_messages"] >= 2, what="server messages")
    time.sleep(1)
    st = status(fs, uuid)
    assert st["state"] == "connected" and st["binary_rejected"] == 1 and st["invalid_server_messages"] == 3, st
    bodies = [json.loads(e["_body"]) for e in ev.matching("server_message", uuid)]
    assert {"type": "transcript", "text": "hello"} in bodies and {"type": "fragmented"} in bodies
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    server.stop()


def test_server_message_flood(fs, ev):
    """A receiver sending many messages at once: server_message events are capped per tap, drops counted."""
    server = odd("flood")
    uuid = call(fs)
    assert start(fs, uuid, wss(server.port)) == "+OK"
    wait_for(lambda: status(fs, uuid)["server_messages"] == 100, what="all messages read")
    time.sleep(1)
    st = status(fs, uuid)
    events = ev.matching("server_message", uuid)
    assert len(events) <= 20 and st["server_events_dropped"] == 100 - len(events), (len(events), st)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    server.stop()


def test_stop_with_receiver_not_reading(fs, ev):
    """stop while the receiver reads nothing and the socket is full: the tap still ends, in bounded time.
    The ping timeout is long here, so only the drain's own deadline can end it."""
    assert configure(fs, ping_interval_s=5, ping_timeout_s=60) == "+OK"
    stall = receiver("stall-stop", "--stall-after", "5")
    uuid = call(fs)
    assert start(fs, uuid, wss(stall.port)) == "+OK"
    stall.wait_line("FAULT stall")
    # half a second backed up in the ring: the socket takes nothing more
    wait_for(lambda: status(fs, uuid)["buffered_frames"] > 25, 20, what="a full socket")
    assert fs.api(f"audio_tap {uuid} stop") == "+OK"
    stopped = time.monotonic()
    ev.wait("stopped", uuid, timeout=15)
    assert time.monotonic() - stopped < 8  # drain 2 s + close 2 s
    assert exists(fs, uuid)
    no_taps(fs)
    hangup(fs, uuid)
    stall.stop()


def test_pause_flicker(fs, ev):
    """Many pause/resume pairs back to back while audio flows: no paused audio ever reaches the receiver."""
    rx = receiver("flicker")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    for _ in range(40):
        assert fs.api(f"audio_tap {uuid} pause") == "+OK"
        assert fs.api(f"audio_tap {uuid} resume") == "+OK"
        time.sleep(0.05)
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    assert conn["event_count"] == 80


def test_api_arguments_reach_api_events(fs, ev):
    """FreeSWITCH puts every api command and its arguments in an API event: a token passed in start options
    is visible to event socket listeners (documented); one from the config is not."""
    secret = "opt-" + TOKEN
    seen = len(ev.events)
    token_file = OUT / "api-token"
    token_file.write_text(TOKEN)
    rx = receiver("api-events", "--token-file", str(token_file))
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port), {"auth": {"bearer": secret}}) == "+OK"
    wait_for(lambda: any(secret in json.dumps(e) for e in ev.api_events()), what="the API event")
    hangup(fs, uuid)
    assert configure(fs, auth_bearer=TOKEN, default_url=wss(rx.port)) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    rx.stop()
    leaked = [e for e in ev.events[seen:] if TOKEN in json.dumps(e).replace(secret, "")]
    assert not leaked, leaked[:1]
    assert TOKEN not in ev.log_text().replace(secret, "")


def test_soak(fs, ev):
    """Start/stop and reconnect cycles: FreeSWITCH's resident memory stays flat (IT_SOAK cycles)."""
    cycles = int(os.environ.get("IT_SOAK", "0"))
    if not cycles:
        pytest.skip("IT_SOAK not set")
    rx = receiver("soak", "--drop-after", "10", "--fault-connections", "0")

    def rss():
        return int(re.search(r"VmRSS:\s+(\d+)", Path("/proc/1/status").read_text()).group(1))

    def cycle(n):
        for _ in range(n):
            uuid = call(fs)
            assert start(fs, uuid, wss(rx.port)) == "+OK"
            ev.wait("connect", uuid)
            time.sleep(0.5)  # a drop and a reconnect or two
            assert fs.api(f"audio_tap {uuid} stop") == "+OK"
            hangup(fs, uuid)
            ev.wait("stopped", uuid)
        no_taps(fs)

    cycle(20)  # warm up pools and caches
    before = rss()
    cycle(cycles)
    after = rss()
    print(f"soak: {cycles} cycles, VmRSS {before} kB -> {after} kB")
    rx.stop()
    assert after - before < 8 * 1024, (before, after)


def test_record_session_coexists(fs, ev):
    """record_session and a tap on the same channel: both complete."""
    rx = receiver("record")
    uuid = call(fs)
    rec = OUT / f"rec-{uuid}.wav"
    assert fs.api(f"uuid_record {uuid} start {rec}").startswith("+OK")
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    time.sleep(4)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    wait_for(lambda: rec.exists() and rec.stat().st_size > 0, what="recording")
    with wave.open(str(rec)) as w:
        assert w.getnframes() / w.getframerate() >= 3.5
    assert conn["frames"] >= 175



def test_hangup_in_every_state(fs, ev):
    """Hang up while connecting, reconnecting, connected, paused and stopping: every tap is freed."""
    # a long ping timeout, so the stalled receiver is still connected when the stop comes
    assert configure(fs, ping_interval_s=5, ping_timeout_s=60) == "+OK"
    silent = odd("silent")
    stall = receiver("stall", "--stall-after", "5")
    fine = receiver("states")
    plan = {
        "connecting": (wss(silent.port), None),
        "reconnecting": (wss(1), None),  # nothing listens on port 1
        "connected": (wss(fine.port), None),
        "paused": (wss(fine.port), "pause"),
        "stopping": (wss(stall.port), "stop"),
    }
    for state, (url, action) in plan.items():
        uuid = call(fs)
        assert start(fs, uuid, url) == "+OK"
        if state in ("connected", "paused", "stopping"):
            ev.wait("connect", uuid)
        if action == "pause":
            assert fs.api(f"audio_tap {uuid} pause") == "+OK"
        if action == "stop":
            stall.wait_line("FAULT stall")
            # the socket is full once frames back up in the tap's ring
            wait_for(lambda: status(fs, uuid)["buffered_frames"] > 25, 20, what="a full socket")
            assert fs.api(f"audio_tap {uuid} stop default draining") == "+OK"
        if state == "reconnecting":
            ev.wait("connect_failed", uuid)
        time.sleep(0.5)
        if state != "stopping":
            assert status(fs, uuid)["state"] == state.replace("paused", "connected"), state
        hangup(fs, uuid)
        ev.wait("stopped", uuid)
        no_taps(fs)
    clean(fine.stop())
    clean(stall.stop())
    silent.stop()


def test_repeated_start_stop(fs, ev):
    """Many start/stop cycles on one call: every tap ends cleanly and memory is given back."""
    rx = receiver("cycles")
    uuid = call(fs)
    for i in range(20):
        assert start(fs, uuid, wss(rx.port)) == "+OK"
        ev.wait("connect", uuid, count=i + 1)
        time.sleep(0.1)
        assert fs.api(f"audio_tap {uuid} stop default cycle-{i}") == "+OK"
        ev.wait("stopped", uuid, count=i + 1)
    no_taps(fs)
    hangup(fs, uuid)
    conns = clean(rx.stop())
    assert len(conns) == 20 and all(c["stop"]["reason"].startswith("cycle-") for c in conns)


def test_stop_hangup_race(fs, ev, password):
    """stop and hangup at the same moment, many times: no crash, every tap freed."""
    rx = receiver("race")
    other = esl.Connection(password)
    for _ in range(10):
        uuid = call(fs)
        assert start(fs, uuid, wss(rx.port)) == "+OK"
        ev.wait("connect", uuid)
        t = threading.Thread(target=other.api, args=(f"audio_tap {uuid} stop",))
        t.start()
        hangup(fs, uuid)
        t.join()
        ev.wait("stopped", uuid)
    other.close()
    no_taps(fs)
    clean(rx.stop())


def test_max_taps(fs):
    assert configure(fs, max_taps=2) == "+OK"
    uuid = call(fs)
    assert start(fs, uuid, wss(1), {"name": "a"}) == "+OK"
    assert start(fs, uuid, wss(1), {"name": "b"}) == "+OK"
    assert "max-taps" in start(fs, uuid, wss(1), {"name": "c"})


def test_refused_starts(fs, ev):
    """Bad input is refused whole, with a reason, and starts nothing."""
    uuid = call(fs)
    before = stats(fs)["taps_started"]
    assert "allow-insecure" in start(fs, uuid, "ws://localhost:1/x")
    reply = start(fs, uuid, "wss://user:pw@localhost:1/x")
    assert reply.startswith("-ERR") and "pw" not in reply and "user" not in reply, reply
    assert getvar(fs, uuid, "audio_tap_default_state") == "_undef_"
    assert "user:pw" not in ev.log_text()
    assert all("pw" not in json.dumps(e) for e in ev.events if e.get("Event-Name") != "API" and e.get("Unique-ID") == uuid)
    assert start(fs, uuid, wss(1), {"bogus": 1}).startswith("-ERR")
    assert start(fs, uuid, wss(1), {"headers": {"Host": "x"}}).startswith("-ERR")
    assert fs.api(f"audio_tap {uuid} start {wss(1)} {{not json").startswith("-ERR")
    assert fs.api(f"audio_tap {uuid} stop default bad\x01reason").startswith("-ERR")
    long_host = ".".join(["a" * 60, "b" * 60, "c" * 20])
    assert "127" in start(fs, uuid, f"wss://{long_host}/x")
    assert stats(fs)["taps_started"] == before


def test_insecure_allowed_when_configured(fs, ev):
    assert configure(fs, allow_insecure="true") == "+OK"
    rx = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "insecure"), "--insecure"])
    uuid = call(fs)
    assert start(fs, uuid, f"ws://127.0.0.1:{rx.port}/tap") == "+OK"
    ev.wait("connect", uuid)
    wait_for(lambda: "unencrypted" in ev.log_text(), what="the insecure warning")
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    clean(rx.stop())


@pytest.mark.parametrize("scheme", ["ws", "wss"])
def test_ipv6_receiver(fs, ev, scheme):
    """A receiver on [::1], over ws:// and wss://. The server certificate names IP ::1."""
    if scheme == "ws":
        assert configure(fs, allow_insecure="true") == "+OK"
        rx = Proc([sys.executable, "-B", str(RECEIVER), "--host", "::1", "--port", "0", "--out",
                   str(OUT / "ipv6-ws"), "--insecure"])
    else:
        rx = receiver("ipv6-wss", "--host", "::1")
    url = f"{scheme}://[::1]:{rx.port}/tap"
    uuid = call(fs)
    assert start(fs, uuid, url) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(2)
    assert status(fs, uuid)["url"] == url
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    assert conn["start"]["call_uuid"] == uuid and conn["frames"] > 50


@pytest.mark.parametrize("cert,ca,why", [
    ("v4-only", "ca.crt", "X509_V_ERR = 64"),   # signed by the trusted CA, names 127.0.0.1 but not ::1
    ("wrong-host", "ca.crt", "X509_V_ERR = 64"),  # signed by the trusted CA, names another host
    ("server", "wrong-ca.crt", "cert"),         # names ::1, but the configured CA did not sign it
    ("bracket", "ca.crt", "X509_V_ERR = 64"),   # signed by the trusted CA for "[", the name lws checks
])
def test_ipv6_wss_refused(fs, ev, cert, ca, why):
    """wss:// to [::1] still refuses a certificate that does not name ::1, or that no trusted CA signed. A name
    mismatch reports X509_V_ERR 64, IP address mismatch."""
    assert configure(fs, ssl_cacert_file=PKI / ca) == "+OK"
    rx = Proc([sys.executable, "-B", str(RECEIVER), "--host", "::1", "--port", "0", "--out",
               str(OUT / f"ipv6-bad-{cert}"), "--cert", str(PKI / f"{cert}.crt"), "--key", str(PKI / f"{cert}.key")])
    uuid = call(fs)
    assert start(fs, uuid, f"wss://[::1]:{rx.port}/tap") == "+OK"
    reason = json.loads(ev.wait("connect_failed", uuid)[0]["_body"])["reason"]
    assert why in reason, reason
    time.sleep(1)
    assert not ev.matching("connect", uuid)
    hangup(fs, uuid)
    assert all(c["start"] is None for c in rx.stop()["connections"])


def test_bad_config_refused_on_reload(fs, ev):
    """A bad config fails reload loudly and leaves the running one in place."""
    for bad in ({"tls_verify": "false"}, {"ping_timeout_s": "1"}, {"buffer_seconds": "x"},
                {"ssl_cacert_file": "/it/nonexistent.pem"}):
        assert configure(fs, **bad).startswith("-ERR"), bad
    CONF.write_text(CONF.read_text().replace("</settings>", '<param name="service-threads" value="2"/></settings>'))
    fs.api("reloadxml")
    assert "unknown parameter" in fs.api("audio_tap reload")
    rx = receiver("after-bad-config")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    clean(rx.stop())


def test_reload_tls_while_reconnecting(fs, ev):
    """Eight taps whose receiver drops every connection after 1 s, while ten reloads swap ssl-cacert-file
    between a wrong CA and the right one. Reconnects made under the wrong CA fail on the certificate. After
    the last reload, every tap connects again, and nothing else breaks."""
    rx = receiver("reload-churn", "--drop-after", "50", "--fault-connections", "0")
    uuid = call(fs)
    names = [f"r{i}" for i in range(8)]
    for name in names:
        assert start(fs, uuid, wss(rx.port), {"name": name}) == "+OK"
    for name in names:
        ev.wait("connect", uuid, tap=name)
    for i in range(10):
        assert configure(fs, ssl_cacert_file=PKI / ("ca.crt" if i % 2 else "wrong-ca.crt")) == "+OK"
        time.sleep(0.7)
    done = {name: len(ev.matching("reconnect", uuid, tap=name)) for name in names}
    for name in names:
        ev.wait("reconnect", uuid, tap=name, count=done[name] + 1)
    reasons = [json.loads(e["_body"])["reason"] for e in ev.matching("connect_failed", uuid)]
    assert any("cert" in r or "tls" in r for r in reasons), reasons
    assert all(status(fs, uuid, name)["state"] in ("connected", "reconnecting") for name in names)
    hangup(fs, uuid)
    ev.wait("stopped", uuid, count=8)
    no_taps(fs)
    clean(rx.stop())


class FakeDns:
    """DNS on 127.0.0.1:53 for the FreeSWITCH container (mk/module.mk IT_RESOLV). An A query for one of `names`
    gets 127.0.0.1, an AAAA query for one gets no record, and any other query is swallowed: that lookup hangs
    for the resolver's timeout (3 s, two tries). Closed, queries fail at once. With `delay`, answers go out that
    many seconds late."""

    def __init__(self, names=(), delay=0):
        self.names = {n.lower() for n in names}
        self.delay = delay
        self.answered = 0
        self.queries = []  # (name, type)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 53))
        self.sock.settimeout(0.1)
        self.running = True
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        while self.running:
            try:
                data, peer = self.sock.recvfrom(512)
            except TimeoutError:
                continue
            labels, i = [], 12
            while data[i]:
                labels.append(data[i + 1:i + 1 + data[i]].decode().lower())
                i += 1 + data[i]
            qtype, end = int.from_bytes(data[i + 1:i + 3], "big"), i + 5
            name = ".".join(labels)
            self.queries.append((name, qtype))
            if name not in self.names:
                continue
            answer = (b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x00\x00\x04\x7f\x00\x00\x01" if qtype == 1 else b"")
            head = data[:2] + b"\x81\x80\x00\x01" + (b"\x00\x01" if answer else b"\x00\x00") + b"\x00\x00\x00\x00"
            reply = head + data[12:end] + answer
            if self.delay:
                threading.Timer(self.delay, self._send, (reply, peer)).start()
            else:
                self._send(reply, peer)

    def _send(self, reply, peer):
        try:
            self.sock.sendto(reply, peer)
            self.answered += 1
        except OSError:
            pass

    def lookups(self, name):
        return sum(1 for n, t in self.queries if n == name and t == 1)

    def close(self):
        self.running = False
        self.thread.join()
        self.sock.close()


def test_dns_hang_spares_the_service_thread(fs, ev):
    """A tap whose host name never resolves does not hold up the service thread: a reload answers at once, and a
    new tap connects at once. unload -f while that lookup hangs finishes, and the module loads again."""
    rx = receiver("dns-hang")
    dns = FakeDns()
    try:
        stuck = call(fs)
        assert start(fs, stuck, "wss://hang.test/tap") == "+OK"
        wait_for(lambda: dns.lookups("hang.test"), what="a DNS query")
        began = time.monotonic()
        assert configure(fs, ssl_cacert_file=PKI / "ca.crt") == "+OK"
        uuid = call(fs)
        assert start(fs, uuid, wss(rx.port)) == "+OK"
        ev.wait("connect", uuid)
        assert time.monotonic() - began < 2, time.monotonic() - began
        assert status(fs, stuck)["state"] in ("connecting", "reconnecting")
        hangup(fs, uuid)
        ev.wait("stopped", uuid)
        uuid = call(fs)
        assert start(fs, uuid, "wss://hang.test/tap", {"name": "unload"}) == "+OK"
        began = time.monotonic()
        assert fs.api("unload -f mod_audio_tap").startswith("+OK")
        print(f"unload took {time.monotonic() - began:.1f} s")
        assert fs.api("load mod_audio_tap").startswith("+OK")
    finally:
        dns.close()
    hangup(fs, stuck)
    clean(rx.stop())


def test_dns_lookup_times_out(fs, ev):
    """More hung names than resolver threads. Each tap gives up its lookup after connect-timeout-ms (1 s here) and
    retries later, so none waits on the resolver's own timeout. An address tap connects at once, and a tap to a
    name that resolves connects once a resolver thread is free again."""
    assert configure(fs, connect_timeout_ms=1000) == "+OK"
    dns = FakeDns(["rx.test"])
    good = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "dns-healthy"),
                 "--cert", str(PKI / "rx-test.crt"), "--key", str(PKI / "rx-test.key")])
    rx = receiver("dns-ip")
    try:
        uuid = call(fs)
        began = time.monotonic()
        for i in range(5):
            assert start(fs, uuid, f"wss://hang{i}.test/tap", {"name": f"hang{i}"}) == "+OK"
        wait_for(lambda: sum(dns.lookups(f"hang{i}.test") > 0 for i in range(5)) >= 4, what="4 hung lookups")
        assert start(fs, uuid, f"wss://rx.test:{good.port}/tap", {"name": "healthy"}) == "+OK"
        assert start(fs, uuid, f"wss://127.0.0.1:{rx.port}/tap", {"name": "ip"}) == "+OK"
        ev.wait("connect", uuid, tap="ip", timeout=3)
        for i in range(5):
            reason = json.loads(ev.wait("connect_failed", uuid, tap=f"hang{i}", timeout=4)[0]["_body"])["reason"]
            assert reason == "dns timeout", reason
        assert time.monotonic() - began < 4.5
        ev.wait("connect", uuid, tap="healthy", timeout=30)
        hangup(fs, uuid)
        ev.wait("stopped", uuid, count=7)
    finally:
        dns.close()
    no_taps(fs)
    clean(good.stop())
    clean(rx.stop())


def test_dns_answer_after_tap_freed(fs, ev):
    """A tap stopped while its lookup runs is freed at once; the answer that comes later is dropped. Nothing
    breaks, and the next tap works. (make valgrind runs the same path under memcheck: valgrind_run.py.)"""
    rx = receiver("dns-late")
    dns = FakeDns(["late.test"], delay=2)
    try:
        uuid = call(fs)
        assert start(fs, uuid, "wss://late.test/tap") == "+OK"
        wait_for(lambda: dns.lookups("late.test"), what="a DNS query")
        assert status(fs, uuid)["state"] == "connecting"
        assert fs.api(f"audio_tap {uuid} stop") == "+OK"
        ev.wait("stopped", uuid)
        no_taps(fs, timeout=1.5)  # freed before the answer
        assert not dns.answered
        wait_for(lambda: dns.answered, what="the late answer")
        time.sleep(0.5)
        assert stats(fs)["active_taps"] == 0
        assert start(fs, uuid, wss(rx.port), {"name": "after"}) == "+OK"
        ev.wait("connect", uuid, tap="after")
        hangup(fs, uuid)
        ev.wait("stopped", uuid, tap="after")
    finally:
        dns.close()
    clean(rx.stop())


def test_dns_name_verified_and_resolved_again(fs, ev):
    """A host name from DNS: the certificate is checked against the name, not the address it resolved to, and
    every reconnect looks the name up again. A certificate for the address alone is refused."""
    dns = FakeDns(["rx.test"])
    good = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "dns-name"),
                 "--cert", str(PKI / "rx-test.crt"), "--key", str(PKI / "rx-test.key"), "--drop-after", "50"])
    bad = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(OUT / "dns-ip-cert"),
                "--cert", str(PKI / "v4-only.crt"), "--key", str(PKI / "v4-only.key")])
    try:
        uuid = call(fs)
        assert start(fs, uuid, f"wss://rx.test:{good.port}/tap") == "+OK"
        ev.wait("reconnect", uuid)
        assert dns.lookups("rx.test") >= 2, dns.queries
        assert start(fs, uuid, f"wss://rx.test:{bad.port}/tap", {"name": "ipcert"}) == "+OK"
        reason = json.loads(ev.wait("connect_failed", uuid, tap="ipcert")[0]["_body"])["reason"]
        assert "tls=hostname" in reason, reason
        hangup(fs, uuid)
        ev.wait("stopped", uuid, count=2)
    finally:
        dns.close()
    clean(good.stop())
    assert all(c["start"] is None for c in bad.stop()["connections"])


@pytest.mark.parametrize("old", ["tls-ca-file", "tls-client-cert", "tls-client-key"])
def test_old_tls_names_refused(fs, old):
    """The params renamed to ssl-* are unknown now: reload fails and names the old param."""
    reply = configure(fs, **{old: PKI / "ca.crt"})
    assert reply.startswith("-ERR") and f'unknown parameter "{old}"' in reply, reply


def test_unload_with_active_taps(fs, ev):
    """unload is refused while taps run; unload -f stops them cleanly and the call goes on; load again."""
    rx = receiver("unload")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(1)
    reply = fs.api("unload mod_audio_tap")
    assert reply.startswith("-ERR") and "in use" in reply.lower(), reply
    assert fs.api("unload -f mod_audio_tap").startswith("+OK")
    assert fs.api("module_exists mod_audio_tap") == "false"
    assert exists(fs, uuid)
    assert words(ev.wait("stopped", uuid)[0]) == ("shutdown", "stopped")
    assert getvar(fs, uuid, "audio_tap_default_stop_reason") == "shutdown"
    assert fs.api("load mod_audio_tap").startswith("+OK")
    assert start(fs, uuid, wss(rx.port), {"name": "again"}) == "+OK"
    time.sleep(1)
    hangup(fs, uuid)
    conns = clean(rx.stop())
    assert conns[0]["stop"]["reason"] == "shutdown"
    assert conns[1]["start"]["tap"] == "again"


def test_stats(fs):
    s = stats(fs)
    for key in ("active_taps", "taps_started", "frames_sent", "frames_dropped", "bytes_sent", "reconnects",
                "connect_failures", "ping_timeouts", "server_stops", "invalid_server_messages", "binary_rejected",
                "format_errors", "media_calls", "media_us_total", "media_us_max"):
        assert isinstance(s[key], (int, float)), key


def test_probe_media_callback(fs, ev):
    """Test builds with the timing probe only: 50 tapped calls, then 50 calls with a do-nothing bug."""
    if "probe" not in stats(fs):
        pytest.skip("not a probe build (make probe)")
    count, seconds = int(os.environ.get("IT_CONCURRENT", "50")), 20
    rx = receiver("probe")
    uuids = [call(fs) for _ in range(count)]
    for uuid in uuids:
        assert start(fs, uuid, wss(rx.port)) == "+OK"
    time.sleep(seconds)
    tapped = stats(fs)["probe"]["tap"]
    for uuid in uuids:
        hangup(fs, uuid)
    no_taps(fs)
    clean(rx.stop())
    uuids = [call(fs) for _ in range(count)]
    for uuid in uuids:
        assert fs.api(f"audio_tap {uuid} probe_control") == "+OK"
    time.sleep(seconds)
    control = stats(fs)["probe"]["control"]
    for uuid in uuids:
        hangup(fs, uuid)
    print("probe tap", json.dumps(tapped))
    print("probe control", json.dumps(control))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


@pytest.mark.parametrize("verbs,expected", [(("pause", "resume"), []), (("pause",), ["pause"])])
def test_pause_before_first_connect(fs, ev, verbs, expected):
    """The first connection hears of a pause only if the tap is still paused: never a lone resume."""
    port = free_port()
    uuid = call(fs)
    assert start(fs, uuid, wss(port)) == "+OK"
    for verb in verbs:
        assert fs.api(f"audio_tap {uuid} {verb}") == "+OK"
    rx = receiver(f"early-{len(verbs)}", port=port)
    ev.wait("connect", uuid)
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    conn, = clean(rx.stop())
    assert [e["event"] for e in conn["events"]] == expected


def test_unhold_of_a_dropped_hold(sofia, ev):
    """A hold dropped because the event queue is full is not followed by its unhold."""
    port = free_port()
    a, b = sip_call(sofia)
    assert start(sofia, b, wss(port)) == "+OK"
    sofia.api(f"uuid_send_dtmf {a} {'1' * 80}@100")
    wait_for(lambda: status(sofia, b)["events_dropped"] > 0, 40, what="a full event queue")
    assert sofia.api(f"uuid_hold {a}").startswith("+OK")
    time.sleep(1.5)
    rx = receiver("hold-dropped", port=port)
    ev.wait("connect", b)
    time.sleep(1)
    assert sofia.api(f"uuid_hold off {a}").startswith("+OK")
    time.sleep(1.5)
    hangup(sofia, a)
    ev.wait("stopped", b)
    conn, = clean(rx.stop())
    assert [e["event"] for e in conn["events"] if e["event"] in ("hold", "unhold")] == []


def test_drain_outlasts_the_ping_timeout(fs, ev):
    """Stopped just before the pong would be overdue, with a receiver that reads nothing: the drain still
    gets its own deadline, because no pings are sent while draining."""
    assert configure(fs, ping_interval_s=9, ping_timeout_s=10, allow_insecure="true") == "+OK"
    out = OUT / "drain-ping"
    out.mkdir(parents=True, exist_ok=True)
    rx = Proc([sys.executable, "-B", str(RECEIVER), "--port", "0", "--out", str(out), "--insecure", "--stall-after", "10"])
    uuid = call(fs)
    assert start(fs, uuid, f"ws://localhost:{rx.port}/tap", {"rate": 48000, "mix": "stereo"}) == "+OK"
    ev.wait("connect", uuid)
    time.sleep(8.5)
    began = time.monotonic()
    assert fs.api(f"audio_tap {uuid} stop") == "+OK"
    ev.wait("stopped", uuid)
    assert time.monotonic() - began > 3
    rx.kill()


def test_ended_early_pause_not_announced_on_reconnect(fs, ev):
    """A pause that ended before the first connection is not announced after a reconnect either."""
    port = free_port()
    uuid = call(fs)
    assert start(fs, uuid, wss(port)) == "+OK"
    for verb in ("pause", "resume"):
        assert fs.api(f"audio_tap {uuid} {verb}") == "+OK"
    rx = receiver("early-reconnect", "--drop-after", "50", port=port)
    ev.wait("reconnect", uuid, timeout=20)
    time.sleep(1)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    first, second = clean(rx.stop())
    assert [e["event"] for e in second["events"]] == []


def test_server_message_total_cap(fs, ev):
    """Many taps at once: server_message events are also capped across the module, drops counted."""
    server = odd("burst", "--taps", "30")
    uuid = call(fs)
    before = stats(fs)
    for i in range(30):
        assert start(fs, uuid, wss(server.port), {"name": f"burst{i}"}) == "+OK"
    wait_for(lambda: stats(fs)["server_messages"] - before["server_messages"] == 600, 30, what="all messages read")
    time.sleep(1)
    dropped = stats(fs)["server_events_dropped"] - before["server_events_dropped"]
    assert (len(ev.matching("server_message", uuid)), dropped) == (500, 100)
    hangup(fs, uuid)
    no_taps(fs)
    server.stop()


def test_half_message_not_kept_across_reconnect(fs, ev):
    """A connection lost inside a message: the next connection's first message is read on its own."""
    server = odd("half")
    uuid = call(fs)
    assert start(fs, uuid, wss(server.port)) == "+OK"
    ev.wait("stopped", uuid)
    hangup(fs, uuid)
    server.stop()


def test_long_call_uuid(fs, ev):
    """A call UUID longer than 36 characters is kept whole: events match it and the API takes it."""
    rx = receiver("long-uuid")
    uuid = "long-" + "0123456789" * 20
    assert fs.api(f"originate {{origination_uuid={uuid}}}loopback/tone440/it &playback({AGENT_TONE})").startswith("+OK")
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    for verb in ("pause", "resume", "stop"):
        assert fs.api(f"audio_tap {uuid} {verb}") == "+OK"
    ev.wait("stopped", uuid)
    hangup(fs, uuid)
    clean(rx.stop())


def test_dead_service_thread_refuses_starts(fs, ev):
    """If lws_service fails (forced by lws_fail.c), new starts are refused and status still answers;
    unload and load recovers."""
    rx = receiver("dead-thread")
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port), {"name": "a"}) == "+OK"
    ev.wait("connect", uuid)
    flag = OUT / "fail-service"
    before = len(ev.log_text())
    try:
        flag.touch()
        wait_for(lambda: "lws_service failed" in ev.log_text()[before:], what="the service thread to fail")
        flag.unlink()
        reply = start(fs, uuid, wss(rx.port), {"name": "b"})
        assert reply.startswith("-ERR") and "network thread failed" in reply, reply
        assert isinstance(status(fs, uuid, "a"), dict)
        assert stats(fs)["network_thread_dead"] is True
        began = time.monotonic()
        reply = fs.api("audio_tap reload")
        assert reply.startswith("-ERR") and "network thread failed" in reply, reply
        assert time.monotonic() - began < 2, "reload waited on the dead thread"
    finally:
        # the dead thread frees no tap: reload, or every later test fails
        flag.unlink(missing_ok=True)
        assert fs.api("reload mod_audio_tap").startswith("+OK")
    hangup(fs, uuid)
    assert stats(fs)["network_thread_dead"] is False
    uuid = call(fs)
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    rx.kill()


def test_bug_add_fails(fs, ev):
    """A start whose media bug cannot be added (forced by bug_add_fail.c, 500 ms late) is refused: the receiver
    never sees the tap, no tap event fires, and the tap is freed."""
    rx = receiver("bug-add-fails")
    uuid = call(fs)
    flag = OUT / "fail-bug-add"
    try:
        flag.touch()
        reply = start(fs, uuid, wss(rx.port))
    finally:
        flag.unlink(missing_ok=True)
    assert reply == "-ERR cannot attach the media bug", reply
    # Written by the service thread, shortly after the -ERR.
    wait_for(lambda: getvar(fs, uuid, "audio_tap_default_state") == "failed", 2, what="the failed state")
    assert getvar(fs, uuid, "audio_tap_default_stop_reason") == "error"
    wait_for(lambda: stats(fs)["active_taps"] == 0, what="the refused tap freed")
    time.sleep(1)
    assert [n for n in ("connect", "connect_failed", "disconnect", "stopped") if ev.matching(n, uuid)] == []
    assert start(fs, uuid, wss(rx.port)) == "+OK"
    ev.wait("connect", uuid)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    assert len(clean(rx.stop())) == 1


def test_blocked_events_do_not_stall_audio(fs, ev):
    """FreeSWITCH is slow to take events (event_slow.c holds a connect event 3 s, as a full event queue would):
    the tap keeps sending frames meanwhile, and the event arrives late."""
    rx = receiver("event-stall")
    uuid = call(fs)
    flag = OUT / "slow-connect-event"
    try:
        flag.touch()
        began = time.monotonic()
        assert start(fs, uuid, wss(rx.port)) == "+OK"
        wait_for(lambda: status(fs, uuid)["frames_sent"] > 0, 2, what="frames sent while the event is held")
        sent = status(fs, uuid)["frames_sent"]
        time.sleep(0.5)
        assert status(fs, uuid)["frames_sent"] > sent and not ev.matching("connect", uuid)
        ev.wait("connect", uuid)
        assert time.monotonic() - began >= 2.5
    finally:
        flag.unlink(missing_ok=True)
    hangup(fs, uuid)
    ev.wait("stopped", uuid)
    rx.stop()


PACED, BURST, AFTER = 10, 60, 10  # test_queued_frames_reach_tap, in 20 ms frames


def ulaw(byte):
    """G.711 mu-law to linear."""
    u = ~byte & 0xFF
    t = (((u & 0x0F) << 3) + 0x84) << ((u & 0x70) >> 4)
    return 0x84 - t if u & 0x80 else t - 0x84


class RtpCallee:
    """Answers one INVITE with PCMU SDP; RTP leaves from the advertised socket."""

    def __init__(self):
        self.sip = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sip.bind(("127.0.0.1", 0))
        self.sip.settimeout(0.2)
        self.rtp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.rtp.bind(("127.0.0.1", 0))
        self.dest = None
        self.done = False
        self.seq = 0
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self):
        while not self.done:
            try:
                data, peer = self.sip.recvfrom(65535)
            except socket.timeout:
                continue
            head, _, body = data.decode().partition("\r\n\r\n")
            lines = head.split("\r\n")
            method = lines[0].split()[0]
            if method not in ("INVITE", "BYE"):
                continue
            keep = [x for x in lines[1:] if x.split(":")[0].lower() in ("via", "from", "to", "call-id", "cseq")]
            keep = [x + ";tag=callee" if x.lower().startswith("to:") and "tag=" not in x else x for x in keep]
            sdp = ""
            if method == "INVITE":
                self.dest = ("127.0.0.1", int(re.search(r"m=audio (\d+)", body).group(1)))
                sdp = ("v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
                       f"m=audio {self.rtp.getsockname()[1]} RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\na=ptime:20\r\n")
                keep += [f"Contact: <sip:x@127.0.0.1:{self.sip.getsockname()[1]}>", "Content-Type: application/sdp"]
            reply = "\r\n".join(["SIP/2.0 200 OK", *keep, f"Content-Length: {len(sdp)}", "", sdp])
            self.sip.sendto(reply.encode(), peer)

    def send(self, frame):
        """One 20 ms packet whose every byte is the frame number. No marker bit: FreeSWITCH flushes on it."""
        self.seq += 1
        self.rtp.sendto(bytes([0x80, 0]) + self.seq.to_bytes(2, "big") + (self.seq * 160).to_bytes(4, "big")
                        + b"tapq" + bytes([frame]) * 160, self.dest)

    def paced(self, frames):
        due = time.monotonic()
        for f in frames:
            self.send(f)
            due += 0.02
            time.sleep(max(0, due - time.monotonic()))

    def close(self):
        self.done = True
        self.thread.join()
        self.sip.close()
        self.rtp.close()


def test_queued_frames_reach_tap(sofia):
    """Inbound frames already queued on a call when a tap starts reach the receiver (signalwire/freeswitch#3248).
    The test is the only RTP source and every frame is filled with its own number. No pause before the burst: the
    timestamps here run on across a pause, and FreeSWITCH may then drop the next packet as already replaced by
    comfort noise (switch_rtp.c read_rtp_packet, last_cng_ts), with or without a tap."""
    rx = receiver("queued")
    for _ in range(5):
        callee = RtpCallee()
        uuid = str(uuidlib.uuid4())
        reply = sofia.api(f"originate {{origination_uuid={uuid},absolute_codec_string=PCMU}}"
                          f"sofia/caller/q@127.0.0.1:{callee.sip.getsockname()[1]} &park()")
        assert reply.startswith("+OK"), reply
        callee.paced(range(1, PACED + 1))
        for f in range(PACED + 1, PACED + BURST + 1):
            callee.send(f)
        assert start(sofia, uuid, wss(rx.port), {"rate": 8000}) == "+OK"
        callee.paced(range(PACED + BURST + 1, PACED + BURST + AFTER + 1))
        time.sleep(BURST * 0.02 + 1.0)  # the backlog drains one frame per 20 ms
        hangup(sofia, uuid)
        wait_for(lambda: not exists(sofia, uuid), what="hangup")
        callee.close()

    conns = clean(rx.stop())
    assert len(conns) == 5
    for conn in conns:
        _, (caller, _agent) = channels(conn["wav"])
        seen = collections.Counter(caller)
        got = [f for f in range(1, PACED + BURST + AFTER + 1) if seen[ulaw(f)] >= 150]
        # The call reads one burst frame per 20 ms until the tap attaches, so a slow start loses the first ones.
        # Without the FreeSWITCH patch the whole burst is flushed and got[0] > PACED + BURST. The margin of 10
        # keeps that apart and still allows a start of about 1 s.
        assert got and got[0] <= PACED + BURST - 10, got
        assert got == list(range(got[0], PACED + BURST + AFTER + 1)), got
