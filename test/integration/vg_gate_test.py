# SPDX-License-Identifier: MPL-2.0
"""Self-test of vg_gate.py on cut-down real reports: a planted leak, memory errors and a planted race fail, known
reports pass. Runs before the gate in `make valgrind`. Usage: vg_gate_test.py"""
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

def stack(desc, *frames):
    """desc, then frames given as "function file line", innermost first."""
    out = [f"==1== {desc}"]
    for i, frame in enumerate(frames):
        fn, file, line = frame.split()
        out.append(f"==1==    {'by' if i else 'at'} 0x{i + 1:07X}: {fn} ({file}:{line})")
    return "\n".join(out) + "\n==1==\n"


BUG_ADD = ("switch_core_media_hard_mute switch_core_media.c 12402",
           "switch_core_media_bug_add switch_core_media_bug.c 1021", "start_tap mod_audio_tap.c 693")
SOFIA = ("mutex_lock_WRK hg_intercepts.c 944", "sofia_receive_message mod_sofia.c 1604") + BUG_ADD
READ_RTP = stack("This conflicts with a previous write of size 4 by thread #18",
                 "reset_jitter_seq switch_rtp.c 1727", "switch_rtp_zerocopy_read_frame switch_rtp.c 8671")
RTP_FLUSH = SEP + stack("Possible data race during write of size 4 at 0x9930068 by thread #16",
                        "rtp_flush_read_buffer switch_rtp.c 5814", *BUG_ADD) + READ_RTP
ORDER = SEP + '==1== Thread #16: lock order "0x1 before 0x2" violated\n==1==\n'
TRY = "pthread_rwlock_tryrdlock_WRK hg_intercepts.c 2640"
SESSION_ORDER = (ORDER
                 + stack("Observed (incorrect) order is: acquisition of lock at 0x2", TRY,
                         "switch_core_session_perform_locate switch_core_session.c 135", "tap_cmd mod_audio_tap.c 1039")
                 + stack(" followed by a later acquisition of lock at 0x1", *SOFIA)
                 + stack("Required order was established by acquisition of lock at 0x1",
                         "mutex_lock_WRK hg_intercepts.c 944", "switch_core_session_write_frame switch_core_media.c 15884")
                 + stack(" followed by a later acquisition of lock at 0x2", TRY,
                         "switch_core_session_read_lock_hangup switch_core_rwlock.c 126"))
CODEC = ("pthread_rwlock_rdlock_WRK hg_intercepts.c 2483",
         "switch_loadable_module_get_codec_interface switch_loadable_module.c 2755")
CODEC_ORDER = (ORDER
               + stack("Observed (incorrect) order is: acquisition of lock at 0x2", *CODEC,
                       "switch_ivr_originate switch_ivr_originate.c 3054")
               + stack(" followed by a later acquisition of lock at 0x1", *SOFIA)
               + stack("Required order was established by acquisition of lock at 0x1",
                       "mutex_lock_WRK hg_intercepts.c 944", "sofia_receive_message mod_sofia.c 1417")
               + stack(" followed by a later acquisition of lock at 0x2", *CODEC))
# real (m3): codec_write then sofia_mutex inside one hard mute, with no 'established by' block
SOFIA_PAIR = (ORDER + stack("Observed (incorrect) order is: acquisition of lock at 0x2", *SOFIA)
              + stack(" followed by a later acquisition of lock at 0x1", "mutex_lock_WRK hg_intercepts.c 944",
                      "sofia_receive_message mod_sofia.c 1605", *BUG_ADD))
# synthetic: the second lock is taken by the module
SOFIA_PAIR_OURS = SOFIA_PAIR.replace("sofia_receive_message (mod_sofia.c:1605)", "tap_reg_add (tap_reg.c:60)")
# real (m3): read_frame's bug lock then the bug codec copy, against originate's codec read lock then bug add
WRLOCK = "pthread_rwlock_wrlock_WRK hg_intercepts.c 2397"
READ_FRAME = ("switch_core_session_read_frame switch_core_io.c 441", "conference_loop_input conference_loop.c 849")
BUG_CODEC = (ORDER + stack("Observed (incorrect) order is: acquisition of lock at 0x2", WRLOCK, *READ_FRAME)
             + stack(" followed by a later acquisition of lock at 0x1", *CODEC,
                     "switch_core_codec_copy switch_core_codec.c 651", *READ_FRAME)
             + stack("Required order was established by acquisition of lock at 0x1", *CODEC,
                     "tech_init mod_loopback.c 169", "switch_ivr_originate switch_ivr_originate.c 3054")
             + stack(" followed by a later acquisition of lock at 0x2", WRLOCK,
                     "switch_core_media_bug_add switch_core_media_bug.c 977", "start_tap mod_audio_tap.c 782"))
