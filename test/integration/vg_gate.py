# SPDX-License-Identifier: MPL-2.0
"""Fails `make valgrind` and `make helgrind` when a report involves the module. Usage: vg_gate.py <log> <srcdir>

A report involves the module when one of its frames is in tap_*.[ch] or mod_audio_tap.c (or, without debug
info, in mod_audio_tap.so) and that frame is in a stack that caused the report. For memcheck that is every
stack: the access, the allocation and the free. For helgrind it is the accesses and lock acquisitions; the
stacks that only describe context (where a lock was created, where a block was allocated, where a thread
was started) do not count.

A memcheck invalid read, write or free, and a mismatched free, fail whatever their frames: no frame test and no
KNOWN rule applies to them.

Reports that involve the module but are known, and not caused by it, match one rule in KNOWN. Each rule
names both sides of the report, so it cannot hide a different bug in the same function. Anything else fails
the gate. So does a log with no module frame at all: then the run, or this parser, did not work.
"""
import re
import sys
from pathlib import Path

OURS = re.compile(r"^(tap_\w+\.[ch]|mod_audio_tap\.c)$")
FRAME = re.compile(r"^\s+(?:at|by) 0x[0-9A-F]+: (\S+) \((?:in (\S+)|([^:()]+):(\d+))\)")
MEMORY_ERROR = re.compile(r"^(Invalid (read|write|free)|Mismatched free)")
CONTEXT = re.compile(r"^\s*(Lock at 0x\w+ was first observed|Address 0x|Block was alloc)")


class Frame:
    def __init__(self, m):
        self.fn, obj, self.file, line = m.groups()
        self.line = int(line) if line else 0
        self.ours = bool(self.file and OURS.match(self.file)) or (obj or "").endswith("/mod_audio_tap.so")


class Report:
    def __init__(self, lines, helgrind):
        self.lines = lines
        self.head = next((l.strip() for l in lines if l.strip() and not CONTEXT.match(l) and not FRAME.match(l)
                          and not l.lstrip().startswith(("Lock at", "Locks held", "Block was"))), "")
        self.stacks = []  # (description, [Frame])
        desc = ""
        for line in lines:
            m = FRAME.match(line)
            if m:
                if not self.stacks or self.stacks[-1][0] is not desc:
                    self.stacks.append((desc, []))
                self.stacks[-1][1].append(Frame(m))
            elif line.strip():
                desc = line.strip()
        self.causes = [(d, f) for d, f in self.stacks if not (helgrind and CONTEXT.match(d))]

    def text(self):
        return "\n".join(self.lines)

    def ours(self):
        return any(fr.ours for _, frames in self.causes for fr in frames)

    def accessors(self):
        """Top frame of each access stack of a race, past libgcc's outline atomics (__aarch64_*)."""
        out = []
        for _, frames in self.causes:
            frames = [f for f in frames if not f.fn.startswith("__aarch64_")]
            if frames:
                out.append(frames[0])
        return out

    def size(self):
        m = re.search(r" of size (\d+)", self.head)
        return int(m.group(1)) if m else 0

    def alloc_by(self, fn):
        """The raced address is in a block allocated through fn."""
        return any(d.startswith("Address 0x") and any(f.fn == fn for f in frames) for d, frames in self.stacks)

    def location(self):
        m = re.search(r'inside data symbol "(\w+)"', self.text())
        return m.group(1) if m else None


def source_line(src, frame):
    try:
        return (Path(src) / frame.file).read_text().splitlines()[frame.line - 1]
    except (OSError, IndexError, TypeError):
        return ""


# The address argument of an atomic call: &name, &(t)->field, &a->b.c. Nothing indexed or dereferenced further.
ATOMIC_ADDRESS = re.compile(r"\b(atomic_\w+)\(\s*&\(?\w+\)?(?:(?:->|\.)\w+)*")
WAKE_NEXT = re.compile(r"\b\w+->wake_next\b")
# shortcut: reads the line as text, so a plain global named without ->, . or [] still hides; parse C if that bites
OTHER_ACCESS = re.compile(r"->|\[|[A-Za-z_]\w*\.[A-Za-z_]|(?:^|[=(,!&|+;{?:-]|\breturn)\s*\*\s*[\w(]")


