# SPDX-License-Identifier: MPL-2.0
"""Self-check of contrib/audio_tap_exporter.py: the real CLI in a subprocess against a fake event socket."""
import importlib.util
import re
import socket
import subprocess
import sys
import threading
import urllib.request
from pathlib import Path

EXPORTER = Path(__file__).parent.parent / "contrib" / "audio_tap_exporter.py"
PASSWORD = "s3cret-esl-pw"
STATS = (b'{"active_taps":2,"network_thread_dead":true,"frames_sent":7,"media_us_total":9,"media_us_max":4,'
         b'"reconnects":"x","bytes_sent":NaN,"taps_started":false,"new_field":1,"probe":{"n":1}}\n')


def fake_esl(replies):
    """Serves one session per reply: a body for `api audio_tap stats`, or None to refuse the password."""
    server = socket.create_server(("127.0.0.1", 0))

    def run():
        for body in replies:
            conn = server.accept()[0]
            with conn, conn.makefile("rb") as lines:
                conn.sendall(b"Content-Type: auth/request\n\n")
                assert lines.readline() == f"auth {PASSWORD}\n".encode()
                lines.readline()
                verdict = b"-ERR invalid" if body is None else b"+OK accepted"
                conn.sendall(b"Content-Type: command/reply\nReply-Text: " + verdict + b"\n\n")
                if body is not None:
                    assert lines.readline() == b"api audio_tap stats\n"
                    conn.sendall(b"Content-Type: api/response\nContent-Length: %d\n\n%s" % (len(body), body))

    threading.Thread(target=run, daemon=True).start()
    return server


def test_exporter(tmp_path):
    secret = tmp_path / "esl-password"
    secret.write_text(PASSWORD + "\n")
    secret.chmod(0o600)
    replies = [STATS, None, b"-ERR audio_tap Command not found!\n", b"{" + b" " * 70000 + b"}"]
    with fake_esl(replies) as esl:
        proc = subprocess.Popen(
            [sys.executable, str(EXPORTER), "--port", "0", "--esl-port", str(esl.getsockname()[1]),
             "--esl-password-file", str(secret), "--cache-seconds", "0"], stderr=subprocess.PIPE, text=True)
        try:
            url = f"http://127.0.0.1:{int(proc.stderr.readline().split()[1])}/metrics"

            def scrape():
                with urllib.request.urlopen(url, timeout=20) as response:
                    return response.read().decode()

            good = scrape()
            samples = dict(line.split() for line in good.splitlines() if not line.startswith("#"))
            assert samples == {
                "audio_tap_up": "1", "audio_tap_active_taps": "2", "audio_tap_network_thread_dead": "1",
                "audio_tap_frames_sent_total": "7", "audio_tap_media_us_total": "9", "audio_tap_media_us_max": "4"}
            assert "# TYPE audio_tap_frames_sent_total counter\n" in good
            assert "# TYPE audio_tap_active_taps gauge\n" in good
            assert "# HELP audio_tap_media_us_max " in good
            for _ in replies[1:]:
                assert [x for x in scrape().splitlines() if not x.startswith("#")] == ["audio_tap_up 0"]
        finally:
            proc.terminate()
            log = proc.communicate(timeout=10)[1]
    # The reasons show that each case failed as meant, not through a dead fake server.
    for reason in ("refused the password", "audio_tap stats failed", "body too long"):
        assert reason in log
    assert log.count("scrape failed") == 3 and PASSWORD not in log


def test_every_stats_field_is_exported():
    """Fails when stats_json() in the C source and the exporter's FIELDS differ, in either direction or in type."""
    spec = importlib.util.spec_from_file_location("audio_tap_exporter", EXPORTER)
    exporter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(exporter)
    source = (EXPORTER.parent.parent / "mod_audio_tap.c").read_text()
    body = source.split("static char *stats_json(void)")[1].split("cJSON_PrintUnformatted(o)")[0]
    # The probe build's fields are not exported.
    body = re.sub(r"#ifdef TAP_PROBE.*?#endif", "", body, flags=re.S)
    added = re.findall(r'cJSON_Add\w+ToObject\(o,\s*"(\w+)"', body)
    # A field added any other way would not be seen by the pattern above.
    assert len(added) == len(re.findall(r"cJSON_Add", body))
    assert sorted(added) == sorted(exporter.FIELDS)
    gauges = {name for name, (kind, _) in exporter.FIELDS.items() if kind == "gauge"}
    assert gauges == {"active_taps", "connected_taps", "network_thread_dead", "media_us_max"}
    assert {kind for kind, _ in exporter.FIELDS.values()} == {"gauge", "counter"}


def test_password_is_not_taken_from_argv():
    result = subprocess.run([sys.executable, str(EXPORTER), f"--esl-password={PASSWORD}"],
                            capture_output=True, text=True, timeout=10)
    assert result.returncode == 2 and PASSWORD not in result.stdout + result.stderr


def start(*args, tmp_path, mode=0o600):
    secret = tmp_path / "esl-password"
    secret.write_text(PASSWORD + "\n")
    secret.chmod(mode)
    return subprocess.Popen([sys.executable, str(EXPORTER), "--port", "0", "--esl-password-file", str(secret), *args],
                            stderr=subprocess.PIPE, text=True)


def test_non_loopback_esl_host_is_refused_without_the_flag(tmp_path):
    proc = start("--esl-host", "192.0.2.1", tmp_path=tmp_path)
    err = proc.communicate(timeout=10)[1]
    assert proc.returncode == 2 and "--allow-cleartext-esl" in err and PASSWORD not in err


def test_cleartext_flag_warns(tmp_path):
    proc = start("--esl-host", "192.0.2.1", "--allow-cleartext-esl", tmp_path=tmp_path)
    try:
        assert "crosses the network in clear text" in proc.stderr.readline()
        assert proc.stderr.readline().startswith("LISTENING")
    finally:
        proc.terminate()
        proc.communicate(timeout=10)


def test_group_readable_password_file_warns(tmp_path):
    proc = start(tmp_path=tmp_path, mode=0o640)
    try:
        assert "readable by group or others" in proc.stderr.readline()
    finally:
        proc.terminate()
        proc.communicate(timeout=10)


def test_concurrent_scrapes_make_one_esl_login(tmp_path):
    with fake_esl([STATS]) as esl:  # a second login would find no session and fail the scrape
        proc = start("--esl-port", str(esl.getsockname()[1]), tmp_path=tmp_path)
        try:
            url = f"http://127.0.0.1:{int(proc.stderr.readline().split()[1])}/metrics"
            results = []

            def scrape():
                with urllib.request.urlopen(url, timeout=20) as response:
                    results.append(response.read().decode())

            threads = [threading.Thread(target=scrape) for _ in range(8)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            assert len(results) == 8 and all("audio_tap_up 1\n" in r for r in results)
        finally:
            proc.terminate()
            proc.communicate(timeout=10)