# synthetic: the module write-locks the bug lock itself
BUG_CODEC_OURS = BUG_CODEC.replace("switch_core_media_bug_add (switch_core_media_bug.c:977)",
                                   "start_tap (mod_audio_tap.c:781)")
# real (m3): loopback's b leg tryrdlock, against tap start's conference json_list
LOOPBACK = (TRY, "switch_core_session_read_lock switch_core_rwlock.c 88", "channel_on_init mod_loopback.c 262")
JLIST = (ORDER + stack("Observed (incorrect) order is: acquisition of lock at 0x2", *LOOPBACK)
         + stack(" followed by a later acquisition of lock at 0x1", "mutex_lock_WRK hg_intercepts.c 944",
                 "conference_jlist mod_conference.c 1413", "switch_api_execute switch_loadable_module.c 3154",
                 "seeded_mute_state mod_audio_tap.c 94")
         + stack("Required order was established by acquisition of lock at 0x1", "mutex_lock_WRK hg_intercepts.c 944",
                 "conference_member_itterator conference_member.c 1696")
         + stack(" followed by a later acquisition of lock at 0x2", *LOOPBACK))
# synthetic: the module takes the conference mutex itself
JLIST_OURS = JLIST.replace("conference_jlist (mod_conference.c:1413)", "seeded_mute_state (mod_audio_tap.c:93)")


# real (run 1): loopback's flags word, read under bug add's hard mute, written by the leg's media thread
LOOP_FLAGS = (SEP + stack("Possible data race during read of size 4 at 0x8F857C8 by thread #20",
                          "channel_receive_message mod_loopback.c 1129",
                          "switch_core_session_perform_receive_message switch_core_session.c 931", *BUG_ADD)
              + stack("This conflicts with a previous write of size 4 by thread #22",
                      "channel_write_frame mod_loopback.c 992", "perform_write switch_core_media.c 7176")
              + stack(" Address 0x8f857c8 is 40 bytes inside a block of size 28,672 alloc'd",
                      "malloc vg_replace_malloc.c 446", "channel_outgoing_channel mod_loopback.c 1168"))
# synthetic: the module writes the word
LOOP_FLAGS_OURS = LOOP_FLAGS.replace("channel_write_frame (mod_loopback.c:992)", "start_tap (mod_audio_tap.c:781)")
# real (run 5): sofia's shared urandom FILE buffer, shown against tap_discard's wipe from the block's last life
STDIO = (SEP + stack("Possible data race during read of size 8 at 0x8F906E8 by thread #35",
                     "__GI_memcpy vg_replace_strmem.c 1151", "fread iofread.c 38", "su_random64 su_uniqueid.c 371")
         + stack("This conflicts with a previous write of size 8 by thread #14", "__GI_memset memset.S 120",
                 "__explicit_bzero_chk explicit_bzero_chk.c 34", "explicit_bzero string_fortified.h 72",
                 "tap_discard tap_ws.c 155", "tick tap_ws.c 1386")
         + stack(" Address 0x8f906e8 is 8 bytes inside a block of size 4,096 alloc'd",
                 "malloc vg_replace_malloc.c 446", "_IO_file_doallocate filedoalloc.c 101", "fread iofread.c 38",
                 "su_random64 su_uniqueid.c 371"))
# synthetic: a module write other than the wipe
STDIO_OURS = STDIO.replace("tap_discard (tap_ws.c:155)", "tick (tap_ws.c:1380)")


def invalid(head, thread=""):
    """A memory error with no module frame anywhere."""
    return thread + stack(head, "memcpy vg_replace_strmem.c 1", "switch_buffer_write switch_buffer.c 300") + "==1== \n"


# Real source lines, for the two rules that read them. The fixture file holds exactly these.
SOURCE = [
    "\tif (atomic_load(&t->finished)) { return SWITCH_FALSE; }",
    "\t\tatomic_fetch_add(&(t)->field, tap_count_n_); \\",
    "\tif (atomic_exchange_explicit(&n->queued, 1, memory_order_acq_rel)) { return 0; }",
    "\t\tn->wake_next = head;",
    "\t\ttap_node_t *next = n->wake_next;",
    "\t\tt->plain = 1;",
    "\tdone = n->api_refs == 0 && atomic_load_explicit(&n->released, memory_order_acquire) == TAP_HOLD_ALL &&",
    "\tatomic_store(&t->finished, t->plain);",
    "\tatomic_store(&t->finished, *flag);",
    "\topen += !(atomic_load(&all[i]->released) & TAP_HOLD_BUG);",
    "\t\tn->wake_next = head->wake_next;",
    "\t\tn->plain = n->wake_next;",
]


