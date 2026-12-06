# Threat model

What mod_audio_tap protects, from whom, and what it leaves to you. It covers only the module. FreeSWITCH, the receiver and the test container image are out of scope.

## Assets

- Call audio and DTMF digits, which can hold card numbers and other personal data.
- Bearer tokens, the `cred` password, handshake header values and the mTLS client key, and the files that hold them.
- Call metadata: caller and callee numbers, SIP Call-ID, `metadata` from the start options.
- The media thread: a stall there degrades the call itself.

## Trust boundaries

```mermaid
flowchart LR
    ops["Operator<br/>ESL, API, dialplan,<br/>channel variables"] -->|start, stop, pause| mod[mod_audio_tap]
    cfg["Config file<br/>key and CA files"] --> mod
    call[SIP call media] --> mod
    mod -->|"TLS 1.2+, wss://"| net((Network))
    net --> rx[Receiver]
    rx -->|text messages| mod
    mod -->|events| esl[ESL listeners]
```

## Who is trusted

Anyone who can run `audio_tap`, edit the dialplan, set channel variables, or write the config or key files is trusted. They choose where call audio goes, and can send it with a per-start bearer to any receiver.

A starter cannot redirect the config `auth-bearer` or `cred`. They go only to `default-url`'s scheme, host and port. `audio_tap_bearer` is read from the channel only: a global variable of that name is ignored. A `ws://` `default-url` with either fails the config load, so neither travels in clear text. A start that brings its own bearer to a `ws://` URL is refused. Custom headers and the URL query get no such check.

## Threats and mitigations

### Event socket and exporter

Mute silencing trusts `conference::maintenance` events. It does not check where an event came from. Anyone who can send events through the event socket (`sendevent`) can forge an unmute and get muted speech into the tap. `sendevent` lets the client set the subclass and any header. The module does not check `Event-Calling-Function`: FreeSWITCH adds that header after the client's own headers, and the module reads the first match, so a client can set it too. Treat event socket access as full control.

`contrib/audio_tap_exporter.py` holds an event socket password that gives full control. Its `/metrics` has no authentication, so it listens on `127.0.0.1` by default. To scrape from another host, put a reverse proxy with TLS and authentication in front of it. The exporter refuses a non-loopback `--esl-host` unless you pass `--allow-cleartext-esl`, because the event socket link is clear text. Keep the password file mode `600`.

### Network attacker

- TLS as in the [README](README.md#tls-and-authentication): 1.2 or later, checks always on, `ws://` only with `allow-insecure`. TLS 1.2 offers only ECDHE with an AEAD cipher, so every session has forward secrecy.
- For `wss://` to an IPv6 address, the module checks the leaf certificate against that address itself, because libwebsockets checks the cut name `[`. The leaf must name the exact address, whatever that cut check said. Every other check stays.
- Redirects are not followed, so a token never follows one.
- The receiver must select the offered subprotocol, or the attempt is refused and retried.

### Hostile receiver

- A text message over `max-message-bytes`, nested over 32 levels, or holding invalid UTF-8 or `\u0000` is counted and ignored ([PROTOCOL.md](docs/PROTOCOL.md#server-messages)).
- Only `{"type":"stop"}` is acted on. Other valid messages reach ESL listeners as `server_message` events, unchanged, at most 20 a second per tap.
- Binary messages are counted and ignored.

### Slow or dead receiver

- Each tap has a bounded buffer that drops the oldest audio first, and a ping timeout.
- Stop has a 2 s drain deadline and a 2 s close deadline. Connection attempts are capped at 20 a minute per tap.
- The media thread only copies audio; it never waits on the network.
- Host name lookups run on 4 threads of their own, so a DNS server that does not answer delays only taps to such names.

### Secret exposure

- Logs, events and `status` hide the URL query but show its path.
- The module never logs handshake headers. It keeps libwebsockets logging at errors and warnings, because lower levels print the headers.
- The module wipes option and config buffers that hold secrets when it frees them. Options text that cJSON would refuse is refused before cJSON copies it, so no unwiped copy is left.
- The client key, certificate, CA file and secret files are each read from the same open file that was checked. A FIFO or other non-file is refused at once, so it cannot hang a reload.
- FreeSWITCH still exposes API arguments, dialplan arguments and channel variables. This and the wiping exceptions are in [docs/LIMITS.md](docs/LIMITS.md#secrets).

### Hostile call input

- Caller, callee and SIP Call-ID are cut to 255 bytes and sent as JSON strings, with invalid UTF-8 replaced.
- Header names, header values, URLs and tokens are checked before use. CR and LF can never reach a header.

### Pause as a privacy control

- Audio captured while paused is never sent.
- DTMF events that arrive while paused are not sent. A digit pressed just before resume can arrive after it and be sent.
- Frames captured just before the pause may still go out after it.

## Not protected against

- A trusted operator who sends audio to the wrong receiver.
- The limits in [docs/LIMITS.md](docs/LIMITS.md#secrets).

## Deployment checklist

- Keep key and CA files in a directory only the FreeSWITCH user can write.
- Restrict event socket access. Anyone with it can start taps, read their arguments and forge conference mute events.
- Run the exporter on loopback, or behind a TLS and authentication proxy. Keep its password file mode `600`.
- Set `ssl-cacert-file` to your own CA, so only your receivers are trusted.
- Leave `allow-insecure` off.
- Put the token in `auth-bearer-file`, or the password in `cred-file`, with a `wss://` `default-url`. Set from the environment instead, a secret is readable with `global_getvar` and lands in `freeswitch.xml.fsxml` in the log directory.
