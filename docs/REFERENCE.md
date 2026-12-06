# Reference

The commands, options, config parameters, events and counters of mod_audio_tap 0.1.0. The [README](../README.md) explains how the module behaves.

## API commands

| Command | Effect |
|---|---|
| `audio_tap <uuid> start <url\|default> [options-json]` | Starts a tap on the channel. |
| `audio_tap <uuid> stop [name] [reason]` | Stops a tap. The reason is up to 63 of `A-Z a-z 0-9 _ . : -` and defaults to `api`. |
| `audio_tap <uuid> pause [name]` | Stops sending audio and DTMF until resume. |
| `audio_tap <uuid> resume [name]` | Sends audio again. |
| `audio_tap <uuid> status [name]` | One tap as JSON. |
| `audio_tap stats` | Module totals as JSON. |
| `audio_tap version` | Prints `0.1.0`. |
| `audio_tap reload` | Reads the config again. Run `reloadxml` first, or file edits are not seen. |

`name` defaults to `default`. Commands answer `+OK`, JSON, `-ERR <reason>` or `-USAGE`. The dialplan application `audio_tap` takes the same `<url|default> [options-json]` as `start`. Its errors go to the log, and the call goes on.

## Start options

All fields are optional. The JSON must be one object of at most 16384 bytes. Unknown or repeated fields are refused.

| Field | Values | Default | Notes |
|---|---|---|---|
| `name` | up to 64 of `A-Z a-z 0-9 _ . -` | `default` | Unique per call. |
| `rate` | 8000, 16000, 24000, 48000 | 16000 | Resampled from the codec rate. |
| `mix` | `stereo`, `mono-caller`, `mono-agent`, `mixed` | `stereo` | Stereo: left is what FreeSWITCH reads from the channel (`caller`), right is what it writes to it (`agent`). |
| `subprotocol` | `audio-tap.v1`, `audio.drachtio.org` | `default-subprotocol` | |
| `metadata` | JSON object | `{}` | Sent in `start`. Keys must be unique; numbers must be below 2^53. |
| `headers` | object of strings | none | Up to 16. Names up to 64 token characters, values up to 1024 printable ASCII characters or tabs. Write a tab as `\t`: the options must be strict JSON. |
| `auth` | `{"bearer":"<token>"}` | none | Up to 4096 printable ASCII characters, no spaces. |

`headers` refuses `Host`, `Authorization`, `Upgrade`, `Connection`, `Content-Length`, `Transfer-Encoding`, `Origin`, `TE`, `Expect` and `Sec-WebSocket-*`, in any case.

## Channel variables

Each value comes from the first source that has it:

- URL: the argument (unless it is `default`), then `audio_tap_url`, then `default-url`.
- Options: the argument, then `audio_tap_options`.
- Authorization: `auth.bearer`, then `audio_tap_bearer`, then the config `auth-bearer` or `cred`. `audio_tap_bearer` must be set on the channel. A global variable of that name is ignored, with a warning, because any event socket user can read it.

## Conference mute and hold

While mod_conference holds a member muted or on hold, that call's own audio is silence in every tap on it. The receiver gets `mute` and `unmute` ([PROTOCOL.md](PROTOCOL.md#mute)). There is nothing to configure.