def line_race(a, b):
    """A race between two lines of the fixture, numbered from 1."""
    return HELGRIND + SEP + stack("Possible data race during read of size 4 at 0x1 by thread #1",
                                  f"one tap_x.c {a}") + stack(
        "This conflicts with a previous write of size 4 by thread #2", f"two tap_x.c {b}") + SEP + END


# real (final1/fin-8): locate's state read in read_lock against careful_set on the session thread
STATE_READ = ("switch_channel_get_state switch_channel.c 2244", "switch_core_session_read_lock switch_core_rwlock.c 89",
              "switch_core_session_perform_locate switch_core_session.c 135")
STATE_ALLOC = stack(" Address 0x8f79658 is 360 bytes inside a block of size 8,192 alloc'd", "malloc vg_replace_malloc.c 446",
                    "switch_core_session_request_uuid switch_core_session.c 2445")


def state_race(read, write):
    return (SEP + stack("Possible data race during read of size 4 at 0x8F79658 by thread #15", *read)
            + stack("This conflicts with a previous write of size 4 by thread #22", *write) + STATE_ALLOC)


CARE = ("careful_set switch_channel.c 2344", "switch_core_session_run switch_core_state_machine.c 607")
STATE = state_race(STATE_READ + ("tap_set_vars mod_audio_tap.c 212", "finish tap_ws.c 522"), CARE)
STATE_HANGUP = state_race(STATE_READ + ("tap_set_vars mod_audio_tap.c 212",),
                          ("switch_channel_perform_hangup switch_channel.c 3422", "switch_ivr_kill_uuid switch_ivr.c 1000"))
# synthetic: the same read, but the module writes the state
STATE_OURS = state_race(STATE_READ + ("tap_set_vars mod_audio_tap.c 212",), ("tick tap_ws.c 1380",))
# synthetic: the state read reached through a module call placed below locate
STATE_BELOW = state_race(("switch_channel_get_state switch_channel.c 2244", "switch_core_session_read_lock switch_core_rwlock.c 89",
                          "tap_set_vars mod_audio_tap.c 212", "switch_core_session_perform_locate switch_core_session.c 135"), CARE)
# synthetic: a read of the state by the module itself
STATE_MODULE_READ = state_race(("tap_state tap_ws.c 300",), CARE)


# real (m2 helgrind run): the session thread reads its flags word while a stop removes the bug on the API thread
SESSION_ALLOC = stack(" Address 0xdb1c260 is 80 bytes inside a block of size 36,864 alloc'd",
                      "malloc vg_replace_malloc.c 446",
                      "switch_core_session_request_uuid switch_core_session.c 2448")
FLAGS = (SEP + stack("Possible data race during read of size 4 at 0xDB1C260 by thread #55",
                     "switch_core_session_running switch_core_session.c 1505",
                     "switch_channel_perform_hangup switch_channel.c 3443")
         + stack("This conflicts with a previous write of size 4 by thread #20",
                 "switch_core_media_bug_remove switch_core_media_bug.c 1380", "remove_bug mod_audio_tap.c 517")
         + SESSION_ALLOC)
# synthetic: the same word written by the module itself
FLAGS_OURS = FLAGS.replace("switch_core_media_bug_remove (switch_core_media_bug.c:1380)", "remove_bug (mod_audio_tap.c:515)")

# real (stop from a second event socket): the service thread's module tryrdlock against an API call's read locks
API_LOCK = ("pthread_rwlock_rdlock_WRK hg_intercepts.c 2483",
            "switch_loadable_module_get_api_interface switch_loadable_module.c 2773",
            "switch_api_execute switch_loadable_module.c 3153")
MODULE_TRY = (ORDER + stack("Observed (incorrect) order is: acquisition of lock at 0x2", TRY,
                            "fspr_thread_rwlock_tryrdlock thread_rwlock.c 81", "module_lock tap_ws.c 1362",
                            "tick tap_ws.c 1385")
              + stack(" followed by a later acquisition of lock at 0x1", *API_LOCK))
# synthetic: the module waits for the lock instead
MODULE_WAIT = MODULE_TRY.replace("pthread_rwlock_tryrdlock_WRK", "pthread_rwlock_rdlock_WRK")
# real: the API interface read lock, then the stop's locate
API_LOCATE = (ORDER + stack("Observed (incorrect) order is: acquisition of lock at 0x2", *API_LOCK)
              + stack(" followed by a later acquisition of lock at 0x1", "mutex_lock_WRK hg_intercepts.c 944",
                      "switch_core_session_perform_locate switch_core_session.c 126", "remove_bug mod_audio_tap.c 515",
                      "request_stop mod_audio_tap.c 529"))
