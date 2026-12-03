# SPDX-License-Identifier: MPL-2.0
"""Load test: N loopback tone calls, untapped or tapped (16 kHz stereo over wss), held steady.

Runs like test_module.py, in a container sharing the FreeSWITCH container's network and PID namespaces
(see mk/load.mk, `make load`): /proc/1 is FreeSWITCH. LOAD_CASE is <build>-<calls>:
  release-N  untapped control, then N tapped calls (release build)
  probe-N    N tapped calls, then N calls with the do-nothing probe bug (TAP_PROBE build)
  storm-N    N tapped calls, then every receiver killed and restarted on the same ports
Prints one JSON object on stdout; progress goes to stderr. Module defaults apart from the test CA.
"""
import json
import math
import os
import sys
import threading
import time
from pathlib import Path

import esl
from test_module import (AGENT_TONE, IT, call, configure, hangup, receiver, start, stats, status, wait_for,
                         wss, write_tone)

CASE = os.environ["LOAD_CASE"]
BUILD, N = CASE.rsplit("-", 1)[0], int(CASE.rsplit("-", 1)[1])
SECONDS = float(os.environ.get("LOAD_SECONDS", "60"))
PER_RECEIVER = int(os.environ.get("LOAD_PER_RECEIVER", "50"))
RX_HOST = os.environ.get("LOAD_RX_HOST", "127.0.0.1")  # localhost is ::1 first in the container
OUTAGE = 3.0  # storm: seconds with no receiver, under buffer-seconds (5)
TICK = os.sysconf("SC_CLK_TCK")
FS_PID = 1


def log(*args):
    print(f"[{time.strftime('%H:%M:%S')}] {CASE}:", *args, file=sys.stderr, flush=True)


# --- /proc ---------------------------------------------------------------------------------------

def cpu_s(path):
    """utime + stime in seconds from a /proc stat file (fields 14 and 15)."""
    try:
        fields = Path(path).read_text().rsplit(")", 1)[1].split()
    except OSError:
        return None
    return (int(fields[11]) + int(fields[12])) / TICK


def vm_cpu():
    """Whole-VM jiffies from /proc/stat: (busy, steal, total). Neighbours' containers count here too."""
    v = [int(x) for x in Path("/proc/stat").read_text().split("\n", 1)[0].split()[1:]]
    return sum(v) - v[3] - v[4] - v[7], v[7], sum(v)


def reasons(events):
    out = {}
    for e in events:
        r = json.loads(e[3]).get("reason", "?")
        out[r] = out.get(r, 0) + 1
    return out


def tids():
    return {int(t) for t in os.listdir(f"/proc/{FS_PID}/task")}


