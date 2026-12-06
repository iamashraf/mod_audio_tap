# Security policy

How to report a vulnerability in mod_audio_tap. What the module protects, and what it does not, is in [THREAT_MODEL.md](THREAT_MODEL.md).

## Supported versions

Only the latest 0.1.x release gets fixes. No backports are promised.

## Report a vulnerability

Use GitHub private vulnerability reporting. Open the **Security** tab of this repository and choose **Report a vulnerability**. Do not open a public issue.

Include:

- the commit or version, and the FreeSWITCH and libwebsockets versions;
- the steps or input that trigger it;
- what an attacker gains, and what access they need first.

You get an acknowledgement in the report thread. We fix a confirmed issue, then publish a GitHub security advisory. It credits you unless you ask otherwise. No response times are promised.

## In scope

The module's code and its threat model. Issues in FreeSWITCH or libwebsockets go to those projects; tell us too if the module makes them worse.

## Event socket and exporter

- Mute silencing trusts `conference::maintenance` events. Anyone who can use `sendevent` on the event socket can forge an unmute. Keep event socket access to trusted hosts.
- `contrib/audio_tap_exporter.py` holds an event socket password with full control. `/metrics` has no authentication. For remote scraping, use a reverse proxy with TLS and authentication. See [THREAT_MODEL.md](THREAT_MODEL.md).

## Dependencies

- `versions.env` and the `Containerfile` pin FreeSWITCH, libwebsockets, sofia-sip and spandsp by commit. Base images are pinned by digest.
- `make trivy` scans the runtime image for HIGH and CRITICAL vulnerabilities that have a fix. It does not report unfixed ones.
- Nothing checks the libraries built from source, libwebsockets among them, against CVE lists. Watch their releases yourself.

## Build hardening

- The module and libwebsockets build with `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=3`, format checks and full RELRO (`-z relro -z now`). The module also builds with `-Werror`.
- The container image runs FreeSWITCH as an unprivileged user (uid 10001).