def only_access(line, allowed, keep="", most=99):
    """The line has 1 to most matches of allowed, and no other access through a pointer, member or index."""
    rest, n = allowed.subn(keep, line)
    return 0 < n <= most and not OTHER_ACCESS.search(rest)


def race(r):
    return r.head.startswith("Possible data race")


def both(r, pred):
    a = r.accessors()
    return len(a) == 2 and all(pred(f) for f in a)


def pair(r, left, right):
    a = r.accessors()
    return len(a) == 2 and ((left(a[0]) and right(a[1])) or (left(a[1]) and right(a[0])))


def fn_in(*names):
    return lambda f: f.fn in names


def lock_caller(frames):
    """The first frame below the lock call and its wrappers (helgrind's *_WRK, APR, FreeSWITCH's own)."""
    wrapper = re.compile(r"^(pthread_|fspr_|switch_mutex_|switch_thread_rwlock_)|_WRK$")
    return next((f for f in frames if not wrapper.search(f.fn)), None)


def originate_read_lock(r):
    if "lock order" not in r.head:
        return False
    first = [f for d, f in r.causes if d.startswith("Observed (incorrect) order")]
    later = [f for d, f in r.causes if d.startswith("followed by a later acquisition")]
    return (len(first) == 1 and "rdlock" in first[0][0].fn and any(f.fn == "switch_ivr_originate" for f in first[0])
            and not any(f.ours for f in first[0])
            and len(later) == 1 and lock_caller(later[0]) is not None and not lock_caller(later[0]).ours)


def has(frames, *names):
    return all(any(f.fn == n for f in frames) for n in names)


def only_calls(frames, api):
    """Any module frame in the stack is a caller of the FreeSWITCH function api, never below it."""
    at = next((i for i, f in enumerate(frames) if f.fn == api), None)
    return not any(f.ours for f in (frames if at is None else frames[:at]))


def four_stacks(r):
    """Observed first and second acquisition, then the required order's first and second."""
    stacks = [f for _, f in r.causes]
    return stacks if "lock order" in r.head and len(stacks) == 4 and all(stacks) else None


def try_lock(frames):
    return "tryrdlock" in frames[0].fn


def sip_session_lock(r):
    s = four_stacks(r)
    return bool(s and try_lock(s[0]) and try_lock(s[3])
                and has(s[0], "switch_core_session_perform_locate")
                and only_calls(s[0], "switch_core_session_perform_locate")
                and has(s[1], "sofia_receive_message", "switch_core_media_hard_mute", "switch_core_media_bug_add")
                and only_calls(s[1], "switch_core_media_bug_add")
                and has(s[2], "switch_core_session_write_frame")
                and not any(f.ours for f in s[2] + s[3]))


def sip_codec_lock(r):
    s = four_stacks(r)
    return bool(s and "rdlock" in s[0][0].fn
                and has(s[0], "switch_loadable_module_get_codec_interface", "switch_ivr_originate")
                and has(s[1], "sofia_receive_message", "switch_core_media_hard_mute", "switch_core_media_bug_add")
                and only_calls(s[1], "switch_core_media_bug_add")
                and has(s[2], "sofia_receive_message")
                and has(s[3], "switch_loadable_module_get_codec_interface")
                and not any(f.ours for f in s[0] + s[2] + s[3]))


def sofia_codec_write_first(r):
    """Two stacks only: helgrind found no direct acquisition for the required order."""
    if "lock order" not in r.head or any(d.startswith("Required order") for d, _ in r.causes):
        return False
    stacks = [f for _, f in r.causes]
    callers = [lock_caller(s) for s in stacks]
    return (len(stacks) == 2 and all("mutex_lock" in s[0].fn for s in stacks)
            and all(c is not None and c.fn == "sofia_receive_message" for c in callers)
            and [c.line for c in callers] == [1604, 1605]
            and all(has(s, "switch_core_media_hard_mute", "switch_core_media_bug_add")
                    and only_calls(s, "switch_core_media_bug_add") for s in stacks))