def rss_kb():
    for line in Path(f"/proc/{FS_PID}/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])


class Events(threading.Thread):
    """audio_tap events with their arrival time, on a connection of their own (no log lines, no API events)."""

    NAMES = ("connect", "reconnect", "connect_failed", "disconnect", "overrun", "stopped")

    def __init__(self, password):
        super().__init__(daemon=True)
        self.conn = esl.Connection(password)
        self.conn.sock.sendall(("event plain CUSTOM " + " ".join(f"audio_tap::{n}" for n in self.NAMES) +
                                "\n\n").encode())
        self.conn.read()
        self.events = []
        self.lock = threading.Lock()
        self.start()

    def run(self):
        self.conn.sock.settimeout(None)
        try:
            while True:
                headers, body = self.conn.read()
                if headers.get("Content-Type") == "text/event-plain":
                    e = esl.parse_event(body)
                    with self.lock:
                        self.events.append((time.monotonic(), e.get("Event-Subclass", "").split("::")[-1],
                                            e.get("Unique-ID"), e["_body"]))
        except (OSError, ConnectionError):
            pass

    def get(self, name, since=0.0):
        with self.lock:
            return [e for e in self.events if e[1] == name and e[0] >= since]

    def uuids(self, name, since=0.0):
        return {e[2] for e in self.get(name, since)}


# --- measurements --------------------------------------------------------------------------------

class Case:
    def __init__(self, fs, ev):
        self.fs, self.ev = fs, ev
        self.svc = None
        self.receivers = []
        self.ports = []

    def find_service_thread(self):
        """The module's one service thread: the thread that appears when the module loads."""
        assert self.fs.api("unload mod_audio_tap").startswith("+OK")
        before = tids()
        assert self.fs.api("load mod_audio_tap").startswith("+OK")
        new = wait_for(lambda: tids() - before, 10, what="the service thread")
        self.svc = sorted(new)
        return self.svc

    def channels(self):
        reply = self.fs.api("show channels count")
        return int(reply.split()[0]) if reply.split() and reply.split()[0].isdigit() else reply

    def snap(self):
        return {
            "t": time.monotonic(), "stats": stats(self.fs), "rss_kb": rss_kb(),
            "fs_cpu_s": cpu_s(f"/proc/{FS_PID}/stat"),
            "svc_cpu_s": sum(cpu_s(f"/proc/{FS_PID}/task/{t}/stat") or 0 for t in self.svc),
            "rx_cpu_s": [cpu_s(f"/proc/{p.p.pid}/stat") for p in self.receivers],
            "rx_pids": [p.p.pid for p in self.receivers],
            "loadavg": Path("/proc/loadavg").read_text().split()[:3], "vm": vm_cpu(),
            "fs_threads": len(tids()),
        }

    @staticmethod
    def window(a, b):
        """What happened between two snapshots."""
        dt = b["t"] - a["t"]
        sa, sb = a["stats"], b["stats"]
        d = {k: sb[k] - sa[k] for k in ("frames_sent", "frames_dropped", "bytes_sent", "reconnects",
                                       "connect_failures", "ping_timeouts", "format_errors", "media_calls",
                                       "media_us_total")}
        out = {
            "seconds": round(dt, 1), **d,
            "media_us_mean": round(d["media_us_total"] / d["media_calls"], 1) if d["media_calls"] else None,
            "media_us_max_end": sb["media_us_max"], "media_us_max_grew": sb["media_us_max"] > sa["media_us_max"],
            "fs_cpu_pct": round(100 * (b["fs_cpu_s"] - a["fs_cpu_s"]) / dt, 1),
            "svc_cpu_pct": round(100 * (b["svc_cpu_s"] - a["svc_cpu_s"]) / dt, 1),
            "rx_cpu_pct": [round(100 * (y - x) / dt, 1) for x, y in zip(a["rx_cpu_s"], b["rx_cpu_s"])
                           if x is not None and y is not None and a["rx_pids"] == b["rx_pids"]],
            "vm_busy_pct": round(100 * (b["vm"][0] - a["vm"][0]) / (b["vm"][2] - a["vm"][2]), 1),
            "vm_steal_pct": round(100 * (b["vm"][1] - a["vm"][1]) / (b["vm"][2] - a["vm"][2]), 1),
            "rss_kb": [a["rss_kb"], b["rss_kb"]], "loadavg_end": b["loadavg"], "fs_threads": b["fs_threads"],
        }
        if "probe" in sb:
            out["probe"] = {}
            for kind in ("tap", "control"):
                pa, pb = sa["probe"][kind], sb["probe"][kind]
                calls = pb["calls"] - pa["calls"]
                over = {k: pb[k] - pa[k] for k in ("over_1ms", "over_10ms", "over_50ms")}
                out["probe"][kind] = {"calls": calls, **over,
                                      **{f"frac_{k}": (over[k] / calls if calls else None) for k in over},
                                      "worst_whole_phase": pb["worst"]}
        return out

    def start_receivers(self, tag, *extra, ports=None):
        count = math.ceil(N / PER_RECEIVER)
        self.receivers = [receiver(f"{CASE}-{tag}-{i}", "--no-wav", "--host", RX_HOST, *extra, port=(ports[i] if ports else 0))
                          for i in range(count)]
        self.ports = [r.port for r in self.receivers]

    def stop_receivers(self):
        conns, violations, stderr = [], [], []
        for r in self.receivers:
            stderr += [line.strip() for line in r.lines if not line.startswith("LISTENING")]
            summary = r.stop()
            conns += summary["connections"]
            violations += [v for c in summary["connections"] for v in c["violations"]][:5]
        self.receivers = []
        return {
            "connections": len(conns),
            "violations_total": sum(c["violation_count"] for c in conns),
            "violations_sample": violations[:10],
            "frames_received": sum(c["frames"] for c in conns),
            "stopped_hangup": sum(1 for c in conns if c["stop"] and c["stop"]["reason"] == "hangup"),
            "close_1000": sum(1 for c in conns if c["close_code"] == 1000),
            "dropped_reported_at_stop": sum(c["stop"]["frames_dropped"] for c in conns if c["stop"]),
            "holes": sum(c["holes"] for c in conns),
            "stderr_lines": len(stderr), "stderr_sample": stderr[:5],
        }

    def tap_states(self, uuids):
        states, buffered, dropped, rtt = {}, [], [], []
        for uuid in uuids:
            st = status(self.fs, uuid)
            if not isinstance(st, dict):
                states["missing"] = states.get("missing", 0) + 1
                continue
            states[st["state"]] = states.get(st["state"], 0) + 1
            buffered.append(st["buffered_frames"])
            dropped.append(st["frames_dropped"])
            if st["last_ping_rtt_ms"] is not None:
                rtt.append(st["last_ping_rtt_ms"])
        return {"states": states, "buffered_max": max(buffered, default=None),
                "taps_with_drops": sum(1 for d in dropped if d), "ping_rtt_ms_max": max(rtt, default=None)}

    def run_phase(self, kind):
        """kind: untapped, tap, probe_control or storm."""
        fs, ev, res = self.fs, self.ev, {"kind": kind, "calls": N}
        tapped = kind in ("tap", "storm")
        uuids = []
        try:
            before = self.snap()
            res["before"] = {"rss_kb": before["rss_kb"], "fs_threads": before["fs_threads"],
                             "loadavg": before["loadavg"]}
            if tapped:
                self.start_receivers(kind)
                res["receivers"] = len(self.receivers)
            t = time.monotonic()
            for _ in range(N):
                uuids.append(call(fs))
            res["originate_s"] = round(time.monotonic() - t, 1)
            log(kind, f"{N} calls up in {res['originate_s']} s")
            t0 = time.monotonic()
            if tapped:
                for i, uuid in enumerate(uuids):
                    reply = start(fs, uuid, wss(self.ports[i % len(self.ports)]))
                    assert reply == "+OK", reply
                res["start_api_s"] = round(time.monotonic() - t0, 2)
                wait_for(lambda: len(ev.uuids("connect", t0) & set(uuids)) == N, 180, 0.2, "every tap connected")
                res["connect_all_s"] = round(max(e[0] for e in ev.get("connect", t0)) - t0, 2)
                res["connect_failed_at_start"] = reasons(ev.get("connect_failed", t0))
                log(kind, f"all {N} connected in {res['connect_all_s']} s")
            elif kind == "probe_control":
                for uuid in uuids:
                    assert fs.api(f"audio_tap {uuid} probe_control") == "+OK"
            time.sleep(5)  # past the start-up of every call and connection
            a = self.snap()
            time.sleep(SECONDS)
            b = self.snap()
            res["steady"] = self.window(a, b)
            res["steady"]["channels"] = self.channels()
            if tapped:
                res["steady"]["frames_expected"] = int(N * 50 * res["steady"]["seconds"])
                res["tap_states"] = self.tap_states(uuids)
            log(kind, "steady", json.dumps({k: res["steady"][k] for k in ("frames_sent", "frames_dropped",
                                                                          "fs_cpu_pct", "svc_cpu_pct", "vm_busy_pct",
                                                                          "vm_steal_pct", "rx_cpu_pct")}))
            if kind == "storm":
                res["storm"] = self.storm(uuids)
            res["hangup"] = self.hang_up(uuids, tapped)
        except Exception as exc:  # report what was measured, then clean up
            res["error"] = f"{type(exc).__name__}: {exc}"
            log(kind, "ERROR", res["error"])
            fs.api("hupall normal_clearing")
            wait_for(lambda: self.channels() == 0, 120, 1, "channels gone")
            if self.receivers:
                res["receiver"] = self.stop_receivers()
        return res

    def storm(self, uuids):
        out = {"outage_s": OUTAGE}
        ev, ports = self.ev, self.ports
        a = self.snap()
        killed = time.monotonic()
        for r in self.receivers:
            r.kill()
        self.receivers = []
        wait_for(lambda: len(ev.uuids("disconnect", killed) & set(uuids)) == N, 30, 0.1, "every disconnect")
        out["all_disconnected_s"] = round(time.monotonic() - killed, 2)
        time.sleep(max(0.0, OUTAGE - (time.monotonic() - killed)))
        self.start_receivers("storm2", "--expect-restart", ports=ports)
        restarted = time.monotonic()
        r0 = self.snap()
        wait_for(lambda: len(ev.uuids("reconnect", killed) & set(uuids)) == N, 120, 0.1, "every reconnect")
        done = max(e[0] for e in ev.get("reconnect", killed))
        out["reconnect_all_after_restart_s"] = round(done - restarted, 2)
        out["reconnect_all_after_kill_s"] = round(done - killed, 2)
        out["receivers_while_reconnecting"] = self.window(r0, self.snap())["rx_cpu_pct"]
        out["connect_failed"] = reasons(ev.get("connect_failed", killed))
        time.sleep(2)
        b = self.snap()
        out["window"] = self.window(a, b)  # kill to two seconds after the last reconnect
        log("storm", json.dumps({k: out[k] for k in ("all_disconnected_s", "reconnect_all_after_restart_s", "connect_failed")}))
        c = self.snap()
        time.sleep(SECONDS)
        d = self.snap()
        out["after"] = self.window(c, d)
        out["after"]["frames_expected"] = int(N * 50 * out["after"]["seconds"])
        out["tap_states_after"] = self.tap_states(uuids)
        return out

    def hang_up(self, uuids, tapped):
        out = {}
        a = self.snap()
        t = time.monotonic()
        self.fs.api("hupall normal_clearing")
        wait_for(lambda: self.channels() == 0, 120, 0.1, "every channel gone")
        out["channels_gone_s"] = round(time.monotonic() - t, 2)
        if tapped:
            wait_for(lambda: stats(self.fs)["active_taps"] == 0, 60, 0.1, "every tap freed")
            out["taps_freed_s"] = round(time.monotonic() - t, 2)
            wait_for(lambda: len(self.ev.uuids("stopped", t) & set(uuids)) == N, 30, 0.2, "every stopped event")
            reasons = {}
            for e in self.ev.get("stopped", t):
                r = json.loads(e[3]).get("reason")
                reasons[r] = reasons.get(r, 0) + 1
            out["stopped_reasons"] = reasons
            out["stopped_all_s"] = round(max(e[0] for e in self.ev.get("stopped", t)) - t, 2)
        time.sleep(2)
        b = self.snap()
        out["window"] = {k: v for k, v in self.window(a, b).items() if not k.startswith("media")}
        out["rss_kb_after"] = b["rss_kb"]
        out["active_taps_after"] = b["stats"]["active_taps"]
        if tapped:
            out["receiver"] = self.stop_receivers()
        log("hangup", json.dumps({k: out.get(k) for k in ("channels_gone_s", "taps_freed_s", "stopped_reasons")}))
        return out


def main():
    password = (IT / "esl.pw").read_text().strip()
    write_tone(AGENT_TONE, 1000, int(SECONDS) + 300)  # playback ends the call: outlast every phase
    fs = esl.Connection(password, timeout=120)
    wait_for(lambda: fs.api("module_exists mod_audio_tap") == "true", 60, what="mod_audio_tap")
    ev = Events(password)
    case = Case(fs, ev)
    result = {"case": CASE, "calls": N, "steady_seconds": SECONDS, "per_receiver": PER_RECEIVER,
              "cpus": os.cpu_count(), "service_tids": case.find_service_thread(),
              "fs_version": fs.api("version")}
    # module defaults, apart from the test CA and max-taps, which must allow every call to be tapped
    assert configure(fs, ping_interval_s=None, ping_timeout_s=None, reconnect_min_ms=None,
                     reconnect_max_ms=None, max_taps=max(N, 200)) == "+OK"
    phases = {"release": ("untapped", "tap"), "probe": ("tap", "probe_control"), "storm": ("storm",)}[BUILD]
    result["phases"] = [case.run_phase(kind) for kind in phases]
    result["rss_kb_end"] = rss_kb()
    print(json.dumps(result), flush=True)
    return 1 if any("error" in p for p in result["phases"]) else 0


if __name__ == "__main__":
    sys.exit(main())
