# Changelog

## 0.2.0 (unreleased)

### Added

- Listen-only tap that streams call audio from FreeSWITCH to a WebSocket receiver.
- The `audio-tap.v1` protocol ([docs/PROTOCOL.md](docs/PROTOCOL.md)), and an `audio.drachtio.org` mode for receivers written for mod_audio_fork.
- Stereo, mono and mixed audio at 8, 16, 24 or 48 kHz.
- TLS 1.2+, mTLS and bearer tokens. The config token goes only to `default-url`'s origin. A start that does not get it logs one warning, and only if the tap starts.
- `auth-bearer-file` and `cred-file`: the secret in a file, checked like the client key and read again at every reload. A param and its `-file` form cannot both be set.
- HTTP Basic from the config: `cred` and `auth-scheme`. `cred` goes only to `default-url`'s origin and only over `wss://`. A per-start bearer replaces it.
- A critical log line if the libwebsockets service loop fails and its thread ends. Later starts are refused.
- Reconnect with backoff, and resume with `last_seq`.
- Pause and resume, plus DTMF and hold events.
- While mod_conference holds a member muted or on hold, the tap sends silence for that call's own audio and the events `mute` and `unmute` ([limits](docs/LIMITS.md#mute-and-hold-in-a-conference)). A `mixed` tap now mixes the two sides in the module, with FreeSWITCH's own formula.
- A tap start on a conference member asks mod_conference whether the member is muted or held. This covers mutes and holds made before the start: before the module loaded or reloaded, on a silent join, or with their events suppressed.
- The `audio_tap` API command and dialplan application, `audio_tap::*` events, `status` and `stats`.
- A test receiver, `test/receiver.py`.
- A Prometheus exporter for `audio_tap stats`, `contrib/audio_tap_exporter.py` ([docs/REFERENCE.md](docs/REFERENCE.md#metrics)).
- The `stats` fields `connected_taps`, `disconnects`, `mutes_applied`, `unmutes_applied` and `frames_silenced`, `muted` in `status`, and example alert rules ([docs/REFERENCE.md](docs/REFERENCE.md#what-to-alert-on)).
- `give-up-ms`: a tap stops with reason `receiver_lost` when its receiver stays unreachable that long. It fires `audio_tap::give_up` first, and `stats` counts `give_ups`. The default is 60000 and the range 1000 to 86400000: a tap never retries forever. A connection ends the outage only after it stays open for 10 s, so a receiver that accepts and drops at once does not reset the budget. The start option `give_up_ms` overrides it for one tap.
- `give-up-on-permanent-error` (default true, and the start option `give_up_on_permanent_error`): a 401 or 403 answer to the upgrade, or a server certificate that fails its checks, stops the tap at the first attempt with reason `error` and state `failed`, and fires `audio_tap::give_up`. A refused subprotocol, other statuses and network errors are retried. A tap never ends or changes the call.
- `audio_tap::give_up` and `audio_tap::stopped` carry the headers `Reason` and `State`. `stop_reason` is always one of `hangup`, `api`, `server`, `shutdown`, `receiver_lost` or `error`. The text given to `audio_tap stop` still reaches the receiver and the body of `stopped`, but the variable and the header say `api` ([docs/REFERENCE.md](docs/REFERENCE.md#stop-reasons)).
- The channel variables `audio_tap_<name>_state` and `audio_tap_<name>_stop_reason`, so the dialplan can see a tap fail ([docs/REFERENCE.md](docs/REFERENCE.md#channel-variables)).
- `make check` runs the unit tests, lint and the integration test. Lint includes shellcheck.
- `make asan` runs the integration test against an AddressSanitizer and UndefinedBehaviorSanitizer build.
- `make verify` runs every gate in turn and stops at the first failure.
- The `make valgrind` gate also fails on any invalid read, write or free and any mismatched free, even outside the module. Memcheck tracks where uninitialised values come from, on an `-O1` build. The run also covers bad receivers, reconnects and a stop against hangup race.
- SPDX licence lines in the build files and test scripts, and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- `max-taps` defaults to 200, the most taps measured in real time ([docs/LIMITS.md](docs/LIMITS.md#capacity)).
- `make valgrind` and `make helgrind` fail on any report that involves the module and is not a known one. Each known report has a rule with its reason in `test/integration/vg_gate.py`.
- An integration test of the system trust store: with no `ssl-cacert-file`, a receiver from a trusted CA connects and an untrusted one is refused.
- A TLS setup guide, [docs/TLS.md](docs/TLS.md).
- Four lessons and three reference pages on how the module works inside, for C programmers ([docs/learn](docs/learn/README.md)).
- Integration tests over SIP: mod_sofia with two profiles on loopback. A 10 s tone call checked as over loopback. A hold and unhold from the far end, a ptime, codec and rate change mid-call, a start before answer. A reload that swaps TLS files while taps reconnect. A receiver on IPv6 loopback.
- `cred`, `auth-scheme` and the TLS file params `ssl-cacert-file`, `ssl-cert-path` and `ssl-key-path` take their names from FreeSWITCH 1.11.4 mod_json_cdr and mod_xml_cdr. The old `tls-*` names are unknown, so the module refuses to load with them.

### Fixed

- A pause or resume that found the event queue full could drop a queued `hold` or `unhold` alone. It now drops DTMF first, and drops hold events only in pairs.
- A tap start could discard queued inbound audio. `Containerfile` now applies [freeswitch#3248](https://github.com/signalwire/freeswitch/pull/3248) (commit `c13adcc`, not merged upstream) from a copy in `patches/`, so the build does not fetch that commit. The PR gives the cause: "`switch_core_media_bug_add()` unconditionally calls hard mute" and the handler then flushes "every time, even when the channel was never muted". Your own FreeSWITCH build needs the patch too.
- Call UUIDs over 36 characters were cut, so `pause` and `stop` by the real UUID failed and DTMF and hold events were missed. The limit is now FreeSWITCH's own, 256.
- Part of a server message left by a lost connection was joined to the next connection's first message.
- A dialplan start that could not copy its arguments started a tap to the default URL. It now does not start.
- Events no longer stall the network thread when FreeSWITCH's event queue is full. One module thread fires them from a queue of at most 4096 events and 16 MiB of bodies. A full queue drops new events and counts them in `stats` as `event_queue_dropped`. `stopped` and `give_up` may go over those caps by up to 20000 entries in all ([limits](docs/LIMITS.md#network-and-connections)).
- `server_message` events are capped across all taps (500 per second), and `stats` shows `network_thread_dead`.
- `wss://` to an IPv6 address now connects. libwebsockets cut the host at its first colon, so the certificate check always failed. The module now checks the address itself and still refuses a certificate that does not name it.
- Options text that failed to parse left copies of its token in freed memory. JSON is now checked strictly (RFC 8259) before cJSON sees it, so cJSON only parses text it accepts, and that tree is wiped. Control characters inside strings and lone surrogates are now refused.
- A reload that timed out answered `-ERR` but could still apply its TLS files later, and its config stayed in memory. It now changes nothing, and its config is wiped and freed.
- The client key, certificate and CA file are read from the file that was checked, not opened again by path. A FIFO given as any file param is refused at once instead of hanging the load or reload.
- A start whose media bug could not be added answered `-ERR`, yet its tap could connect to the receiver and fire `connect`, then `stopped`. A tap now connects only once its bug is added, and a refused start fires no event.
- `audio_tap reload` after the network thread failed waited 5 seconds and blamed a timeout. It now refuses at once and says the thread failed.
- Out of memory, `status`, `stats` and event bodies could come out with fields missing. `status` and `stats` now answer `-ERR out of memory`, and the event is not fired.
- A slow DNS lookup no longer stalls every tap. Host names are looked up on 4 threads of the module's own, and every new connection looks the name up again. The certificate check, SNI and Host header still use the name from the URL.

### Changed

- The test image's FreeSWITCH also gets four small fixes from `patches/` (`freeswitch-queue-size.patch`, `freeswitch-hostname.patch`, `freeswitch-pool-cleanup.patch`, `freeswitch-hard-mute.patch`). The first three fix data races that helgrind reports in FreeSWITCH (the event queue, the host name, a session pool). The last skips the hard mute off that a media bug attach sends to a leg that is not muted. A module build does not need any of them.

- A token or `cred` never goes over `ws://`. A start that brings a bearer (start options or `audio_tap_bearer`) to a `ws://` URL is refused with `-ERR`. Config load and reload fail when `auth-bearer` or `cred` is set with a `ws://` `default-url`. A start to another origin still runs without the config secret and logs a warning. Custom headers and the URL query are not checked.
- TLS 1.2 offers only ECDHE with AES-GCM or ChaCha20-Poly1305. A receiver limited to CBC suites or RSA key exchange can no longer connect over TLS 1.2. TLS 1.3 is unchanged.
- `audio_tap_bearer` counts only when set on the channel. A global variable of that name is ignored with a warning, as any event socket user can read it with `global_getvar`.

Security: [THREAT_MODEL.md](THREAT_MODEL.md). Known limits: [docs/LIMITS.md](docs/LIMITS.md).
