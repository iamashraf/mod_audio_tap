# mod_audio_tap

[![checks](https://github.com/iamashraf/mod_audio_tap/actions/workflows/checks.yml/badge.svg)](https://github.com/iamashraf/mod_audio_tap/actions/workflows/checks.yml)

> **Experimental.** I built this to learn. It is tested and security-checked, but has no production use yet. Try it in your own setup before you depend on it. Things may change in breaking ways.

mod_audio_tap is a FreeSWITCH module that streams the audio of a live call to a WebSocket receiver, such as a speech-to-text or call analytics service. It is listen-only: it never plays audio into the call. It adds TLS and reconnect with resume. You can pause it for sensitive moments and monitor it through events. A tap started on a muted or held conference member starts silent.

![How mod_audio_tap streams call audio](docs/architecture.svg)

To learn how the module works inside, read the [lessons for C programmers](docs/learn/README.md).

## Recording consent

The module plays no tone and gives no notice. Telling callers and getting their consent is your job.

## Quick start

These steps were run once on Linux. FreeSWITCH ran in a container built from `make base`, and the receiver ran in a Python 3.14 container. The test call came from `originate`.

1. Build and install the module (see [Build from source](#build-from-source)).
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

## Build from source

You need FreeSWITCH with its headers and `freeswitch.pc`, libwebsockets 4.5 or later built as below, OpenSSL headers, a C compiler and make. The module is built and tested on Linux only. It uses pthreads, C11 atomics and `explicit_bzero`.

```sh
make
sudo make install    # copies mod_audio_tap.so to FreeSWITCH's modulesdir
cp conf/autoload_configs/audio_tap.conf.xml /usr/local/freeswitch/conf/autoload_configs/
fs_cli -x 'load mod_audio_tap'
```

To load it at start, add `<load module="mod_audio_tap"/>` to `modules.conf.xml`. `make image` builds a container image with FreeSWITCH, libwebsockets and the module. It has no SIP profiles and an empty dialplan, so it is for tests only.

### FreeSWITCH version and patch

Tested with FreeSWITCH v1.11.4. A tap start without audio loss also needs [signalwire/freeswitch#3248](https://github.com/signalwire/freeswitch/pull/3248), commit `c13adcc48c13477680091a1cb235fe694e03dc31`, which is not merged yet. Without it, attaching any media bug (a tap, `uuid_record`) discards inbound audio still queued on that call.

The pull request explains why:

> `switch_core_media_bug_add()` unconditionally calls hard mute with `numeric_arg=0` (introduced in FS-8166, 5a18d02e6). The `SWITCH_MESSAGE_INDICATE_HARD_MUTE` handler then calls `rtp_flush_read_buffer()` every time, even when the channel was never muted.
>
> The result: attaching a media bug to an already-flowing leg drops audio.

The fix flushes only when the mute state changes. The module cannot fix this itself, because the flush happens inside the FreeSWITCH call that adds its media bug.

- A copy is in [patches/freeswitch-3248.patch](patches/freeswitch-3248.patch) (MPL-1.1), and `Containerfile` applies it. For your own build, run in the FreeSWITCH source tree before building:

  ```sh
  git apply /path/to/mod_audio_tap/patches/freeswitch-3248.patch
  ```

- The module loads and works without the patch. It cannot detect or prevent the loss.
- A one-off manual measurement, not reproducible from this repository: 30 tap starts on one SIP call, each with 100 packets queued, flushed 2550 packets without the patch and 0 with it. The integration test `test/integration/test_module.py` queues 60 numbered frames just before a start. With the patch they reach the tap, except any the call reads before the tap attaches. Without it they are lost.
- A start on a hard-muted channel still unmutes and flushes it.

### libwebsockets build options

| CMake option | Value | Why |
|---|---|---|
| `LWS_WITH_SSL` | `ON` (OpenSSL) | `wss://` |
| `LWS_WITH_HTTP_DIGEST_AUTH` | `OFF` | With it, a 401 that names an auth scheme stalls the connection. |
| `LWS_WITH_SYS_ASYNC_DNS` | `OFF` | In 4.5.8 it writes through freed memory when the context is created (`make adns-check`). |
| `LWS_MAX_SMP` | `1` (default) | The module runs one service thread. |

Only 4.5.8 is tested. The `Containerfile` has the full set.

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

- `wss://` uses TLS 1.2 or later and checks the certificate and host name. These checks cannot be turned off.
- Over TLS 1.2, only ECDHE with AES-GCM or ChaCha20-Poly1305 is offered. TLS 1.3 keeps OpenSSL's defaults.
- `ws://` is refused unless `allow-insecure` is on. Each such start logs a warning.
- Use mTLS to authenticate FreeSWITCH to the receiver. [TLS setup](#tls-setup) shows the two settings.
- A bearer token is optional, for receivers that cannot check client certificates. It goes out as `Authorization: Bearer <token>` in the handshake, and only over `wss://`. A `ws://` start with its own bearer is refused.
- HTTP Basic is the other option. Set `cred` to `user:password` in the config. It goes out as `Authorization: Basic <base64>`, and only over `wss://`.

The config `auth-bearer` and `cred` go only to a start URL with `default-url`'s scheme, host and port; the path and query may differ. Hosts compare as written, ignoring case, so `localhost` and `127.0.0.1` differ. Without `default-url` they are never sent. A `ws://` `default-url` with either fails the config load. A start to another origin runs without them and logs a warning.

A per-start bearer (`auth.bearer` or `audio_tap_bearer`) goes to any `wss://` URL and replaces `cred` for that tap. `audio_tap_bearer` counts only when set on the channel, never as a global variable. FreeSWITCH exposes it (see [Limits](#limits)). Custom `headers` and the URL query are not secrets to the module: over `ws://` they go in clear text. Prefer the config secret, in `auth-bearer-file` or `cred-file`, as the sample config shows. A secret set from the environment with `$${...}` is readable with `global_getvar`, and FreeSWITCH writes it into `freeswitch.xml.fsxml` in its log directory. Never put a secret in the URL path: logs, events and `status` show it.

### TLS setup

| Receiver | Set in `audio_tap.conf.xml` |
|---|---|
| Certificate from a public CA | Nothing. The module trusts the system store. |
| Certificate from your private CA | `ssl-cacert-file`: your CA in PEM. |
| Requires a client certificate (mTLS) | `ssl-cert-path` and `ssl-key-path`, plus `ssl-cacert-file` for a private CA. |

- `ssl-cacert-file` replaces the system store. It does not add to it. To trust public receivers and your own, point it at one bundle with both. On Debian: `cat /etc/ssl/certs/ca-certificates.crt my-ca.crt > bundle.pem`.
- The client certificate is set only in the config. Every receiver gets the same one.
- The client key must be unencrypted PEM. It must grant no permission to other users, so 0600 and 0640 work. Otherwise loading or `audio_tap reload` fails.
- Secret mounts often default to modes that are refused: 0644 for Kubernetes secret volumes, 0444 for Podman secrets. Set the mode, for example `defaultMode: 0440` in Kubernetes or `--secret name,mode=0400,uid=10001` in Podman. FreeSWITCH's user must still be able to read the key.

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
- **Reconnect.** Delays double from `reconnect-min-ms` up to `reconnect-max-ms`, with jitter of up to half. TLS errors and refused handshakes (a 401, for example) always wait half to all of `reconnect-max-ms`. A tap never retries forever: after `give-up-ms` (default 60 s) without a receiver it stops with reason `receiver_lost` and fires `audio_tap::give_up`. A 401, a 403 or a bad server certificate stops it at the first attempt (reason `error`), unless you set `give-up-on-permanent-error` to false. The call is never touched.
- **Channel variables.** The module sets `audio_tap_<name>_state` and `audio_tap_<name>_stop_reason` on the call, so the dialplan can see `connecting`, `connected`, `reconnecting`, `failed` or `stopped` while the call is up. After a hangup they keep their last value ([reference](docs/REFERENCE.md#channel-variables)).
- **Resume.** After a reconnect, `start` carries `resumed:true` and `last_seq`. Frames written to the lost connection are not sent again.
- **Pings.** The module pings every `ping-interval-s` and reconnects when no pong comes within `ping-timeout-s`.
- **Stop.** The tap sends up to 1 s of queued audio within 2 s, then a `stop` message, then closes with 1000. Audio left over counts as dropped. A hangup stops the tap with reason `hangup`; a failing tap never ends the call.
- **Conference mute.** While mod_conference holds a member muted or on hold, the tap sends silence for that person and says `mute`. It learns of a mute after the fact: pause first for compliance ([limits](docs/LIMITS.md#mute-and-hold-in-a-conference)).
- **Pause.** Audio captured while paused is never sent. The first frame after resume is flagged, and a paused tap says so again after a reconnect. DTMF events that arrive while paused are counted, not sent.
- **Unload.** `unload mod_audio_tap` is refused while taps run. `unload -f` stops every tap with reason `shutdown`.

## Receivers

- [docs/PROTOCOL.md](docs/PROTOCOL.md) defines `audio-tap.v1`. Receivers must ignore unknown message types and fields.
- `test/receiver.py` is a protocol test tool, not a production receiver. It checks every message and writes WAV files. Run it with `--help` for its options.
- `audio.drachtio.org` mode serves receivers written for mod_audio_fork. It sends the metadata, then raw PCM. It sends no events, no `stop` message and no resume, so the receiver cannot see a pause.

## Limits

Read [docs/LIMITS.md](docs/LIMITS.md) before production use. The most important ones: audio in flight on a broken connection is lost, and FreeSWITCH exposes secrets passed in API arguments or channel variables.

## License

[MPL-2.0](LICENSE).
