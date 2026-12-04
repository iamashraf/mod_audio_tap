# Contributing

How the code is laid out, which checks to run, and the rules a change must keep. mod_audio_tap is listen-only: it streams call audio out and never plays audio in. For a larger change, open an issue first so we can agree on the design.

## Requirements

You need podman and make, because every check runs in a container. Building the module directly (`make`) also needs FreeSWITCH and libwebsockets, as in the README.

## Layout

| Files | What they are |
|---|---|
| `tap_proto.c`, `tap_buffer.c`, `tap_options.c`, `tap_core.c`, `tap_capture.c`, `tap_reg.c` | Pure C with no FreeSWITCH or libwebsockets. Unit tested; `tap_proto.c` and `tap_options.c` are also fuzzed. |
| `mod_audio_tap.c`, `tap_ws.c` | Glue: the API, media bug and config, and the libwebsockets client. Covered by the integration tests. |
| `tap_text.h`, `tap_json.h`, `tap_probe.h` | Private helpers, and the timing probe for test builds. |
| `test/unit/`, `test/fuzz/` | Unit tests and fuzz targets with their seed corpora. |
| `test/integration/` | FreeSWITCH in a container, driven over the event socket. |
| `test/receiver.py`, `test/test_receiver.py` | The test receiver and its own tests. |

## Checks to run

Run these before you send a change.

| Command | What it checks |
|---|---|
| `make check` | `make unit`, `make lint` and `make integration` in turn. |
| `make unit` | Unit tests under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer, against both system cJSON and FreeSWITCH's copy. |
| `make lint` | clang-format, clang-tidy, cppcheck, gcc warnings, shellcheck, banned calls and wall clock reads. Needs the base image (`make base`). |
| `make format` | Rewrites the sources with clang-format. |
| `make receiver-test` | The test receiver's own tests. |
| `make integration` | The module in FreeSWITCH 1.11.4 against the test receiver. |

Over TLS, the test receiver's `--slow` takes many seconds to cause backpressure, because its TLS layer reads ahead. Use it with plain `ws://`, or use `--stall-after` to fill the socket.

## Deeper checks

| Command | What it checks |
|---|---|
| `make fuzz` | libFuzzer on the header, options and server message parsers. `FUZZ_TIME` seconds per target (600 by default). |
| `make valgrind` | FreeSWITCH under memcheck through the module's paths. Fails on any report that involves the module, unless a rule in `test/integration/vg_gate.py` names it as known. |
| `make helgrind` | The same run and gate under helgrind. A new known report needs its own narrow rule with the reason. |
| `make probe` | Where the media callback's time goes, in a test build. |
| `make adns-check` | libwebsockets async DNS under memcheck. Kept to show why it stays off. |
| `make trivy` | Fixable HIGH and CRITICAL vulnerabilities in the runtime image. |
| `make load` | Steady tapped and untapped calls at the levels in `LOAD_CASES`, and a receiver restart. Results go to `build/load/`. |
| `make integration IT_SOAK=<n>` | Adds a soak test of `n` start, stop and reconnect cycles. |

## Code rules

- Follow the FreeSWITCH style, as `.clang-format` sets it.
- Write the test first. A bug fix comes with a test that failed before it.
- Keep the thread, lock order and lifetime rules in `tap_ws.h` and `tap_reg.h`. Never hold a tap lock across a call into libwebsockets, FreeSWITCH, logging or event firing.
- The media thread only copies audio. It never blocks, allocates per frame, or touches the network.
- Use `tap_mono_us()` for every timeout and duration. `make lint` refuses a wall clock read in the glue unless the line says `wall clock ok` with a reason.

## Comments and decisions

A comment states a contract the code cannot show: ownership, return values, preconditions, thread and lock rules. Everything else goes:

- Record a design decision outside the code, in the pull request or your own notes, not in a comment.
- A line that guards a concurrency, memory-safety or security rule keeps one line stating the rule, such as `/* Never attach once an unload has begun. */`. Do not break such a rule without saying so in the pull request.
- `make lint` counts comment lines in each C file against `mk/comments.txt` and fails on any change. After deleting comments, run `make comments-baseline` and commit the lower numbers. Shell, Python, Makefiles, Containerfiles and config are not counted.
- `.claude/skills/delete-comment/SKILL.md` describes the full cleanup and how to prove behaviour did not change.

## Protocol changes

New message types and fields keep version 1, because receivers ignore what they do not know. Update `docs/PROTOCOL.md`, `test/receiver.py` and its tests in the same change. Anything that breaks an existing receiver needs a new version.

## Submitting changes

- One topic per pull request. Each commit message says what changed, why, and how you checked it.
- CI does not run on pull requests. It runs on pushes to `main` that change code, tests, build files or config. Run `make check` and `make receiver-test` yourself, and say in the pull request which checks you ran and their results.

Contributions are licensed under the [MPL-2.0](LICENSE), the license of this project.
