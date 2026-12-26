# TLS and authentication

How a tap proves itself to the receiver, and how the module checks the receiver. The defaults are strict. Most setups only set a CA file.

- `wss://` uses TLS 1.2 or later and checks the certificate and host name. These checks cannot be turned off.
- Over TLS 1.2, only ECDHE with AES-GCM or ChaCha20-Poly1305 is offered. TLS 1.3 keeps OpenSSL's defaults.
- `ws://` is refused unless `allow-insecure` is on. Each such start logs a warning.
- Use mTLS to authenticate FreeSWITCH to the receiver. [TLS setup](#tls-setup) shows the two settings.
- A bearer token is optional, for receivers that cannot check client certificates. It goes out as `Authorization: Bearer <token>` in the handshake, and only over `wss://`. A `ws://` start with its own bearer is refused.
- HTTP Basic is the other option. Set `cred` to `user:password` in the config. It goes out as `Authorization: Basic <base64>`, and only over `wss://`.

The config `auth-bearer` and `cred` go only to a start URL with `default-url`'s scheme, host and port; the path and query may differ. Hosts compare as written, ignoring case, so `localhost` and `127.0.0.1` differ. Without `default-url` they are never sent. A `ws://` `default-url` with either fails the config load. A start to another origin runs without them and logs a warning.

A per-start bearer (`auth.bearer` or `audio_tap_bearer`) goes to any `wss://` URL and replaces `cred` for that tap. `audio_tap_bearer` counts only when set on the channel, never as a global variable. FreeSWITCH exposes it (see [Secrets in the limits](LIMITS.md#secrets)). Custom `headers` and the URL query are not secrets to the module: over `ws://` they go in clear text. Prefer the config secret, in `auth-bearer-file` or `cred-file`, as the sample config shows. A secret set from the environment with `$${...}` is readable with `global_getvar`, and FreeSWITCH writes it into `freeswitch.xml.fsxml` in its log directory. Never put a secret in the URL path: logs, events and `status` show it.

## TLS setup

| Receiver | Set in `audio_tap.conf.xml` |
|---|---|
| Certificate from a public CA | Nothing. The module trusts the system store. |
| Certificate from your private CA | `ssl-cacert-file`: your CA in PEM. |
| Requires a client certificate (mTLS) | `ssl-cert-path` and `ssl-key-path`, plus `ssl-cacert-file` for a private CA. |

- `ssl-cacert-file` replaces the system store. It does not add to it. To trust public receivers and your own, point it at one bundle with both. On Debian: `cat /etc/ssl/certs/ca-certificates.crt my-ca.crt > bundle.pem`.
- The client certificate is set only in the config. Every receiver gets the same one.
- The client key must be unencrypted PEM. It must grant no permission to other users, so 0600 and 0640 work. Otherwise loading or `audio_tap reload` fails.
- Secret mounts often default to modes that are refused: 0644 for Kubernetes secret volumes, 0444 for Podman secrets. Set the mode, for example `defaultMode: 0440` in Kubernetes or `--secret name,mode=0400,uid=10001` in Podman. FreeSWITCH's user must still be able to read the key.
