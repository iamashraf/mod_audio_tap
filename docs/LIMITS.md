# Known limits

These are the known limits of mod_audio_tap 0.1.0. Each row says how it is known:

- **Code**: read in the source.
- **Test**: covered by a unit or integration test.
- **Seen**: seen in development, not covered by a test.

## Network and connections

| Limit | Impact or workaround | Evidence |
|---|---|---|
| DNS lookups block the one service thread. | A slow lookup delays every tap. Use IPv4 addresses, `/etc/hosts` or a local resolver. | Code, Seen |
| `wss://[IPv6]` URLs failed to connect. The parser accepts them. | Use IPv4, the tested path. | Seen |
| At most 20 connection attempts per minute per tap. | A receiver that accepts and drops at once is not hammered. | Code |
| Firing an event can block the service thread when FreeSWITCH's event queue is full. | All taps stall while it is full. | Seen |

## Audio

| Limit | Impact or workaround | Evidence |
|---|---|---|
| No resend. `last_seq` is the last frame written, not the last one received. | Frames in flight when a connection breaks are lost. In the drop test, audio resumed right after `last_seq`. | Code, Test |
| Stop sends at most 1 s of queued audio, within 2 s. | The rest counts as `frames_dropped`. | Code, Test |
| Packets too large for the tap's buffer, or a stereo codec in a mono mix, are dropped. | Counted in `format_errors`. | Code |
| `start` on an unanswered channel answered it. | Start taps after answer. | Seen |

## Events and pause

| Limit | Impact or workaround | Evidence |
|---|---|---|
| At most 20 `server_message` events per tap per second. | The rest count in `server_events_dropped`. | Code, Test |
| DTMF and hold events reach at most 16 taps on one call. | Taps beyond that get none. | Code |
| `audio.drachtio.org` mode sends no events. | The receiver cannot see a pause. | Code |
| Frames captured before a pause may still be sent after it. | Pause a moment before the sensitive part. | Code |
| A digit pressed just before resume can be reported after it. | | Seen |

## Configuration and lifecycle

| Limit | Impact or workaround | Evidence |
|---|---|---|
| Open connections keep their old TLS files until they reconnect. | A reload does not cut live taps. | Code |
| A reload that times out (5 s) cannot finish. | Restart FreeSWITCH. | Code |
| An unload that leaves a media bug attached keeps the module in memory. | A later `load` is refused. Restart FreeSWITCH. Not run. | Code |
| An encrypted client key is refused. | Use an unencrypted key in a protected directory. | Code |
| `tls-verify=false` is refused. | Certificate and host checks always run. | Code, Test |
| The config `auth-bearer` matches hosts as written. | `localhost` and `127.0.0.1` differ. Write the host in the start URL as in `default-url`. | Code, Test |

## Secrets

| Limit | Impact or workaround | Evidence |
|---|---|---|
| API arguments reach every event socket listener. Dialplan arguments are logged. Channel variables appear in events and CDRs. | A bearer or header passed that way leaks. Use the config `auth-bearer`. | Test, Seen |
| The URL path is not hidden in logs, events or `status`. The query is. | Never put a token in the path. | Code |
| The key file is opened again after its permission check. | Keep it in a directory other users cannot write. | Code |
| Options text that fails to parse is not wiped from memory. A timed-out reload leaves its config in memory. | A memory dump may hold them. | Code |
| The libwebsockets log level and log function are process wide. | Another module using libwebsockets shares them. | Code |