def bug_lock_after_originate_codec(r):
    s = four_stacks(r)
    return bool(s and "wrlock" in s[0][0].fn
                and getattr(lock_caller(s[0]), "fn", None) == "switch_core_session_read_frame"
                and "rdlock" in s[1][0].fn
                and has(s[1], "switch_loadable_module_get_codec_interface", "switch_core_session_read_frame")
                and "rdlock" in s[2][0].fn
                and has(s[2], "switch_loadable_module_get_codec_interface", "switch_ivr_originate")
                and "wrlock" in s[3][0].fn
                and getattr(lock_caller(s[3]), "fn", None) == "switch_core_media_bug_add"
                and only_calls(s[3], "switch_core_media_bug_add")
                and not any(f.ours for f in s[0] + s[1] + s[2]))


def loopback_init_vs_conference_list(r):
    s = four_stacks(r)
    return bool(s and try_lock(s[0]) and try_lock(s[3])
                and all(has(x, "switch_core_session_read_lock", "channel_on_init") for x in (s[0], s[3]))
                and "mutex_lock" in s[1][0].fn and getattr(lock_caller(s[1]), "fn", None) == "conference_jlist"
                and only_calls(s[1], "switch_api_execute")
                and "mutex_lock" in s[2][0].fn
                and getattr(lock_caller(s[2]), "fn", None) == "conference_member_itterator"
                and not any(f.ours for f in s[0] + s[2] + s[3]))


def loopback_flags(r):
    """Read in channel_receive_message under bug add's hard mute, write in mod_loopback, on its tech_pvt."""
    stacks = [f for _, f in r.causes]
    if not (race(r) and r.size() == 4 and len(stacks) == 2
            and (r.alloc_by("channel_outgoing_channel") or r.alloc_by("channel_on_init"))):
        return False
    reads = [s for s in stacks if s[0].fn == "channel_receive_message" and s[0].file == "mod_loopback.c"
             and has(s, "switch_core_media_hard_mute", "switch_core_media_bug_add")
             and only_calls(s, "switch_core_media_bug_add")]
    writes = [s for s in stacks if s[0].fn in ("channel_write_frame", "channel_on_routing")
              and s[0].file == "mod_loopback.c" and not any(f.ours for f in s)]
    return len(reads) == 1 and len(writes) == 1 and reads[0] is not writes[0]


def stale_history_in_sofia_stdio(r):
    """The access is sofia's fread from its shared /dev/urandom FILE; the shown write is tap_discard's wipe."""
    stacks = [f for _, f in r.causes]
    if not (race(r) and len(stacks) == 2 and r.alloc_by("_IO_file_doallocate") and r.alloc_by("su_random64")):
        return False
    wipe = re.compile(r"^(__GI_)?(memset|explicit_bzero|__explicit_bzero_chk)$")

    def wiper(s):
        at = next((i for i, f in enumerate(s) if f.fn == "tap_discard"), 0)
        return at > 0 and s[at].file == "tap_ws.c" and all(wipe.match(f.fn) for f in s[:at])

    def reader(s):
        return has(s, "fread", "su_random64") and not any(f.ours for f in s)

    a, b = stacks
    return (wiper(a) and reader(b)) or (wiper(b) and reader(a))


def module_try_lock(r):
    """Every acquisition with a module frame is module_lock's tryrdlock; every other one is FreeSWITCH's own
    interface read lock (PROTECT_INTERFACE in switch_loadable_module_get_*_interface)."""
    if "lock order" not in r.head:
        return False
    stacks = [f for _, f in r.causes]
    ours = [s for s in stacks if any(f.ours for f in s)]
    theirs = [s for s in stacks if s not in ours]
    return bool(ours and theirs) and all(
        "tryrdlock" in s[0].fn and getattr(lock_caller(s), "fn", None) == "module_lock" for s in ours) and all(
        "rdlock" in s[0].fn and any(re.fullmatch(r"switch_loadable_module_get_\w+_interface", f.fn) for f in s)
        and not any(f.ours for f in s) for s in theirs)


