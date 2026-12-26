# Build and install

How to build the module from source, which FreeSWITCH it needs, and the patch that stops audio loss on a tap start.

## Build from source

You need FreeSWITCH with its headers and `freeswitch.pc`, libwebsockets 4.5 or later built as below, OpenSSL headers, a C compiler and make. The module is built and tested on Linux only. It uses pthreads, C11 atomics and `explicit_bzero`.

```sh
make
sudo make install    # copies mod_audio_tap.so to FreeSWITCH's modulesdir
cp conf/autoload_configs/audio_tap.conf.xml /usr/local/freeswitch/conf/autoload_configs/
fs_cli -x 'load mod_audio_tap'
```

To load it at start, add `<load module="mod_audio_tap"/>` to `modules.conf.xml`. `make image` builds a container image with FreeSWITCH, libwebsockets and the module. It has no SIP profiles and an empty dialplan, so it is for tests only.

## FreeSWITCH version and patch

Tested with FreeSWITCH v1.11.4. A tap start without audio loss also needs [signalwire/freeswitch#3248](https://github.com/signalwire/freeswitch/pull/3248), commit `c13adcc48c13477680091a1cb235fe694e03dc31`, which is not merged yet. Without it, attaching any media bug (a tap, `uuid_record`) discards inbound audio still queued on that call.

The pull request explains why:

> `switch_core_media_bug_add()` unconditionally calls hard mute with `numeric_arg=0` (introduced in FS-8166, 5a18d02e6). The `SWITCH_MESSAGE_INDICATE_HARD_MUTE` handler then calls `rtp_flush_read_buffer()` every time, even when the channel was never muted.
>
> The result: attaching a media bug to an already-flowing leg drops audio.

The fix flushes only when the mute state changes. The module cannot fix this itself, because the flush happens inside the FreeSWITCH call that adds its media bug.

- A copy is in [patches/freeswitch-3248.patch](../patches/freeswitch-3248.patch) (MPL-1.1), and `Containerfile` applies it. For your own build, run in the FreeSWITCH source tree before building:

  ```sh
  git apply /path/to/mod_audio_tap/patches/freeswitch-3248.patch
  ```

- The module loads and works without the patch. It cannot detect or prevent the loss.
- `Containerfile` applies four more patches to the test image only. They quiet data races that helgrind finds inside FreeSWITCH. A module build does not need them.
- A one-off manual measurement, not reproducible from this repository: 30 tap starts on one SIP call, each with 100 packets queued, flushed 2550 packets without the patch and 0 with it. The integration test `test/integration/test_module.py` queues 60 numbered frames just before a start. With the patch they reach the tap, except any the call reads before the tap attaches. Without it they are lost.
- A start on a hard-muted channel still unmutes and flushes it.

## libwebsockets build options

| CMake option | Value | Why |
|---|---|---|
| `LWS_WITH_SSL` | `ON` (OpenSSL) | `wss://` |
| `LWS_WITH_HTTP_DIGEST_AUTH` | `OFF` | With it, a 401 that names an auth scheme stalls the connection. |
| `LWS_WITH_SYS_ASYNC_DNS` | `OFF` | In 4.5.8 it writes through freed memory when the context is created (`make adns-check`). |
| `LWS_MAX_SMP` | `1` (default) | The module runs one service thread. |

Only 4.5.8 is tested. The `Containerfile` has the full set.
