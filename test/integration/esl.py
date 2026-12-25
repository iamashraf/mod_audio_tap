# SPDX-License-Identifier: MPL-2.0
"""Minimal FreeSWITCH event socket client for the integration test: api commands, events, log lines."""
import socket
import threading
import time
import urllib.parse


class Connection:
    def __init__(self, password, host="127.0.0.1", port=8021, timeout=30):
        deadline = time.monotonic() + timeout
        while True:
            try:
                self.sock = socket.create_connection((host, port), timeout=10)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.5)
        self.buf = b""
        self.lock = threading.Lock()
        self.read()  # auth/request
        self.sock.sendall(f"auth {password}\n\n".encode())
        headers, _ = self.read()
        if not headers.get("Reply-Text", "").startswith("+OK"):
            raise RuntimeError("event socket refused the password")

    def _fill(self):
        chunk = self.sock.recv(65536)
        if not chunk:
            raise ConnectionError("event socket closed")
        self.buf += chunk

    def read(self):
        """One message: (headers, body)."""
        while b"\n\n" not in self.buf:
            self._fill()
        head, self.buf = self.buf.split(b"\n\n", 1)
        headers = {}
        for line in head.decode().splitlines():
            key, _, value = line.partition(": ")
            headers[key] = value
        length = int(headers.get("Content-Length", 0))
        while len(self.buf) < length:
            self._fill()
        body, self.buf = self.buf[:length], self.buf[length:]
        return headers, body.decode(errors="replace")

    def api(self, command, timeout=60):
        with self.lock:
            self.sock.settimeout(timeout)
            self.sock.sendall(f"api {command}\n\n".encode())
            while True:
                headers, body = self.read()
                if headers.get("Content-Type") == "api/response":
                    return body.strip()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def parse_event(body):
    """A plain-format event: url-encoded headers, a blank line, then its own body if it has one."""
    head, _, rest = body.partition("\n\n")
    event = {}
    for line in head.splitlines():
        key, _, value = line.partition(": ")
        event[key] = urllib.parse.unquote(value)
    length = int(event.get("Content-Length", 0))
    event["_body"] = rest[:length] if length else ""
    return event


class Listener(threading.Thread):
    """Collects audio_tap events, DTMF and hold events, and every log line."""

    def __init__(self, password):
        super().__init__(daemon=True)
        self.conn = Connection(password)
        self.conn.sock.sendall(b"event plain API CUSTOM audio_tap::connect audio_tap::connect_failed "
                               b"audio_tap::disconnect audio_tap::reconnect audio_tap::overrun "
                               b"audio_tap::server_message audio_tap::give_up audio_tap::stopped\n\n")
        self.conn.read()
        self.conn.sock.sendall(b"log 7\n\n")
        self.conn.read()
        self.events = []
        self.logs = []
        self.cond = threading.Condition()
        self.hook = None  # called on this thread, with each event, as it arrives
        self.start()

    def run(self):
        self.conn.sock.settimeout(None)
        try:
            while True:
                headers, body = self.conn.read()
                kind = headers.get("Content-Type")
                event = parse_event(body) if kind == "text/event-plain" else None
                with self.cond:
                    if event:
                        self.events.append(event)
                    elif kind == "log/data":
                        self.logs.append(body)
                    self.cond.notify_all()
                if event and self.hook:
                    self.hook(event)
        except (OSError, ConnectionError):
            pass

    def matching(self, name, uuid=None, tap=None):
        with self.cond:
            return [e for e in self.events if e.get("Event-Subclass") == f"audio_tap::{name}"
                    and (uuid is None or e.get("Unique-ID") == uuid)
                    and (tap is None or e.get("Tap-Name") == tap)]

    def wait(self, name, uuid=None, tap=None, count=1, timeout=20):
        deadline = time.monotonic() + timeout
        with self.cond:
            while True:
                found = [e for e in self.events if e.get("Event-Subclass") == f"audio_tap::{name}"
                         and (uuid is None or e.get("Unique-ID") == uuid)
                         and (tap is None or e.get("Tap-Name") == tap)]
                if len(found) >= count:
                    return found
                left = deadline - time.monotonic()
                if left <= 0:
                    raise AssertionError(f"no audio_tap::{name} event (have {len(found)} of {count})")
                self.cond.wait(left)

    def api_events(self):
        """API events: FreeSWITCH fires one per api command, with its arguments."""
        with self.cond:
            return [e for e in self.events if e.get("Event-Name") == "API"]

    def log_text(self):
        with self.cond:
            return "".join(self.logs)