def api_lock_then_locate(r):
    if "lock order" not in r.head:
        return False
    first = [f for d, f in r.causes if d.startswith("Observed (incorrect) order")]
    later = [f for d, f in r.causes if d.startswith("followed by a later acquisition")]
    # The earlier lock is the API interface or its module's read lock. Helgrind prints a read lock's latest
    # acquisition, so the module lock may show as the service thread's module_lock tryrdlock.
    api = first and "rdlock" in first[0][0].fn and has(first[0], "switch_loadable_module_get_api_interface",
                                                        "switch_api_execute") and not any(f.ours for f in first[0])
    service = first and "tryrdlock" in first[0][0].fn and getattr(lock_caller(first[0]), "fn", None) == "module_lock"
    return (len(first) >= 1 and (api or service)
            and len(later) >= 1 and has(later[0], "switch_core_session_perform_locate")
            and only_calls(later[0], "switch_core_session_perform_locate")
            and all(not any(f.ours for f in s) for s in first[1:] + later[1:]))


def codec_unlock_elsewhere(r):
    """FreeSWITCH's UNPROTECT_INTERFACE in switch_core_codec_destroy, under switch_core_media_bug_remove, on a
    lock created as a FreeSWITCH interface lock."""
    if not re.match(r"Thread #\d+ unlocked lock at 0x\w+ currently held by thread #\d+", r.head):
        return False
    stacks = [f for _, f in r.causes]
    made = [f for d, f in r.stacks if d.startswith("Lock at 0x")]
    return (len(stacks) == 1 and "rwlock_unlock" in stacks[0][0].fn
            and [f.fn for f in stacks[0][1:3]] == ["switch_core_codec_destroy", "switch_core_media_bug_remove"]
            and only_calls(stacks[0], "switch_core_media_bug_remove")
            and len(made) == 1 and any(f.fn in ("switch_loadable_module_create_interface",
                                                "switch_loadable_module_create_module_interface") for f in made[0]))


def locate_order(r):
    """Inside one switch_core_session_perform_locate: the session hash mutex, then the session tryrdlock."""
    if "lock order" not in r.head:
        return False
    first = [f for d, f in r.causes if d.startswith("Observed (incorrect) order")]
    later = [f for d, f in r.causes if d.startswith("followed by a later acquisition")]
    return (len(first) == 1 and len(later) == 1 and "mutex_lock" in first[0][0].fn
            and lock_caller(first[0]).fn == "switch_core_session_perform_locate"
            and "tryrdlock" in later[0][0].fn and has(later[0], "switch_core_session_read_lock",
                                                       "switch_core_session_perform_locate")
            and all(only_calls(s, "switch_core_session_perform_locate") for _, s in r.causes))


def locate_reads_state(r):
    """The lock-free state read inside switch_core_session_read_lock, reached through a module's locate, against a
    write of channel->state by FreeSWITCH."""
    if not race(r) or r.size() != 4:
        return False
    stacks = [f for _, f in r.causes]
    reads = [f for f in stacks if f[0].fn == "switch_channel_get_state" and f[0].line == 2244
             and has(f, "switch_core_session_read_lock", "switch_core_session_perform_locate")
             and only_calls(f, "switch_core_session_perform_locate")]
    writes = [f for f in stacks if f[0].fn in ("careful_set", "switch_channel_perform_hangup")
              and not any(x.ours for x in f)]
    return len(stacks) == 2 and len(reads) == 1 and len(writes) == 1


