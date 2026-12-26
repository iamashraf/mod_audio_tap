# Known limits

The known limits of mod_audio_tap 0.2.0. The Evidence column says how each limit was found. Code means it was read in the source. Test means a unit or integration test covers it.

## Capacity

`make load` measured this on arm64, in a shared 10-CPU virtual machine, with 16 kHz stereo over `wss://` and 60 s of steady load per level. Measure your own hardware before you size production.

| Taps | Pace (1.0 is real time) | Pace with an empty media bug | Dropped while steady | Network thread, share of one core |
|---|---|---|---|---|
| 50 | 0.99 | 1.00 | 0 | 15 to 24% |
| 200 | 1.00 | 1.00 | 0 | 40 to 46% |
| 500 | 0.85 to 0.90 | 0.96 to 0.97 | 0 | 58 to 61% |

- Real-time capacity is shown up to 200 taps, so `max-taps` defaults to 200. To allow more, set `max-taps` in `audio_tap.conf.xml` (up to 10000) and run `make load` with your own levels in `LOAD_CASES` first.
- At 500, FreeSWITCH ran slow even with an empty media bug, and tapped calls ran slower still.
- Starve the machine of CPU and taps drop audio. One of three 500-tap runs on a starved machine dropped many frames and reconnected.
- Each tap added about 0.7 MB of memory.
- With 200 taps, a 3 s receiver outage plus reconnect took 7 to 8 s to recover. Audio beyond the buffer was dropped.

## Network and connections