# synthetic: the later lock is the module's own
API_OURS = API_LOCATE.replace("switch_core_session_perform_locate (switch_core_session.c:126)",
                              "tap_reg_add (tap_reg.c:60)")

# real: the module read lock (shown at the service thread's tryrdlock), then the stop's locate
MODULE_LOCATE = (ORDER + stack("Observed (incorrect) order is: acquisition of lock at 0x2", TRY,
                               "fspr_thread_rwlock_tryrdlock thread_rwlock.c 81", "module_lock tap_ws.c 1362")
                 + stack(" followed by a later acquisition of lock at 0x1", TRY,
                         "switch_core_session_read_lock switch_core_rwlock.c 88",
                         "switch_core_session_perform_locate switch_core_session.c 135", "remove_bug mod_audio_tap.c 515"))
# real: the bug codec's interface lock released by the thread that removes the last bug
UNLOCK = SEP + """==1== Thread #55 unlocked lock at 0x7A24098 currently held by thread #42
==1==    at 0x48945B4: pthread_rwlock_unlock_WRK (hg_intercepts.c:2910)
==1==    by 0x494EDDF: switch_core_codec_destroy (switch_core_codec.c:964)
==1==    by 0x495F7F7: switch_core_media_bug_remove (switch_core_media_bug.c:1366)
==1==    by 0x99364D3: remove_bug (mod_audio_tap.c:517)
==1==
==1==  Lock at 0x7A24098 was first observed
==1==    at 0x4891BA4: pthread_rwlock_init_WRK (hg_intercepts.c:2251)
==1==    by 0x4A6CF1B: fspr_thread_rwlock_create (thread_rwlock.c:49)
==1==    by 0x49D2E2B: switch_loadable_module_create_interface (switch_loadable_module.c:3263)
==1==    by 0x49A9E43: core_pcm_load (switch_pcm.c:424)
==1==
"""
# synthetic: the module unlocks a lock it does not hold
UNLOCK_OURS = UNLOCK.replace("switch_core_codec_destroy (switch_core_codec.c:964)", "remove_bug (mod_audio_tap.c:516)")

# real: locate's own hash mutex, then its session tryrdlock
LOCATE = (ORDER + stack("Observed (incorrect) order is: acquisition of lock at 0x2", "mutex_lock_WRK hg_intercepts.c 944",
                        "switch_core_session_perform_locate switch_core_session.c 126", "remove_bug mod_audio_tap.c 515")
          + stack(" followed by a later acquisition of lock at 0x1", TRY,
                  "fspr_thread_rwlock_tryrdlock thread_rwlock.c 81",
                  "switch_core_session_read_lock switch_core_rwlock.c 88",
                  "switch_core_session_perform_locate switch_core_session.c 135", "remove_bug mod_audio_tap.c 515"))

