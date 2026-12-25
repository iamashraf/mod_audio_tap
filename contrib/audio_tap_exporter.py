# SPDX-License-Identifier: MPL-2.0
"""Prometheus exporter for mod_audio_tap: `audio_tap stats` over the FreeSWITCH event socket, on each scrape.

/metrics has no authentication. Keep it on loopback or a trusted network.
"""
import argparse
import ipaddress
import json
import logging
import math
import os
import socket
import stat
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PASSWORD_ENV = "AUDIO_TAP_ESL_PASSWORD"
MAX_HEADER = 8192
MAX_BODY = 65536
# Only these fields are exported: stats field -> (type, help). Others, such as a probe build's, are ignored.
FIELDS = {
    "active_taps": ("gauge", "Taps running now."),
    "connected_taps": ("gauge", "Taps whose state is connected."),
    "network_thread_dead": ("gauge", "1 if the network thread failed. Unload and load the module."),
    "taps_started": ("counter", "Taps started."),
    "taps_refused": ("counter", "Tap starts refused."),
    "frames_sent": ("counter", "Audio frames sent."),
    "frames_dropped": ("counter", "Audio frames lost."),
    "bytes_sent": ("counter", "Bytes sent."),
    "reconnects": ("counter", "Reconnects."),
    "disconnects": ("counter", "Open connections lost."),
    "give_ups": ("counter", "Taps that gave up: the receiver stayed unreachable for give-up-ms, or refused with a permanent error."),
    "connect_failures": ("counter", "Connection attempts that failed."),
    "ping_timeouts": ("counter", "Ping timeouts."),
    "server_stops": ("counter", "Stops asked for by a receiver."),
    "server_messages": ("counter", "Messages from receivers."),
    "invalid_server_messages": ("counter", "Receiver messages that broke the protocol limits."),
    "binary_rejected": ("counter", "Binary messages from receivers, ignored."),
    "server_events_dropped": ("counter", "server_message events over a rate cap."),
    "events_dropped": ("counter", "DTMF and hold events lost."),
    "event_queue_dropped": ("counter", "audio_tap:: events dropped because the module's event queue was full."),
    "dtmf_suppressed": ("counter", "DTMF events that arrived while paused."),
    "format_errors": ("counter", "Packets the media thread could not convert."),
    "mutes_applied": ("counter", "Conference mutes or holds applied to a tap."),
    "unmutes_applied": ("counter", "Conference unmutes applied to a tap."),
    "frames_silenced": ("counter", "Audio frames whose caller audio was silenced."),
    "media_calls": ("counter", "Media callback calls."),
    "media_us_total": ("counter", "Microseconds spent in the media callback."),
    "media_us_max": ("gauge", "Longest media callback in microseconds."),
}
log = logging.getLogger("audio_tap_exporter")


def fetch_stats(address, password, timeout):
    """One ESL session. The timeout covers all of it, so a peer that trickles bytes cannot hold a scrape."""
    deadline = time.monotonic() + timeout
    buf = b""

    def remaining():
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("event socket timed out")
        return left

    with socket.create_connection(address, timeout) as sock:
        def fill():
            nonlocal buf
            sock.settimeout(remaining())
            chunk = sock.recv(4096)
            if not chunk:
                raise ConnectionError("event socket closed")
            buf += chunk

        def read():
            nonlocal buf
            while b"\n\n" not in buf:
                if len(buf) > MAX_HEADER:
                    raise ValueError("event socket header too long")
                fill()
            head, buf = buf.split(b"\n\n", 1)
            headers = dict(line.split(b": ", 1) for line in head.split(b"\n") if b": " in line)
            length = int(headers.get(b"Content-Length", 0))
            if not 0 <= length <= MAX_BODY:
                raise ValueError("event socket body too long")
            while len(buf) < length:
                fill()
            body, buf = buf[:length], buf[length:]
            return headers, body

        def send(data):
            sock.settimeout(remaining())
            sock.sendall(data)

        if read()[0].get(b"Content-Type") != b"auth/request":
            raise ConnectionError("event socket refused the connection (check its ACL)")
        send(b"auth " + password + b"\n\n")
        if not read()[0].get(b"Reply-Text", b"").startswith(b"+OK"):
            raise ConnectionError("event socket refused the password")
        send(b"api audio_tap stats\n\n")
        headers, body = read()
        if headers.get(b"Content-Type") != b"api/response" or not body.startswith(b"{"):
            raise ValueError("audio_tap stats failed (is mod_audio_tap loaded?)")
    return json.loads(body)


