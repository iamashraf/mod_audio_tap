# Contributing

How the code is laid out, which checks to run, and the rules a change must keep. mod_audio_tap is listen-only: it streams call audio out and never plays audio in. For a larger change, open an issue first so we can agree on the design.

By taking part you agree to the [Code of Conduct](CODE_OF_CONDUCT.md).

## Requirements

You need podman and make, because every check runs in a container. Building the module directly (`make`) also needs FreeSWITCH and libwebsockets, as in the README.

## Layout

| Files | What they are |
|---|---|
| `tap_proto.c`, `tap_buffer.c`, `tap_options.c`, `tap_core.c`, `tap_capture.c`, `tap_reg.c` | Pure C with no FreeSWITCH or libwebsockets. Unit tested; `tap_proto.c`, `tap_options.c` and the message reassembly in `tap_core.c` are also fuzzed. |
| `mod_audio_tap.c`, `tap_ws.c` | Glue: the API, media bug and config, and the libwebsockets client. Covered by the integration tests. |
| `tap_text.h`, `tap_json.h`, `tap_probe.h` | Private helpers, and the timing probe for test builds. |
| `test/unit/`, `test/fuzz/` | Unit tests and fuzz targets with their seed corpora. |
| `test/integration/` | FreeSWITCH in a container, driven over the event socket. |
| `test/receiver.py`, `test/test_receiver.py` | The test receiver and its own tests. |
| `contrib/audio_tap_exporter.py`, `test/test_exporter.py` | The Prometheus exporter and its self-check. |

## Checks to run

Run these before you send a change. Before a merge, run every gate with `make verify`.

| Command | What it checks |
|---|---|
| `make verify` | Every gate, stopping at the first failure: `base`, `unit`, `lint`, `receiver-test`, `integration`, `helgrind`, `valgrind`, `asan`, `fuzz` and `trivy`. Takes over an hour at the default `FUZZ_TIME`; `make verify FUZZ_TIME=60` is shorter. `trivy` needs the network. |
| `make check` | `make unit`, `make lint` and `make integration` in turn. |
| `make unit` | Unit tests under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer, against both system cJSON and FreeSWITCH's copy. |
| `make lint` | clang-format, clang-tidy, cppcheck, gcc warnings, shellcheck, banned calls and wall clock reads. Needs the base image (`make base`). |
| `make format` | Rewrites the sources with clang-format. |
| `make receiver-test` | The tests of the test receiver and the metrics exporter. |
| `make integration` | The module in FreeSWITCH 1.11.4 against the test receiver. |

Over TLS, the test receiver's `--slow` takes many seconds to cause backpressure, because its TLS layer reads ahead. Use it with plain `ws://`, or use `--stall-after` to fill the socket.

## Deeper checks

| Command | What it checks |
|---|---|
| `make fuzz` | libFuzzer on the header, options and server message parsers and the fragment reassembly. `FUZZ_TIME` seconds per target (600 by default). |
| `make valgrind` | FreeSWITCH under memcheck through the module's paths, including a SIP hold, a conference mute, a failed service thread, bad receivers and a stop against hangup race. Fails on any invalid read, write or free and any mismatched free, whatever code it is in. Also fails on any other report that involves the module, unless a rule in `test/integration/vg_gate.py` names it as known. |
| `make helgrind` | The same run and gate under helgrind. A new known report needs its own narrow rule with the reason. |
| `make asan` | The integration suite against a module built with AddressSanitizer and UndefinedBehaviorSanitizer. The first report stops FreeSWITCH. No leak check: memcheck does that. |
| `make probe` | Where the media callback's time goes, in a test build. |
| `make adns-check` | libwebsockets async DNS under memcheck. Kept to show why it stays off. |
| `make trivy` | Fixable HIGH and CRITICAL vulnerabilities in the runtime image. |
| `make load` | Steady tapped and untapped calls at the levels in `LOAD_CASES`, and a receiver restart. Results go to `build/load/`. |
| `make integration IT_SOAK=<n>` | Adds a soak test of `n` start, stop and reconnect cycles. |

### What helgrind proves

- It sees only code that ran. A path the tests never reach has no report, good or bad.
- Timing changes the reports. Two runs of the same code can show different lock orders and races.
- A lock order report inside FreeSWITCH may be a false alarm. Helgrind cannot see that a try lock never waits, or that FreeSWITCH releases a read lock on another thread.
- Each rule in `vg_gate.py` is justified by reading the FreeSWITCH source, cited in its comment. `make stress` drives the same thread pairs for real and fails on a hang.
- The gate always fails a report with a module frame that no rule covers.

## Code rules

- Follow the FreeSWITCH style, as `.clang-format` sets it.
- Write the test first. A bug fix comes with a test that failed before it.
- Keep the thread, lock order and lifetime rules in `tap_ws.h` and `tap_reg.h`. Never hold a tap lock across a call into libwebsockets, FreeSWITCH, logging or event firing.
- The media thread only copies audio. It never blocks, allocates per frame, or touches the network.
- Use `tap_mono_us()` for every timeout and duration. `make lint` refuses a wall clock read in the glue unless the line says `wall clock ok` with a reason.

## Comments and decisions

Comment only what the code cannot show, such as a rule that must not be broken or a non-obvious reason. One line where possible. Do not restate the code or narrate history.

- Record a design decision outside the code, in the pull request or your own notes, not in a comment.
- A line that guards a concurrency, memory-safety or security rule keeps one line stating the rule, such as `/* Never attach once an unload has begun. */`. Do not break such a rule without saying so in the pull request.

## Protocol changes

New message types and fields keep version 1, because receivers ignore what they do not know. Update `docs/PROTOCOL.md`, `test/receiver.py` and its tests in the same change. Anything that breaks an existing receiver needs a new version.

## Submitting changes

- One topic per pull request. Each commit message says what changed, why, and how you checked it.
- CI does not run on pull requests. It runs on pushes to `main` that change code, tests, build files or config. Run `make verify` yourself, and say in the pull request which checks you ran and their results.

Contributions are licensed under the [MPL-2.0](LICENSE), the license of this project.