- The module follows `conference::maintenance` events from the time it loads, tapped or not.
- `Speak: false` or `Hold: true` on any of them mutes. Only `unmute-member`, `unhold-member`, `add-member` and `del-member` unmute.
- The call, the conference and recordings are not changed.
- Do not rely on it for compliance. `audio_tap <uuid> pause` before the member is muted ([limits](LIMITS.md#mute-and-hold-in-a-conference)).

## Config parameters

Every parameter in `audio_tap.conf.xml` is optional.

| Parameter | Default | Range or values |
|---|---|---|
| `default-url` | none | A `ws://` or `wss://` URL. |
| `default-subprotocol` | `audio-tap.v1` | or `audio.drachtio.org` |
| `allow-insecure` | `false` | Allows `ws://`. |
| `tls-verify` | `true` | Must be true (`true`, `yes`, `on` or `1`). A false value fails. |
| `ssl-cacert-file` | system store | When set, the only trust anchor. |
| `ssl-cert-path` | none | mTLS. Set together with `ssl-key-path`. |
| `ssl-key-path` | none | Unencrypted PEM. Must grant no permissions to other users. |
| `auth-bearer` | none | Printable ASCII, no spaces, up to 4096. Not with a `ws://` `default-url`. |
| `cred` | none | `user:password` for HTTP Basic. The user is the text before the first `:` and must not be empty. Printable ASCII, spaces allowed, up to 1024. Not with `auth-bearer`, or with a `ws://` `default-url`. |
| `auth-bearer-file` | none | A file holding the `auth-bearer` value. One trailing newline is dropped. Must grant no permissions to other users. Read again at reload. Not with `auth-bearer`. |
| `cred-file` | none | A file holding the `cred` value, as `auth-bearer-file`. Not with `cred`. |
| `auth-scheme` | `basic` | Only `basic` is accepted, in any case. |
| `connect-timeout-ms` | 3000 | 100 to 60000. Applies to the DNS lookup of a host name and then again to the connect, so an attempt can take about twice this. |
| `ping-interval-s` | 15 | 1 to 3600 |
| `ping-timeout-s` | 30 | 2 to 7200, above `ping-interval-s` |
| `buffer-seconds` | 5 | 1 to 60 |
| `reconnect-min-ms` | 250 | 50 to 60000 |
| `reconnect-max-ms` | 4000 | 50 to 600000, not below `reconnect-min-ms` |
| `max-taps` | 200 | 1 to 10000. 200 is the most measured in real time. See [LIMITS.md](LIMITS.md#capacity) before you raise it. |
| `max-message-bytes` | 65536 | 256 to 1048576 |

An unknown, repeated or out-of-range parameter stops the module from loading. At `audio_tap reload`, it answers `-ERR` and keeps the old config. After a reload, new taps use the new values and new connections use the new TLS files.

## Events

`CUSTOM` events with the headers `Unique-ID` and `Tap-Name` and a JSON body.

| Subclass | When | Body |
|---|---|---|
| `audio_tap::connect` | The first connection opens. | `url`, `subprotocol` |
| `audio_tap::reconnect` | A later connection opens. | `url`, `subprotocol` |
| `audio_tap::connect_failed` | An attempt fails before it opens. | `reason`, `retry_ms` |
| `audio_tap::disconnect` | An open connection is lost. | `reason` |
| `audio_tap::overrun` | Frames were dropped. At most once a second per tap. | `frames_dropped`, `new` |
| `audio_tap::server_message` | The receiver sent a message other than `stop`. At most 20 a second per tap. | The receiver's JSON, unchanged. |
| `audio_tap::stopped` | The tap ended. | `reason`, `frames_sent`, `frames_dropped` |

## Status and stats

`status` gives `name`, `state` (`connecting`, `connected`, `reconnecting`, `stopping`, `stopped`), `paused`, `muted` (a conference mute or hold is silencing the call's audio), `url`, `subprotocol`, `rate`, `channels`, `started_at`, `buffered_frames`, `last_error`, `last_ping_rtt_ms`, `frames_sent`, `bytes_sent`, `reconnects`, `server_messages` and the counters below. `stats` gives module totals of the same counters, plus `network_thread_dead` (the network thread failed: unload and load the module), `active_taps`, `connected_taps` (taps whose state is `connected`), `disconnects`, `mutes_applied`, `unmutes_applied`, `frames_silenced`, `taps_started`, `taps_refused`, `connect_failures`, `ping_timeouts`, `server_stops`, `format_errors`, and the time spent in the media callback (`media_calls`, `media_us_total`, `media_us_max`).

| Counter | Counts |
|---|---|
| `frames_dropped` | Audio frames lost: the buffer was full (oldest first), or they were still queued at stop. |
| `events_dropped` | Events lost when 64 were queued ([limits](LIMITS.md#events-and-pause)). |
| `dtmf_suppressed` | DTMF events that arrived while paused. Never sent. |
| `server_events_dropped` | `server_message` events over a rate cap: 20 per second per tap, 500 per second in total. |
| `invalid_server_messages` | Receiver messages that broke the limits in [PROTOCOL.md](PROTOCOL.md#server-messages). |
| `binary_rejected` | Binary messages from the receiver. Ignored. |
| `format_errors` | Packets the media thread could not convert. Dropped. In `stats` only. |
| `disconnects` | Open connections lost. `reconnects` counts only the ones that came back. In `stats` only. |
| `mutes_applied`, `unmutes_applied` | Conference mute and unmute changes applied to a tap, one per tap. A tap started on a muted call counts one mute. In `stats` only. |
| `frames_silenced` | 20 ms frames built while the call was muted, with the caller audio set to silence. Not counted while paused or in `mono-agent`. In `stats` only. |

## Metrics

`contrib/audio_tap_exporter.py` serves `stats` to Prometheus. It is a separate process that needs only Python 3.9 or later. On each scrape it logs in to the FreeSWITCH event socket and runs `audio_tap stats`.

```sh
python3 contrib/audio_tap_exporter.py --esl-password-file /etc/audio_tap/esl-password
curl http://127.0.0.1:9282/metrics
```

**`/metrics` has no authentication and no TLS.** It listens on `127.0.0.1` by default. If you change `--host`, keep the port on a trusted network.

The event socket password gives full control of FreeSWITCH. Give it in a file that only the exporter's user can read, or in `AUDIO_TAP_ESL_PASSWORD`. Set only one of the two. The exporter does not check the file's permissions.

The event socket is not encrypted, so run the exporter on the FreeSWITCH host.

| Option | Default |
|---|---|
| `--host`, `--port` | `127.0.0.1`, `9282` |
| `--esl-host`, `--esl-port` | `127.0.0.1`, `8021` |
| `--esl-password-file` | none |
| `--esl-timeout` | 5 seconds for the whole login and command |

Each metric is `audio_tap_` plus the `stats` field name. The fields are described under [Status and stats](#status-and-stats).

- `active_taps`, `connected_taps`, `network_thread_dead` (0 or 1) and `media_us_max` are gauges.
- All other fields are counters and end in `_total`. `media_us_total` keeps its name. Counters restart at 0 when the module is loaded again.
- `audio_tap_up` is 0 when the login or the command fails. No other metric is sent then.

Fields of probe builds and unknown fields are not exported. There are no per-call metrics.

### What to alert on

Start with these rules. Tune the times and limits to your traffic. Replace `audio_tap` in `job="audio_tap"` with the name of your scrape job.

```yaml
groups:
  - name: audio_tap
    rules:
      - alert: AudioTapExporterDown
        expr: up{job="audio_tap"} == 0
        for: 2m
      - alert: AudioTapDown
        expr: audio_tap_up == 0
        for: 2m
      - alert: AudioTapNetworkThreadDead
        expr: audio_tap_network_thread_dead == 1
      - alert: AudioTapNotConnected
        expr: audio_tap_active_taps - audio_tap_connected_taps > 0.1 * audio_tap_active_taps
        for: 5m
      - alert: AudioTapNoAudio
        expr: audio_tap_connected_taps > 0 and rate(audio_tap_frames_sent_total[5m]) == 0
        for: 5m
      - alert: AudioTapAudioLost
        expr: increase(audio_tap_frames_dropped_total[5m]) > 0 or increase(audio_tap_format_errors_total[5m]) > 0
      - alert: AudioTapStartsRefused
        expr: increase(audio_tap_taps_refused_total[5m]) > 0
      - alert: AudioTapConnectionTrouble
        expr: increase(audio_tap_disconnects_total[5m]) > 5 or increase(audio_tap_connect_failures_total[5m]) > 5
      - alert: AudioTapEventsLost
        expr: increase(audio_tap_events_dropped_total[5m]) > 0
      - alert: AudioTapSlowMediaCallback
        expr: rate(audio_tap_media_us_total[5m]) / rate(audio_tap_media_calls_total[5m]) > 1000
        for: 5m
```

- `AudioTapExporterDown` means Prometheus cannot reach the exporter. No other rule can fire then.
- `AudioTapDown` means `stats` cannot be read: FreeSWITCH is down, the login failed or the module is not loaded. Taps may still be sending.
- `AudioTapNetworkThreadDead` means no tap sends audio. Treat it as urgent.
- `AudioTapNoAudio` also fires if every connected tap is paused.
- Do not alert on `audio_tap_media_us_max`. It is the highest value since load, so the alert never clears.
- The mute counters have no rule. They cannot show a mute that the module never heard of ([limits](LIMITS.md#mute-and-hold-in-a-conference)).