# Each rule: (name, why, test(report, srcdir)).
KNOWN = [
    ("locate-reads-state",
     "A FreeSWITCH core race, not a module one: switch_core_session_read_lock (under switch_core_session_locate) "
     "tests the channel state with no lock, and the session thread (careful_set) or a hangup writes it under the "
     "channel's own locks. Nothing orders the two, and the state only moves forward, so a stale read can only let "
     "the tryrdlock and the SSF_DESTROYED test decide a moment early. Every locate from another thread races "
     "the same way (a stock uuid_record or uuid_setvar does); the module only calls the public locate.",
     lambda r, src: locate_reads_state(r)),
    ("c11-atomic",
     "Both sides are C11 atomic operations in our code (tap_reg.c wake stack, ws.running). Helgrind does not "
     "model C11 atomics, which on arm64 are plain loads and stores with ordering.",
     lambda r, src: race(r) and both(r, lambda f: f.ours and only_access(source_line(src, f), ATOMIC_ADDRESS, r"\1"))),
    ("wake-next-handoff",
     "tap_reg_wake writes n->wake_next before its release compare-exchange on the wake stack; the service "
     "thread reads it after its acquire exchange (tap_reg_take_wakes). Ordered by C11, unseen by helgrind.",
     lambda r, src: race(r) and both(r, lambda f: f.ours and only_access(source_line(src, f), WAKE_NEXT, most=1))),
    ("switch-buffer-id",
     "FreeSWITCH's switch_buffer.c numbers buffers with an unlocked static counter, buffer_id++. Any two "
     "threads creating buffers race on it; the id is only a label.",
     lambda r, src: race(r) and r.location() == "buffer_id"
     and both(r, lambda f: f.file == "switch_buffer.c" and f.fn.startswith("switch_buffer_create"))),
    ("session-bugs-fast-path",
     "FreeSWITCH's read and write paths test the session->bugs pointer without the bug lock, then lock and "
     "test again (switch_core_io.c). The write is switch_core_media_bug_add or _remove, under the lock.",
     lambda r, src: race(r) and r.size() == 8 and r.alloc_by("switch_core_session_request_uuid")
     and pair(r, fn_in("switch_core_session_read_frame", "switch_core_session_write_frame"),
              lambda f: f.fn.startswith("switch_core_media_bug_"))),
    ("session-flags-word",
     "A FreeSWITCH core race, not a module one: a session's SSF_* flags share a plain word that the session "
     "thread changes in read_frame without a lock, while switch_core_media_bug_add and _remove set "
     "SSF_MEDIA_BUG_TAP_ONLY and switch_core_session_read_lock_hangup tests SSF_DESTROYED on the API thread. "
     "The session thread also tests and clears flags in switch_core_session_running, _reset, _hangup_state "
     "and read_lock_hangup, seen when a stop on the API thread meets a hangup or a playback. "
     "The module only calls the public media bug API.",
     lambda r, src: race(r) and r.size() == 4 and r.alloc_by("switch_core_session_request_uuid")
     and pair(r, fn_in("switch_core_session_read_frame", "switch_core_session_write_frame",
                       "switch_core_session_running", "switch_core_session_reset",
                       "switch_core_session_hangup_state", "switch_core_session_read_lock_hangup"),
              lambda f: f.fn.startswith("switch_core_media_bug_")
              or f.fn in ("switch_core_session_read_lock_hangup", "switch_core_session_read_lock"))),
    ("timer-globals-in-log",
     "FreeSWITCH's log line reads the timer thread's idle-CPU and clock globals without a lock. Any module "
     "that logs from a session or API thread meets it.",
     lambda r, src: race(r) and r.location() in ("runtime", "globals")
     and pair(r, fn_in("switch_core_idle_cpu", "switch_micro_time_now"),
              fn_in("switch_get_system_idle_time", "softtimer_runtime"))),
    ("cjson-global-error",
     "FreeSWITCH's cJSON resets a static global_error on every parse. Only cJSON_GetErrorPtr reads it, and "
     "the module never calls that. The module parses on the API thread and on the service thread.",
     lambda r, src: race(r) and r.location() == "global_error"
     and both(r, lambda f: f.file == "cJSON.c" and f.fn == "cJSON_ParseWithOpts")),
    ("originate-read-lock",
     "The earlier lock is a read lock that originate takes on the event socket thread (the loopback endpoint "
     "or codec interface, or the new session) and FreeSWITCH releases on another thread. Helgrind keeps it as "
     "held by that thread, so every later FreeSWITCH lock an API command takes there looks out of order. The "
     "later lock must be taken by FreeSWITCH, not directly by the module.",
     lambda r, src: originate_read_lock(r)),
    ("sip-session-lock-order",
     "FreeSWITCH takes a SIP session's rwlock and mod_sofia's mutex in both orders: any API command that "
     "locates the call and adds a media bug does. Both rwlock acquisitions are tryrdlock, which gives up "
     "instead of waiting.",
     lambda r, src: sip_session_lock(r)),
    ("sip-codec-lock-order",
     "The originate read lock again, here on a codec interface, with a required order from mod_sofia: "
     "originate's read lock is released on another thread, so helgrind still counts it as held when "
     "switch_core_media_bug_add reaches mod_sofia's mutex.",
     lambda r, src: sip_codec_lock(r)),
    ("sofia-codec-write-then-sofia-mutex",
     "sofia_receive_message takes the session's codec_write_mutex, then tech_pvt->sofia_mutex (mod_sofia.c "
     "1604-1605). Every mod_sofia site that takes both takes codec_write first (1416, 1604, 1642, 2486). "
     "Helgrind prints no 'established by' block: it implies the reverse order through some other lock, which "
     "is not identified. Here the message is the hard mute that switch_core_media_bug_add sends; stock bug "
     "users (uuid_record, displace) and mod_conference's hard mute send the same one.",
     lambda r, src: sofia_codec_write_first(r)),
    ("bug-lock-after-originate-codec",
     "The originate read lock again (see originate-read-lock), here on the loopback leg's codec interface or "
     "its module (mod_loopback.c tech_init): helgrind still counts it held when the same event socket thread "
     "later write-locks a session's bug_rwlock in switch_core_media_bug_add. The other order is the session "
     "thread's read_frame copying the bug codec under bug_rwlock (switch_core_io.c 441, 450). The codec "
     "interface side is only read-locked; its only writers are unload's trywrlock and trywrlock_timeout, which "
     "never wait, so no cycle can block.",
     lambda r, src: bug_lock_after_originate_codec(r)),
    ("loopback-init-vs-conference-list",
     "mod_loopback's channel_on_init read-locks the new b leg with tryrdlock (mod_loopback.c 262), which "
     "gives up instead of waiting. The other lock is a conference's member_mutex (mod_conference.c 3723), "
     "taken by conference_jlist (1413) for the json_list query that tap start sends (seeded_mute_state) and "
     "by conference_member_itterator. conference_jlist takes no session lock under member_mutex. Helgrind "
     "shows the session lock at its latest acquisition, in channel_on_init.",
     lambda r, src: loopback_init_vs_conference_list(r)),
    ("loopback-flags-word",
     "A real race inside FreeSWITCH's mod_loopback, on loopback legs only. Its tech_pvt->flags word is read "
     "without a lock in channel_receive_message (mod_loopback.c 1129, TFLAG_RUNNING_APP) and changed by plain "
     "read-modify-writes in channel_on_routing (415, 423) next to locked ones (992, TFLAG_WRITE on the other "
     "leg). The module writes nothing there: bug add's hard mute is a message to the channel.",
     lambda r, src: loopback_flags(r)),
    ("stale-history-in-sofia-stdio",
     "Not a module access. sofia-sip's su_random64 freads one shared /dev/urandom FILE from every thread with "
     "no pthread lock (su_uniqueid.c); glibc's own FILE lock orders them, and helgrind cannot see it. The "
     "shown write is from the block's earlier life as a tap_t (47760 bytes; a 4096-byte stdio buffer reuses "
     "part of it): helgrind's malloc handler records no access and it does not track the read() that fills "
     "the buffer, so its history lookup returns the newest write to the address from any lifetime (hg_main.c "
     "evh__new_mem_heap, track_post_mem_write NULL; libhb_core.c libhb_event_map_lookup). A wipe after the "
     "buffer was allocated would need a freed tap, and tap_discard's free(t) would then be a double free, "
     "which memcheck fails on.",
     lambda r, src: stale_history_in_sofia_stdio(r)),
    ("module-try-read-lock",
     "The service thread holds a read lock on the module while taps exist (tap_ws.c module_lock) and takes it "
     "with tryrdlock, which never waits. The other side is FreeSWITCH's PROTECT_INTERFACE read lock on an API "
     "call (stop from a second event socket). Writers of these locks are only unload's trywrlock and "
     "trywrlock_timeout (switch_loadable_module.c), which never wait either, so no cycle can block.",
     lambda r, src: module_try_lock(r)),
    ("api-lock-then-locate",
     "switch_api_execute holds the API interface read lock for the whole command, and a command that names a "
     "call locates it (session hash mutex, then the session tryrdlock). The interface lock is only write-taken "
     "by unload's trywrlock_timeout, which waits for nothing while it holds it, so the order cannot deadlock. "
     "The same holds for the module's own read lock (PROTECT_INTERFACE's parent lock, and module_lock's "
     "tryrdlock). Seen when a stop comes from a second event socket.",
     lambda r, src: api_lock_then_locate(r)),
    ("locate-hash-then-session",
     "switch_core_session_perform_locate takes the session hash mutex, then the session's read lock with "
     "tryrdlock. Every session lock FreeSWITCH takes under the hash mutex is a tryrdlock "
     "(switch_core_session.c), so a thread holding it never waits for a session and the order cannot deadlock. "
     "Seen when a stop from a second event socket locates the call.",
     lambda r, src: locate_order(r)),
    ("codec-interface-unlock-elsewhere",
     "switch_core_codec_init read-locks the codec interface and its module (PROTECT_INTERFACE) on the session "
     "thread that first needs the media bug codec; switch_core_media_bug_remove destroys that codec, and "
     "UNPROTECT_INTERFACE read-unlocks them, on the thread that removes the last bug (a stop from the API). A "
     "read unlock only drops a reader count, so another thread may do it; FreeSWITCH does the same for any API "
     "bug removal. The module only calls switch_core_media_bug_remove.",
     lambda r, src: codec_unlock_elsewhere(r)),
    ("vg-kept-module-pool",
     "The service thread's pool comes from the module pool (tap_ws_start). With -vg FreeSWITCH keeps module "
     "pools at shutdown (switch_loadable_module.c do_shutdown, SCF_VG), so memcheck calls it possibly lost.",
     lambda r, src: "possibly lost" in r.head and [f.fn for f in r.causes[0][1][:5]] ==
     ["malloc", "allocator_alloc", "fspr_pool_create_ex", "fspr_thread_create", "tap_ws_start"]),
]


