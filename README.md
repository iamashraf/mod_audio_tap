# mod_audio_tap

mod_audio_tap is a FreeSWITCH module that streams the audio of a live call to a WebSocket receiver, such as a speech-to-text or call analytics service. It is listen-only: it never plays audio into the call. It adds TLS, reconnect with resume, pause for sensitive moments, and events you can monitor.

## Status

- Version 0.1.0, not yet released. Built against FreeSWITCH 1.11.4 and libwebsockets 4.5.8 (`versions.env`).
- Passing at the last code change: `make unit` (with AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer), `make lint`, and `make integration` (39 passed, 2 skipped: the soak test and the probe-build test).
- Run during development but not rerun after the last code change: valgrind memcheck, helgrind, fuzzing, the soak test and the trivy image scan.
- Never run: amd64 (only arm64 Linux containers), real SIP calls (the tests use loopback channels), a codec or ptime change mid-call, a live unhold, a wall clock step, a production receiver written for mod_audio_fork, and a reload that changes TLS files while taps reconnect.
- No latency figures are published.

## Recording consent

The module plays no tone and gives no notice. Telling callers and getting their consent is your job.

## Quick start

These steps have not been run as written. The module has only been built inside the container image (`make image`).

1. Build and install the module (see [Build from source](#build-from-source)).
2. Start the test receiver with a throwaway certificate:

   ```sh
   python3 -m venv .venv
   .venv/bin/pip install --require-hashes -r test/requirements.txt
   sh test/pki/gen.sh pki
   .venv/bin/python test/receiver.py --cert pki/server.crt --key pki/server.key --port 9300
   ```

   It prints `LISTENING` when ready and writes one WAV file per connection to `receiver-out/`.
3. Set `tls-ca-file` to the absolute path of `pki/ca.crt` and run `audio_tap reload`. The FreeSWITCH user must be able to read that file.
4. Tap a live call and check it:

   ```sh
   fs_cli -x 'audio_tap <uuid> start wss://localhost:9300/'
   fs_cli -x 'audio_tap <uuid> status'
   ```

## Build from source

You need FreeSWITCH with its headers and `freeswitch.pc`, libwebsockets 4.5 or later built as below, OpenSSL headers, a C compiler and make.

```sh
make
sudo make install    # copies mod_audio_tap.so to FreeSWITCH's modulesdir
cp conf/autoload_configs/audio_tap.conf.xml /usr/local/freeswitch/conf/autoload_configs/
fs_cli -x 'load mod_audio_tap'
```

Add `<load module="mod_audio_tap"/>` to `modules.conf.xml` to load it at start. `make image` builds a container image with FreeSWITCH, libwebsockets and the module. That image has no SIP profiles and an empty dialplan, so it is for tests only.

### libwebsockets build requirements

| CMake option | Value | Why |
|---|---|---|
| `LWS_WITH_SSL` | `ON` (OpenSSL) | `wss://` |
| `LWS_WITH_HTTP_DIGEST_AUTH` | `OFF` | With it, a 401 that names an auth scheme stalls the connection. |
| `LWS_WITH_SYS_ASYNC_DNS` | `OFF` | In 4.5.8 it writes through freed memory when the context is created. |
| `LWS_MAX_SMP` | `1` (default) | The module runs one service thread. |

Only 4.5.8 has been tested. The `Containerfile` has the full set of options.

## Use

### API commands

| Command | Effect |
|---|---|
| `audio_tap <uuid> start <url\|default> [options-json]` | Starts a tap on the channel. |
| `audio_tap <uuid> stop [name] [reason]` | Stops a tap. The reason is up to 63 of `A-Z a-z 0-9 _ . : -` and defaults to `api`. |
| `audio_tap <uuid> pause [name]` | Stops sending audio and DTMF until resume. |
| `audio_tap <uuid> resume [name]` | Sends audio again. |
| `audio_tap <uuid> status [name]` | One tap as JSON. |
| `audio_tap stats` | Module totals as JSON. |
| `audio_tap version` | Prints `0.1.0`. |
| `audio_tap reload` | Reads the config again. |

`name` defaults to `default`. Commands answer `+OK`, JSON, or `-ERR <reason>`.

```
audio_tap <uuid> start wss://rx.example:9443/tap {"name":"stt","mix":"mono-caller","metadata":{"queue":"sales"}}
```

### Dialplan application

`audio_tap` takes the same `<url|default> [options-json]` as `start`. Errors go to the log; the call goes on.

```xml
<action application="set" data="audio_tap_options={&quot;name&quot;:&quot;app&quot;}"/>
<action application="audio_tap" data="wss://rx.example:9443/tap"/>
```

### Start options

All fields are optional. The JSON must be one object of at most 16384 bytes. Unknown or repeated fields are refused.

| Field | Values | Default | Notes |
|---|---|---|---|
| `name` | up to 64 of `A-Z a-z 0-9 _ . -` | `default` | Unique per call. |
| `rate` | 8000, 16000, 24000, 48000 | 16000 | Resampled from the codec rate. |
| `mix` | `stereo`, `mono-caller`, `mono-agent`, `mixed` | `stereo` | Stereo: left is what FreeSWITCH reads from the channel (`caller`), right is what it writes to it (`agent`). |
| `subprotocol` | `audio-tap.v1`, `audio.drachtio.org` | `default-subprotocol` | |
| `metadata` | JSON object | `{}` | Sent in `start`. Keys must be unique; numbers must be below 2^53. |
| `headers` | object of strings | none | Up to 16. Names up to 64 token characters, values up to 1024 printable ASCII characters. |
| `auth` | `{"bearer":"<token>"}` | none | Up to 4096 printable ASCII characters, no spaces. |

`headers` refuses `Host`, `Authorization`, `Upgrade`, `Connection`, `Content-Length`, `Transfer-Encoding`, `Origin`, `TE`, `Expect` and `Sec-WebSocket-*`, in any case.

### Channel variables

Each value comes from the first source that has it:

- URL: the argument (unless it is `default`), then `audio_tap_url`, then `default-url`.
- Options: the argument, then `audio_tap_options`.
- Bearer: `auth.bearer`, then `audio_tap_bearer`, then the config `auth-bearer` (see [TLS and authentication](#tls-and-authentication)).

## Configure

Every parameter in `audio_tap.conf.xml` is optional.

| Parameter | Default | Range or values |
|---|---|---|
| `default-url` | none | A `ws://` or `wss://` URL. |
| `default-subprotocol` | `audio-tap.v1` | or `audio.drachtio.org` |
| `allow-insecure` | `false` | Allows `ws://`. |
| `tls-verify` | `true` | Only `true` is accepted. |
| `tls-ca-file` | system store | When set, the only trust anchor. |
| `tls-client-cert` | none | mTLS. Set together with `tls-client-key`. |
| `tls-client-key` | none | Unencrypted PEM. Must grant no permissions to other users. |
| `auth-bearer` | none | Printable ASCII, no spaces, up to 4096. |
| `connect-timeout-ms` | 3000 | 100 to 60000 |
| `ping-interval-s` | 15 | 1 to 3600 |
| `ping-timeout-s` | 30 | 2 to 7200, above `ping-interval-s` |
| `buffer-seconds` | 5 | 1 to 60 |
| `reconnect-min-ms` | 250 | 50 to 60000 |
| `reconnect-max-ms` | 4000 | 50 to 600000, not below `reconnect-min-ms` |
| `max-taps` | 500 | 1 to 10000 |
| `max-message-bytes` | 65536 | 256 to 1048576 |

An unknown, repeated or out-of-range parameter stops the module from loading. At `audio_tap reload`, it answers `-ERR` and keeps the old config. After a reload, new taps use the new values and new connections use the new TLS files.

## TLS and authentication

- `wss://` uses TLS 1.2 or later and checks the certificate and host name. These checks cannot be turned off.
- `tls-ca-file` replaces the system store, so only receivers signed by your CA are trusted.
- For mTLS, set `tls-client-cert` and `tls-client-key`. The key must be unencrypted PEM.
- `ws://` is refused unless `allow-insecure` is on. Each such start logs a warning.
- A bearer goes out as `Authorization: Bearer <token>` in the handshake.

The config `auth-bearer` goes only where `default-url` points:

- The start URL must have the same scheme, host and port. The path and query may differ.
- Hosts compare as written, ignoring case: `localhost` and `127.0.0.1` differ.
- Without `default-url`, the config token is never sent.
- A start to another origin still runs, without the token, and logs a warning.

Prefer the config token, set from the environment as the sample config shows. A token in start options or channel variables leaks (see [Limits](#limits)). Logs, events and `status` show the URL path, so never put a token in the path.

## Events

The module fires `CUSTOM` events with the headers `Unique-ID` and `Tap-Name` and a JSON body.

| Subclass | When | Body |
|---|---|---|
| `audio_tap::connect` | The first connection opens. | `url`, `subprotocol` |
| `audio_tap::reconnect` | A later connection opens. | `url`, `subprotocol` |
| `audio_tap::connect_failed` | An attempt fails before it opens. | `reason`, `retry_ms` |
| `audio_tap::disconnect` | An open connection is lost. | `reason` |
| `audio_tap::overrun` | Frames were dropped. At most once a second per tap. | `frames_dropped`, `new` |
| `audio_tap::server_message` | The receiver sent a message other than `stop`. At most 20 a second per tap. | The receiver's JSON, unchanged. |
| `audio_tap::stopped` | The tap ended. | `reason`, `frames_sent`, `frames_dropped` |

## Monitor

`status` gives `name`, `state` (`connecting`, `connected`, `reconnecting`, `stopping`, `stopped`), `paused`, `url`, `subprotocol`, `rate`, `channels`, `started_at`, `buffered_frames`, `last_error`, `last_ping_rtt_ms`, `frames_sent`, `bytes_sent`, `reconnects`, `server_messages` and the counters below. `stats` gives module totals of the same counters, plus `active_taps`, `taps_started`, `taps_refused`, `connect_failures`, `ping_timeouts`, `server_stops`, `format_errors`, and the time spent in the media callback (`media_calls`, `media_us_total`, `media_us_max`).

| Counter | Counts |
|---|---|
| `frames_dropped` | Audio frames lost: the buffer was full (oldest first), or they were still queued at stop. |
| `events_dropped` | DTMF and hold events lost when 64 were queued. |
| `dtmf_suppressed` | Digits pressed while paused. Never sent. |
| `server_events_dropped` | `server_message` events over the rate cap. |
| `invalid_server_messages` | Receiver messages that broke the limits in [PROTOCOL.md](docs/PROTOCOL.md). |
| `binary_rejected` | Binary messages from the receiver. Ignored. |
| `format_errors` | Packets the media thread could not convert. Dropped. In `stats` only. |

## Behaviour

```mermaid
stateDiagram-v2
    [*] --> connecting
    connecting --> connected
    connecting --> reconnecting: failed
    connected --> reconnecting: lost
    reconnecting --> connected
    connected --> stopping: stop or hangup
    connecting --> stopped: stop or hangup
    reconnecting --> stopped: stop or hangup
    stopping --> stopped
```

- **Buffering.** Each tap keeps `buffer-seconds` of 20 ms frames. When full, it drops the oldest frame, counts it, and flags the next frame sent as following a gap.
- **Reconnect.** Delays grow from `reconnect-min-ms` to `reconnect-max-ms` with jitter. TLS errors and refused handshakes (a 401, for example) always wait the maximum. A tap keeps trying until the call ends or it is stopped.
- **Resume.** After a reconnect, `start` carries `resumed:true` and `last_seq`. Frames written to the lost connection are not sent again.
- **Pings.** The module pings every `ping-interval-s` and reconnects when no pong comes within `ping-timeout-s`.
- **Stop.** The tap sends up to 1 s of queued audio within 2 s, then a `stop` message, then closes with 1000. Audio left over counts as dropped. A hangup stops the tap with reason `hangup`; a failing tap never ends the call.
- **Pause.** Audio captured while paused is never sent. Digits pressed while paused are counted, not sent. The first frame after resume is flagged, and a paused tap says so again after a reconnect.
- **Unload.** `unload mod_audio_tap` is refused while taps run. `unload -f` stops every tap with reason `shutdown`.

## Receivers

- [docs/PROTOCOL.md](docs/PROTOCOL.md) defines `audio-tap.v1`. Receivers must ignore unknown message types and fields.
- `test/receiver.py` is a protocol test tool, not a production receiver. It checks every message and writes WAV files. Run it with `--help` for its options.
- `audio.drachtio.org` mode serves receivers written for mod_audio_fork. It sends the metadata, then raw PCM. It sends no events, no `stop` message and no resume, so the receiver cannot see a pause.

## Limits

The five that matter most. [docs/LIMITS.md](docs/LIMITS.md) has the full list.

| Limit | What to do |
|---|---|
| DNS lookups block the one service thread and delay every tap. | Use IPv4 addresses, `/etc/hosts` or a local resolver. |
| Frames written to a connection that then breaks are lost. | Treat a gap in `seq` as lost audio. |
| API arguments, dialplan arguments and channel variables are visible to event socket listeners, logs or CDRs. | Use the config `auth-bearer`. |
| `wss://[IPv6]` URLs failed to connect in development. | Use IPv4, the tested path. |
| `start` on an unanswered channel answered it in development. | Start taps after answer. |

## License

[MPL-2.0](LICENSE).