| Limit | Impact or workaround | Evidence |
|---|---|---|
| Host names are looked up on 4 resolver threads. A hung lookup keeps its thread until the resolver gives up (`resolv.conf` timeout and attempts). While all 4 are hung, lookups of other names wait, time out and retry. IP addresses never wait. | Use a local resolver with short timeouts, or IP addresses. | Code, Test |
| `connect-timeout-ms` applies to the DNS lookup, then again to the connect. An attempt to a host name can take about twice it. A tap whose lookup takes longer fails with `dns timeout` and retries with backoff. | Raise `connect-timeout-ms` for slow resolvers. Allow twice it when sizing waits. | Code, Test |
| `unload` waits for a lookup that is in progress, because the lookup runs this module's code. | Up to the resolver's timeout. | Code, Test |
| For `wss://` to an IPv6 address, libwebsockets sends `[` as the TLS server name (SNI). It cuts the host at its first colon. The module still checks the certificate against the address. | A receiver that picks its certificate by SNI sees no usable name, as for any IP address. | Code, Test |
| A tap gives up after `give-up-ms` (default 60 s) without a receiver. No setting retries forever. | A receiver outage longer than that ends the tap with reason `receiver_lost`. The call goes on without it: start again on `audio_tap::give_up`. | Code, Test |
| At most 20 connection attempts per minute per tap. | A receiver that accepts and drops at once does not get a flood of attempts. | Code |
| One network thread (libwebsockets built with `LWS_MAX_SMP=1`) serves every tap: connect, TLS, send and receive. | A slow step on it delays all taps. It cannot use a second core. The [capacity](#capacity) table shows its load: 40 to 46% of one core at 200 taps, 58 to 61% at 500. | Code, Test: `make load` |
| One module thread fires every event, from a queue of at most 4096 events and 16 MiB of event bodies. | If FreeSWITCH's own event queue blocks, events reach listeners late, then the module's queue fills and new events are dropped and counted in `event_queue_dropped`. Audio and the network thread are not held up. `stopped` and `give_up` may exceed those caps by up to 20000 entries in all, two for each of the 10000 taps `max-taps` allows. Beyond that they are dropped and counted too. `Event-Date-Timestamp` is the time the event thread fires the event, so under a backlog it lags the moment the module raised it. An unload fires what is queued first, so it waits as long as FreeSWITCH stays blocked. | Code, Test: queue unit tests (the extra cap too), and a test that holds one event for 3 s while frames keep flowing. The full queue is not tested with FreeSWITCH. |

## Audio

| Limit | Impact or workaround | Evidence |
|---|---|---|
| No resend. `last_seq` is the last frame written, not the last one received. | Frames in flight when a connection breaks are lost. In the drop test, audio resumed right after `last_seq`. | Code, Test |
| Stop sends at most 1 s of queued audio, within 2 s. | The rest counts as `frames_dropped`. | Code, Test |
| Packets too large for the tap's buffer, or a stereo codec in a mono or `mixed` tap, are dropped. | Counted in `format_errors`. | Code |
| While the far end holds a SIP call, FreeSWITCH gives the tap no audio. | The stream skips the held time and `ts_ms` stops. Hold and unhold can carry the same `ts_ms`. | Test |
| A start on a channel that is not answered yet pre-answers it. FreeSWITCH does this when it adds a media bug. | Start taps after answer. | Code, Test |
| Without [freeswitch#3248](https://github.com/signalwire/freeswitch/pull/3248), a start discards inbound audio still queued on the call. | Apply the patch ([build guide](BUILD.md#freeswitch-version-and-patch)). The PR: "attaching a media bug to an already-flowing leg drops audio". | Code, Test |

## Events and pause

| Limit | Impact or workaround | Evidence |
|---|---|---|
| At most 20 `server_message` events per tap per second, and 500 per second across all taps. | The rest count in `server_events_dropped`. The caps count events, not bytes: 500 events at `max-message-bytes` 65536 (default) are about 32 MB/s, at 1 MiB about 500 MB/s. Events waiting to be fired are capped separately, at 16 MiB of bodies ([event queue](#network-and-connections)): that is 256 messages of 65536 bytes, or 16 of 1 MiB. Over that, new events are dropped and counted in `event_queue_dropped`. Lower `max-message-bytes` if event subscribers are slow. | Code, Test |
| DTMF and hold events reach at most 16 taps on one call. | Taps beyond that get none. | Code |
| At most 64 events wait per tap. When 64 wait, a new DTMF, hold or unhold is dropped. A pause, resume, mute or unmute always gets in. | A dropped hold is not reported, nor is its unhold. A dropped unhold leaves the receiver showing the call as held until a later unhold arrives. | Code, Test |
| A pause, resume, mute or unmute that finds 64 waiting drops the oldest DTMF. With none, it drops the two oldest hold or unhold events. With fewer than two, the two oldest mute or unmute events. Else the oldest pause or resume. | The receiver can miss a whole hold or mute, or see a `resume` without its `pause`. | Code, Test |
| Frames captured before a pause may still be sent after it. | Pause a moment before the sensitive part. | Code |
| Pause applies to DTMF events when they arrive, not when the key was pressed. | A digit pressed just before resume can be sent after it. | Code |

## Mute and hold in a conference

Tests named here are in `test/integration/test_conference.py`. Those named `known_gap` assert the limit, so they fail if it changes.

**For compliance, the application must pause the tap before it mutes the member.** The tap learns of a mute after the fact, and some mutes it never learns of.

A start on a conference member asks mod_conference for its state with `conference <name> json_list compact`. So a tap started after a mute or hold is silent from `ts_ms` 0. Event socket listeners see that command as an `API` event. If the conference gives no answer, the start still works and uses what events have told the module.

| Limit | Impact or workaround | Evidence |
|---|---|---|
| The tap learns of a mute from an event. Audio read before the event arrives is not silenced. | In 3 runs of 20 trials, the last speech heard was sent 8 to 40 ms **before** the mute command when idle. Under 20 busy processes it was 13 to 53 ms before (10 CPUs, one arm64 VM). Nothing sent after the command got through. This is not a bound: an event delayed longer than the media queue would leak. | Test: `known_gap_leak_after_mute` |
| `suppress-events` with `mute-member` or `hold-member` also hides `unmute` or `unhold`. The tap learns of changes only at a tap start. | A mute after the start leaves real audio in the tap. A member muted at the start stays silent after unmute. Both last until another event or tap start on the call. Do not suppress them. | Test: `known_gap_suppressed_mute_events` |
| A tap start on a member waits for conference locks. FreeSWITCH can hold them while it fires an event, and firing waits when the event queue is full. | A start from an in-process event handler (such as a Lua hook) could deadlock if the queue is full. Start taps with `bgapi` or the event socket from such handlers. | Code |
| `suppress-events` with `del-member` hides that a member left. | A member who leaves while muted stays silent in the tap for the rest of the call. | Test: `known_gap_suppressed_del_member` |
| A member who joins muted with `conference_silent_entry` sends no `add-member`. A tap started before the member is in the conference has nothing to ask. | That tap carries real audio until another event or tap start says muted. Start the tap after the join. | Code. A start after the join is silent: test `silent_entry_joined_muted` |
| `conference relate <a> <b> nospeak` is not a mute. | The tap carries the audio that `<b>` does not hear. | Test: `known_gap_relate_nospeak` |
| Only this module's taps are silenced. `uuid_record`, eavesdrop and other media bug modules are not. | A recording of a muted member holds real audio. | Test: `known_gap_uuid_record_of_a_muted_member` (record). Code for the rest. |
| FreeSWITCH behaviour: any media bug clears the hard mute that mod_conference set on the RTP stream. A later hard mute is refused, and removing the bug does not restore it. | The conference still leaves the member out of the mix. Other readers of the call get real audio. | Test: `known_gap_a_media_bug_clears_the_hard_mute` |
| Mute belongs to one call UUID. A tap on the other leg of a loopback pair is not muted. | It carries the same speech on its `agent` channel. Tap the member's own leg. | Test: `known_gap_loopback_far_leg` |
| A conference member that is a loopback leg running the app: mod_loopback passes the member's hard mute to the leg bridged to the other half of the pair. Tapping the member leg clears that far leg's hard mute. | FreeSWITCH behaviour with any media bug. The member leg's tap is silent. A tap on the far leg is not muted and carries the speech. | Test: `known_gap_tap_on_a_loopback_member_unmutes_the_far_leg` |
| A transfer to another conference unmutes the member in FreeSWITCH. | The tap follows: it sends `unmute`. | Test: `transfer_between_conferences_while_muted` |
| Only mod_conference mute and hold are followed. | `uuid_audio ... mute` silences the tap too, with no event. SIP hold is reported as `hold`. | Test: `uuid_audio_mute_is_silent_without_an_event` |
| The module follows conference mute and hold events from module load, tapped or not. This is so a tap that starts later knows the state. | Each event costs a session lookup and a short lock. Once per call and module load, it also takes a small allocation in the session pool, which stays until the call ends. Talking events are ignored first. | Code |

## Configuration and lifecycle

| Limit | Impact or workaround | Evidence |
|---|---|---|
| Open connections keep their old TLS files until they reconnect. | A reload does not cut live taps. | Code |
| A reload that times out (5 s) answers `-ERR`. It changes nothing, and its config is wiped once the service thread is done with it. | Run the reload again. | Code. The test that forced it relied on lookups running on the service thread. They no longer do, so this path is not tested now. |
| An unload that leaves a media bug attached keeps the module in memory. At FreeSWITCH shutdown the refusal is not honoured, and the module's threads can still run while the core stops. | A later `load` is refused. Restart FreeSWITCH. | Code |
| A reload reads the TLS files on the network thread. | Slow storage stalls every tap for as long as the read takes. Keep the files on local disk. | Code |
| Buffers have no total limit. Each tap's audio ring holds `buffer-seconds` x rate x channels x 2 bytes. Each tap also holds a receive buffer of `max-message-bytes` + 1, allocated on the first message from the receiver. `max-taps` bounds the count. | Worst case with every setting at its maximum: 60 s x 48000 x 2 x 2 = 11.5 MB ring, plus 1048577 bytes (about 1 MiB) receive buffer, is about 12.6 MB per tap. At the default `max-taps` of 200 that is about 2.5 GB. With the default `max-message-bytes` of 65536 the receive buffer is 64 KiB. | Code |
| `unload -f mod_audio_tap` while an `audio_tap` API call runs is unsafe. FreeSWITCH waits 10 ms for the call, then unloads the code under it. | Use `unload` without `-f`. It refuses while the module is in use. | Code |
| `auth-bearer-file` and `cred-file` keep the secret out of the config and away from the event socket. Anyone who can act as the FreeSWITCH user can still read the file. Anyone who can edit the config and reload can point it at another file. | Protect the FreeSWITCH user and the config. | Code |
| An encrypted client key is refused. | Use an unencrypted key in a protected directory. | Code |
| The config `auth-bearer` and `cred` match hosts as written, so `localhost` and `127.0.0.1` differ. | Write the host in the start URL as in `default-url`. | Code, Test |
| A tap on a loopback leg hits a race inside FreeSWITCH's mod_loopback: its flags word is read and changed without a common lock. Start's hard mute reads it. | No module data is involved. The tap works; the race is FreeSWITCH's. | helgrind (`loopback-flags-word` in `vg_gate.py`) |

## Secrets

| Limit | Impact or workaround | Evidence |
|---|---|---|
| FreeSWITCH sends API arguments to every event socket listener, logs dialplan arguments, and puts channel variables in events and CDRs. | A bearer or header passed that way leaks. Use the config `auth-bearer` or `cred`. | Test (API arguments only) |
| A running tap keeps the token or `cred` it started with. A reload that changes or removes them does not reach it. | Stop and start the tap to drop an old secret. | Code |
| The URL path is not hidden in logs, events or `status`. The query is. | Never put a token in the path. | Code |
| Over `ws://`, custom `headers` and the URL query go in clear text. Only bearer tokens and `cred` are kept off `ws://`. | Put secrets in a bearer or `cred`, or use `wss://`. | Code, Test |
| Options text is wiped, refused or not, except when cJSON runs out of memory halfway through a parse, and except the caller's own copy (API argument, channel variable). | A memory dump may hold them. | Code, Test |
| `stopped` and `give_up` events can still be dropped: past the extra slots the event queue keeps for them, or when `malloc` fails. The channel variables are still set. | Watch `event_queue_dropped` in `stats`. Read `audio_tap_<name>_state` when an event may be missing. | Code |
| Each tap state change adds a FreeSWITCH session lookup and variable writes on the network thread. The cost is not measured. | Many taps that flap together make that thread slower. | Code |
| The libwebsockets log level and log function are process wide. | Another module using libwebsockets shares them. | Code |
