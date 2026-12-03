# SPDX-License-Identifier: MPL-2.0
"""Self-test of vg_gate.py on cut-down real reports: a planted leak and a planted race fail, known reports
pass. Runs before the gate in `make valgrind`. Usage: vg_gate_test.py"""
import contextlib
import io
import sys
import tempfile
from pathlib import Path

import vg_gate

MEMCHECK = "==1== Memcheck, a memory error detector\n==1== \n"
HELGRIND = "==1== Helgrind, a thread error detector\n==1== \n"
END = "==1== \n==1== ERROR SUMMARY: 1 errors from 1 contexts\n"

KEPT_POOL = """==1== 8,192 bytes in 1 blocks are possibly lost in loss record 77 of 82
==1==    at 0x488545C: malloc (vg_replace_malloc.c:446)
==1==    by 0x4A2D363: allocator_alloc (fspr_pools.c:300)
==1==    by 0x4A2E18F: fspr_pool_create_ex (fspr_pools.c:836)
==1==    by 0x4A32D9B: fspr_thread_create (thread.c:185)
==1==    by 0xA8FB7FB: tap_ws_start (tap_ws.c:1160)
==1==    by 0xA8F8447: mod_audio_tap_load (mod_audio_tap.c:1218)
==1==
"""
# planted: a malloc in start_tap whose pointer was overwritten
LEAK = """==1== 192 bytes in 3 blocks are definitely lost in loss record 46 of 84
==1==    at 0x488545C: malloc (vg_replace_malloc.c:446)
==1==    by 0xA4F679B: start_tap.constprop.0 (mod_audio_tap.c:572)
==1==    by 0xA4F77F3: tap_cmd (mod_audio_tap.c:1026)
==1==
"""
# synthetic: FreeSWITCH reads a block the module freed; only the free stack has a module frame
UAF = """==1== Invalid read of size 8
==1==    at 0x4917AD4: switch_buffer_inuse (switch_buffer.c:200)
==1==    by 0x49FA5E7: switch_ivr_play_file (switch_ivr_play_say.c:1665)
==1==  Address 0x9930068 is 8 bytes inside a block of size 64 free'd
==1==    at 0x488545C: free (vg_replace_malloc.c:990)
==1==    by 0xA4F679B: tap_free (tap_core.c:12)
==1==
"""
SEP = "==1== ----------------------------------------------------------------\n==1== \n"
# planted: an unlocked counter written on the API thread and the service thread
RACE = SEP + """==1== Possible data race during read of size 4 at 0x9930068 by thread #16
==1== Locks held: none
==1==    at 0x990678C: start_tap.constprop.0 (mod_audio_tap.c:571)
==1==    by 0x99077F3: tap_cmd (mod_audio_tap.c:1026)
==1==
==1== This conflicts with a previous write of size 4 by thread #10
==1== Locks held: none
==1==    at 0x990B144: tick (tap_ws.c:1010)
==1==    by 0x9909047: service_run (tap_ws.c:1031)
==1==  Address 0x9930068 is 0 bytes inside data symbol "planted_count"
==1==
"""
BUFFER_ID = SEP + """==1== Possible data race during write of size 4 at 0x4AD67B4 by thread #16
==1== Locks held: none
==1==    at 0x4917AD4: switch_buffer_create_dynamic (switch_buffer.c:139)
==1==    by 0x492EAEB: switch_core_media_bug_add (switch_core_media_bug.c:902)
==1==    by 0x9906BFF: start_tap.constprop.0 (mod_audio_tap.c:687)
==1==
==1== This conflicts with a previous write of size 4 by thread #18
==1== Locks held: 1, at address 0xA544C70
==1==    at 0x4917AD4: switch_buffer_create_dynamic (switch_buffer.c:139)
==1==    by 0x49FA5E7: switch_ivr_play_file (switch_ivr_play_say.c:1665)
==1==  Address 0x4ad67b4 is 0 bytes inside data symbol "buffer_id"
==1==
"""
ORIGINATE = SEP + """==1== Thread #16: lock order "0x73A33F0 before 0x7B3EA30" violated
==1==
==1== Observed (incorrect) order is: acquisition of lock at 0x7B3EA30
==1==    at 0x48920AC: pthread_rwlock_rdlock_WRK (hg_intercepts.c:2483)
==1==    by 0x49A55EB: switch_loadable_module_get_endpoint_interface (switch_loadable_module.c:2671)
==1==    by 0x49E2DCB: switch_ivr_originate (switch_ivr_originate.c:3054)
==1==
==1==  followed by a later acquisition of lock at 0x73A33F0
==1==    at 0x48906BC: mutex_lock_WRK (hg_intercepts.c:944)
==1==    by 0x49444D7: switch_core_session_perform_locate (switch_core_session.c:126)
==1==    by 0x99077AF: tap_cmd (mod_audio_tap.c:1018)
==1==
"""
# synthetic: the same, but the later lock is one the module takes itself
ORIGINATE_OURS = ORIGINATE.replace("switch_core_session_perform_locate (switch_core_session.c:126)",
                                   "tap_reg_add (tap_reg.c:60)")

CASES = [
    ("kept pool passes", MEMCHECK + KEPT_POOL + END, 0),
    ("planted leak fails", MEMCHECK + KEPT_POOL + LEAK + END, 1),
    ("free by the module, read by FreeSWITCH fails", MEMCHECK + UAF + END, 1),
    ("buffer_id race passes", HELGRIND + BUFFER_ID + SEP + END, 0),
    ("planted race fails", HELGRIND + BUFFER_ID + RACE + SEP + END, 1),
    ("originate read lock passes", HELGRIND + ORIGINATE + SEP + END, 0),
    ("module lock after originate read lock fails", HELGRIND + ORIGINATE_OURS + SEP + END, 1),
    ("no module frame fails", MEMCHECK + END, 1),
    ("no ERROR SUMMARY fails", MEMCHECK + KEPT_POOL, 1),
]


def main():
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        for name, log, want in CASES:
            path = Path(tmp) / "log"
            path.write_text(log)
            with contextlib.redirect_stdout(io.StringIO()):
                got = vg_gate.main(str(path), tmp)  # empty source dir: the line-reading rules never match
            if got != want:
                print(f"vg_gate_test: FAIL {name}: exit {got}, want {want}")
                failed += 1
    print(f"vg_gate_test: {len(CASES) - failed} of {len(CASES)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