def render(stats):
    """Prometheus text format. stats is None when the fetch failed."""
    out = []

    def add(name, kind, text, value):
        out.extend((f"# HELP {name} {text}", f"# TYPE {name} {kind}", f"{name} {value}"))

    add("audio_tap_up", "gauge", "1 if audio_tap stats was read from FreeSWITCH.", int(stats is not None))
    for field, (kind, text) in FIELDS.items():
        value = (stats or {}).get(field)
        if field == "network_thread_dead" and isinstance(value, bool):
            value = int(value)
        # type(), not isinstance(): a bool is an int. json.loads also accepts NaN and Infinity.
        if type(value) not in (int, float) or (type(value) is float and not math.isfinite(value)):
            continue
        suffix = "_total" if kind == "counter" and not field.endswith("_total") else ""
        add(f"audio_tap_{field}{suffix}", kind, text, value)
    return "\n".join(out) + "\n"


_cache_lock = threading.Lock()
_cache = (0.0, None)


def cached_stats(server):
    """One ESL login at most every --cache-seconds, however many scrapes arrive. Failures are cached too."""
    global _cache
    with _cache_lock:
        if time.monotonic() - _cache[0] < server.cache_seconds:
            return _cache[1]
        try:
            stats = fetch_stats(server.esl_address, server.esl_password, server.esl_timeout)
        except (OSError, ValueError, RecursionError) as e:
            # No exception raised here quotes the password.
            log.warning("scrape failed: %s", e if isinstance(e, OSError) else type(e).__name__ + ": " + str(e)[:100])
            stats = None
        _cache = (time.monotonic(), stats)
        return stats


def is_loopback(host):
    try:
        infos = socket.getaddrinfo(host, None)
    except OSError:
        return False
    return all(ipaddress.ip_address(i[4][0].split("%")[0]).is_loopback for i in infos)


class Handler(BaseHTTPRequestHandler):
    timeout = 10

    def do_GET(self):
        if self.path.split("?")[0] != "/metrics":
            self.send_error(404)
            return
        body = render(cached_stats(self.server)).encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/plain; version=0.0.4; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def read_password(path):
    """From the file or the environment, never argv. One trailing newline is dropped."""
    env = os.environb.get(PASSWORD_ENV.encode())
    if (path is None) == (env is None):
        raise ValueError(f"set exactly one of --esl-password-file and {PASSWORD_ENV}")
    if path is not None:
        with open(path, "rb") as f:
            env = f.read(1025)
    password = env.removesuffix(b"\n")
    # A line break would add ESL commands.
    if not password or len(password) > 1024 or b"\n" in password or b"\r" in password:
        raise ValueError("the ESL password must be one line of 1 to 1024 bytes")
    return password


def main(argv=None):
    # No abbreviations and no echo of unknown arguments: a mistyped password option must not be printed.
    p = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    p.add_argument("--esl-host", default="127.0.0.1")
    p.add_argument("--esl-port", type=int, default=8021)
    p.add_argument("--esl-password-file", help=f"or set {PASSWORD_ENV}")
    p.add_argument("--allow-cleartext-esl", action="store_true",
                   help="allow a non-loopback --esl-host: the ESL password then crosses the network in clear text")
    p.add_argument("--cache-seconds", type=float, default=2, help="reuse one ESL result this long (default 2)")
    p.add_argument("--esl-timeout", type=float, default=5, help="seconds for one whole ESL session")
    p.add_argument("--host", default="127.0.0.1", help="address to serve /metrics on (no authentication)")
    p.add_argument("--port", type=int, default=9282)
    args, unknown = p.parse_known_args(argv)
    if unknown:
        p.error("unrecognized arguments")
    if not args.allow_cleartext_esl and not is_loopback(args.esl_host):
        p.error("--esl-host is not loopback and the ESL link is clear text; pass --allow-cleartext-esl to accept that")
    logging.basicConfig(format="%(message)s")
    if args.allow_cleartext_esl and not is_loopback(args.esl_host):
        log.warning("WARNING: the ESL password crosses the network in clear text to %s", args.esl_host)
    try:
        password = read_password(args.esl_password_file)
    except OSError as e:
        p.error(f"cannot read the ESL password file: {e.strerror}")
    except ValueError as e:
        p.error(str(e))
    if args.esl_password_file and os.stat(args.esl_password_file).st_mode & (stat.S_IRWXG | stat.S_IRWXO):
        log.warning("WARNING: %s is readable by group or others; run chmod 600 on it", args.esl_password_file)
    # shortcut: a thread and an ESL session per request, add a cap if untrusted clients can ever reach the port.
    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.esl_address = (args.esl_host, args.esl_port)
    server.esl_password = password
    server.esl_timeout = args.esl_timeout
    server.cache_seconds = args.cache_seconds
    print(f"LISTENING {server.server_port}", file=sys.stderr, flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