def split(text):
    lines = [re.sub(r"^==\d+== ?", "", l) for l in text.splitlines()]
    helgrind = any(l.startswith("Helgrind,") for l in lines[:3])
    if helgrind:
        sep = re.compile(r"^(-{20,}\s*$|---Thread-Announcement)")
    else:
        sep = re.compile(r"^\s*$")
    out, cur = [], []
    for line in lines:
        if sep.match(line):
            out.append(cur)
            cur = [line] if line.startswith("---Thread") else []
        else:
            cur.append(line)
    out.append(cur)
    return [Report(c, helgrind) for c in out if c and not c[0].startswith("---Thread")]


def main(log, src):
    text = Path(log).read_text(errors="replace")
    if "ERROR SUMMARY" not in text:
        print(f"vg_gate: {log} has no ERROR SUMMARY; valgrind did not finish")
        return 1
    if not any(Frame(m).ours for m in (FRAME.match(re.sub(r"^==\d+== ?", "", l)) for l in text.splitlines()) if m):
        print(f"vg_gate: no module frame in {log}; the module did not run, or the log format changed")
        return 1
    known, bad = {}, []
    for r in split(text):
        if any(MEMORY_ERROR.match(line) for line in r.lines):  # memcheck may put "Thread N:" above it
            bad.append(r)
            continue
        if not r.ours():
            continue
        rule = next((name for name, _, test in KNOWN if test(r, src)), None)
        if rule:
            known[rule] = known.get(rule, 0) + 1
        else:
            bad.append(r)
    for r in bad:
        print("---- a memory error, or involves the module and is not a known report:\n" + r.text())
    print(f"vg_gate: {len(bad)} unknown, known: {known or 'none'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:3]))
