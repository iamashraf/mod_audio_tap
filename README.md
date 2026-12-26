# mod_audio_tap

[![checks](https://github.com/iamashraf/mod_audio_tap/actions/workflows/checks.yml/badge.svg)](https://github.com/iamashraf/mod_audio_tap/actions/workflows/checks.yml)

> **Experimental.** I built this to learn. It is tested and security-checked, but has no production use yet. Try it in your own setup before you depend on it. Things may change in breaking ways. Version 0.2.0 is not released yet: see the [changelog](CHANGELOG.md).

mod_audio_tap is a FreeSWITCH module that streams the audio of a live call to a WebSocket receiver, such as a speech-to-text or call analytics service. It is listen-only: it never plays audio into the call and never ends it. Use it when you need live call audio outside FreeSWITCH.

- Reconnects with backoff and resumes after a network loss. Gives up after `give-up-ms`.
- TLS 1.2 or later with certificate checks that stay on. mTLS, bearer and Basic auth.
- Pause and resume for sensitive moments. Conference mute and hold are followed.
- State in channel variables and `audio_tap::*` events. A Prometheus exporter is included.

![How mod_audio_tap streams call audio](docs/architecture.svg)

To learn how the module works inside, read the [lessons for C programmers](docs/learn/README.md).

## Recording consent

The module plays no tone and gives no notice. Telling callers and getting their consent is your job.

## Quick start

These steps were run once on Linux. FreeSWITCH ran in a container built from `make base`, and the receiver ran in a Python 3.14 container. The test call came from `originate`.

1. Build and install the module: [docs/BUILD.md](docs/BUILD.md).
2. Start the test receiver with a throwaway certificate. It prints `LISTENING` when ready and writes one WAV file per connection to `receiver-out/`. It needs Python 3.14 on Linux, because `test/requirements.txt` pins only the x86_64 and arm64 wheels of that version.

   ```sh
   python3 -m venv .venv
   .venv/bin/pip install --require-hashes -r test/requirements.txt
   sh test/pki/gen.sh pki
   .venv/bin/python test/receiver.py --cert pki/server.crt --key pki/server.key --port 9300
   ```

3. Make the CA readable by the FreeSWITCH user, because `gen.sh` makes `pki/` private. Set `ssl-cacert-file` to that copy and reload. `audio_tap reload` alone reads the cached XML, so run `reloadxml` first.

   ```sh
   sudo install -D -m 644 pki/ca.crt /etc/audio_tap/ca.crt
   # in audio_tap.conf.xml: <param name="ssl-cacert-file" value="/etc/audio_tap/ca.crt"/>
   fs_cli -x reloadxml
   fs_cli -x 'audio_tap reload'
   ```

4. Tap a live call and check it. `fs_cli -x 'show channels'` lists the call uuids.

   ```sh
   fs_cli -x 'audio_tap <uuid> start wss://localhost:9300/'
   fs_cli -x 'audio_tap <uuid> status'
   ```

## Use

Start a tap from the API or the dialplan. The [reference](docs/REFERENCE.md) lists every command, start option, channel variable, config parameter, event and counter.

```
audio_tap <uuid> start wss://rx.example:9443/tap {"name":"stt","mix":"mono-caller","metadata":{"queue":"sales"}}
```

```xml
<action application="set" data="audio_tap_options={&quot;name&quot;:&quot;app&quot;}"/>
<action application="audio_tap" data="wss://rx.example:9443/tap"/>
```

## TLS and authentication

- `wss://` checks the certificate and host name. The checks cannot be turned off.
- `ws://` is refused unless `allow-insecure` is on.
- Use mTLS or a bearer token to prove FreeSWITCH to the receiver. Send secrets only from the config files, never in the URL.

Setup steps, token scope and the secret rules are in [docs/TLS.md](docs/TLS.md).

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

- **Buffering.** Each tap keeps `buffer-seconds` of 20 ms frames. When full, it drops the oldest frame and flags the next frame sent as following a gap.
- **Reconnect and give up.** Delays double from `reconnect-min-ms` to `reconnect-max-ms`, with jitter. After `give-up-ms` (default 60 s) without a receiver the tap stops with reason `receiver_lost` and fires `audio_tap::give_up`. A 401, a 403 or a bad server certificate stops it at the first attempt, unless `give-up-on-permanent-error` is false. The call is never touched.
- **Channel variables.** `audio_tap_<name>_state` and `audio_tap_<name>_stop_reason` let the dialplan see `connecting`, `connected`, `reconnecting`, `failed` or `stopped` while the call is up ([reference](docs/REFERENCE.md#channel-variables)).
- **Resume.** After a reconnect, `start` carries `resumed:true` and `last_seq`. Frames written to the lost connection are not sent again.
- **Stop.** The tap sends up to 1 s of queued audio within 2 s, then a `stop` message. A hangup stops it with reason `hangup`.
- **Conference mute.** While mod_conference holds a member muted or on hold, the tap sends silence and says `mute`. It learns of a mute after the fact, so pause first for compliance ([limits](docs/LIMITS.md#mute-and-hold-in-a-conference)).
- **Pause.** Audio captured while paused is never sent. The first frame after resume is flagged.
- **Unload.** `unload mod_audio_tap` is refused while taps run. `unload -f` stops every tap with reason `shutdown`.

## Receivers

- [docs/PROTOCOL.md](docs/PROTOCOL.md) defines `audio-tap.v1`. Receivers must ignore unknown message types and fields.
- `test/receiver.py` is a protocol test tool, not a production receiver. It checks every message and writes WAV files.
- `audio.drachtio.org` mode serves receivers written for mod_audio_fork. It sends the metadata, then raw PCM, with no events, no `stop` message and no resume.

## Limits

Read [docs/LIMITS.md](docs/LIMITS.md) before production use. The most important ones: audio in flight on a broken connection is lost, and FreeSWITCH exposes secrets passed in API arguments or channel variables.

## Project

- [Changelog](CHANGELOG.md)
- [Contributing](CONTRIBUTING.md) and [code of conduct](CODE_OF_CONDUCT.md)
- [Security policy](SECURITY.md) and [threat model](THREAT_MODEL.md)
- [Third-party notices](THIRD_PARTY_NOTICES.md)

## License

[MPL-2.0](LICENSE).
