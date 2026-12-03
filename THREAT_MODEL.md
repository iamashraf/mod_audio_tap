# Threat model

This document says what mod_audio_tap protects, from whom, and what it leaves to you. It covers the module only. FreeSWITCH, the receiver and the test container image are out of scope.

## Assets

- Call audio and DTMF digits, which can hold card numbers and other personal data.
- Bearer tokens, handshake header values and the mTLS client key.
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

Anyone who can run `audio_tap`, edit the dialplan or set channel variables is trusted. They choose where call audio goes, and they can send it, with a per-start bearer, to any receiver. Anyone who can write the config or key files is trusted too.

A starter cannot redirect the config `auth-bearer`. It goes only to `default-url`'s scheme, host and port, with any path. If `default-url` is `ws://`, it travels in clear text.

## Threats and mitigations

### Network attacker

- TLS 1.2 or later, with certificate and host name checks that cannot be turned off.
- `ws://` needs `allow-insecure`, and each such start logs a warning.
- No redirects: a redirect is a failure, so a token never follows one.
- The receiver must select the offered subprotocol, or the tap fails.

### Hostile receiver

- A text message over `max-message-bytes`, nested over 32 levels, or holding invalid UTF-8 or `\u0000` is counted and ignored ([PROTOCOL.md](docs/PROTOCOL.md#server-messages)).
- Only `{"type":"stop"}` is acted on. Other valid messages reach ESL listeners as `server_message` events, unchanged, at most 20 a second per tap.
- Binary messages are counted and ignored.

### Slow or dead receiver

- Each tap has a bounded buffer that drops the oldest audio first.
- A ping timeout ends a silent connection.
- Stop has a 2 s drain deadline and a 2 s close deadline.
- Connection attempts are capped at 20 a minute per tap.
- The media thread only copies audio; it never waits on the network.

### Secret exposure

- Logs, events and `status` hide the URL query but show its path. Handshake headers are never logged.
- Option and config buffers that hold secrets are wiped when freed.
- FreeSWITCH itself still exposes what passes through it. API arguments go to every ESL listener, dialplan arguments are logged, and channel variables reach events and CDRs.

### Hostile call input

- Caller, callee and SIP Call-ID are cut to 255 bytes and sent as JSON strings with invalid UTF-8 replaced.
- Header names, header values, URLs and tokens are checked before use. CR and LF can never reach a header.

### Pause as a privacy control

- Audio and digits captured while paused are never sent.
- Frames captured just before the pause may still go out after it.
- A digit pressed just before resume can be reported after it (seen in development).

## Not protected against

- A trusted operator who sends audio to the wrong receiver.
- A key file swapped between the permission check and its use, in a directory others can write.
- The other limits in [docs/LIMITS.md](docs/LIMITS.md#secrets).

## Deployment checklist

- Keep key and CA files in a directory only the FreeSWITCH user can write.
- Restrict event socket access: it can start taps and reads their arguments.
- Set `tls-ca-file` to your own CA, so only your receivers are trusted.
- Leave `allow-insecure` off.
- Put the token in `auth-bearer` with a `wss://` `default-url`, set from the environment.
