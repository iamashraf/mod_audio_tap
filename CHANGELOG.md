# Changelog

All notable changes to mod_audio_tap.

## 0.1.0 (unreleased)

### Added

- Listen-only tap that streams call audio from FreeSWITCH to a WebSocket receiver.
- The `audio-tap.v1` protocol ([docs/PROTOCOL.md](docs/PROTOCOL.md)), and an `audio.drachtio.org` mode for receivers written for mod_audio_fork.
- Stereo, mono and mixed audio at 8, 16, 24 or 48 kHz.
- TLS 1.2+, mTLS and bearer tokens. The config token goes only to `default-url`'s origin.
- Reconnect with backoff, and resume with `last_seq`.
- Pause and resume, plus DTMF and hold events.
- The `audio_tap` API command and dialplan application, `audio_tap::*` events, `status` and `stats`.
- A test receiver, `test/receiver.py`.

### Security

See [THREAT_MODEL.md](THREAT_MODEL.md).

### Known limits

See [docs/LIMITS.md](docs/LIMITS.md).