CASES = [
    ("RTP flush under bug add fails (FreeSWITCH patch lost)", HELGRIND + RTP_FLUSH + SEP + END, 1),
    ("SIP session lock order passes", HELGRIND + SESSION_ORDER + SEP + END, 0),
    ("SIP session lock order that waits fails", HELGRIND + SESSION_ORDER.replace("tryrdlock", "rdlock") + SEP + END, 1),
    ("SIP codec lock order passes", HELGRIND + CODEC_ORDER + SEP + END, 0),
    ("SIP codec_write then sofia_mutex passes", HELGRIND + SOFIA_PAIR + SEP + END, 0),
    ("SIP pair with the module's own lock fails", HELGRIND + SOFIA_PAIR_OURS + SEP + END, 1),
    ("bug lock after originate codec lock passes", HELGRIND + BUG_CODEC + SEP + END, 0),
    ("bug lock taken by the module fails", HELGRIND + BUG_CODEC_OURS + SEP + END, 1),
    ("loopback tryrdlock against conference list passes", HELGRIND + JLIST + SEP + END, 0),
    ("conference mutex taken by the module fails", HELGRIND + JLIST_OURS + SEP + END, 1),
    ("loopback rdlock against conference list fails", HELGRIND + JLIST.replace("tryrdlock", "rdlock") + SEP + END, 1),
    ("loopback flags word under hard mute passes", HELGRIND + LOOP_FLAGS + SEP + END, 0),
    ("loopback flags word written by the module fails", HELGRIND + LOOP_FLAGS_OURS + SEP + END, 1),
    ("sofia stdio buffer against tap wipe passes", HELGRIND + STDIO + SEP + END, 0),
    ("sofia stdio buffer against another module write fails", HELGRIND + STDIO_OURS + SEP + END, 1),
    ("kept pool passes", MEMCHECK + KEPT_POOL + END, 0),
    ("planted leak fails", MEMCHECK + KEPT_POOL + LEAK + END, 1),
    ("free by the module, read by FreeSWITCH fails", MEMCHECK + UAF + END, 1),
    ("buffer_id race passes", HELGRIND + BUFFER_ID + SEP + END, 0),
    ("planted race fails", HELGRIND + BUFFER_ID + RACE + SEP + END, 1),
    ("originate read lock passes", HELGRIND + ORIGINATE + SEP + END, 0),
    ("module lock after originate read lock fails", HELGRIND + ORIGINATE_OURS + SEP + END, 1),
    ("invalid read without module frames fails", MEMCHECK + KEPT_POOL + invalid("Invalid read of size 8") + END, 1),
    ("invalid write fails", MEMCHECK + KEPT_POOL + invalid("Invalid write of size 1", "==1== Thread 3:\n") + END, 1),
    ("invalid free fails", MEMCHECK + KEPT_POOL + invalid("Invalid free() / delete / delete[] / realloc()") + END, 1),
    ("mismatched free fails", MEMCHECK + KEPT_POOL + invalid("Mismatched free() / delete / delete []") + END, 1),
    ("atomic on both sides passes", line_race(1, 3), 0),
    ("atomic through a macro passes", line_race(2, 1), 0),
    ("atomic against a plain write fails", line_race(1, 6), 1),
    ("plain read sharing an atomic line fails", line_race(7, 1), 1),
    ("plain read as an atomic argument fails", line_race(8, 1), 1),
    ("dereference as an atomic argument fails", line_race(9, 1), 1),
    ("indexed atomic address fails", line_race(10, 1), 1),
    ("wake_next handoff passes", line_race(4, 5), 0),
    ("wake_next line with a second access fails", line_race(11, 5), 1),
    ("wake_next line with another member fails", line_race(12, 5), 1),
    ("locate's state read against careful_set passes", HELGRIND + STATE + SEP + END, 0),
    ("locate's state read against a hangup write passes", HELGRIND + STATE_HANGUP + SEP + END, 0),
    ("locate's state read against a module write fails", HELGRIND + STATE_OURS + SEP + END, 1),
    ("state read with a module frame below locate fails", HELGRIND + STATE_BELOW + SEP + END, 1),
    ("module's own state read fails", HELGRIND + STATE_MODULE_READ + SEP + END, 1),
    ("session flags word on the session thread passes", HELGRIND + FLAGS + SEP + END, 0),
    ("session flags word written by the module fails", HELGRIND + FLAGS_OURS + SEP + END, 1),
    ("module tryrdlock against an API read lock passes", HELGRIND + MODULE_TRY + SEP + END, 0),
    ("module rdlock against an API read lock fails", HELGRIND + MODULE_WAIT + SEP + END, 1),
    ("API read lock then locate passes", HELGRIND + API_LOCATE + SEP + END, 0),
    ("API read lock then a module lock fails", HELGRIND + API_OURS + SEP + END, 1),
    ("module read lock then locate passes", HELGRIND + MODULE_LOCATE + SEP + END, 0),
    ("codec interface unlocked by the bug remover passes", HELGRIND + UNLOCK + SEP + END, 0),
    ("lock unlocked by the module fails", HELGRIND + UNLOCK_OURS + SEP + END, 1),
    ("locate's hash mutex then session tryrdlock passes", HELGRIND + LOCATE + SEP + END, 0),
    ("locate's hash mutex then a waiting session lock fails",
     HELGRIND + LOCATE.replace("tryrdlock", "rdlock") + SEP + END, 1),
    ("no module frame fails", MEMCHECK + END, 1),
    ("no ERROR SUMMARY fails", MEMCHECK + KEPT_POOL, 1),
]


def main():
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / "tap_x.c").write_text("\n".join(SOURCE) + "\n")
        for name, log, want in CASES:
            path = Path(tmp) / "log"
            path.write_text(log)
            with contextlib.redirect_stdout(io.StringIO()):
                got = vg_gate.main(str(path), tmp)
            if got != want:
                print(f"vg_gate_test: FAIL {name}: exit {got}, want {want}")
                failed += 1
    print(f"vg_gate_test: {len(CASES) - failed} of {len(CASES)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
