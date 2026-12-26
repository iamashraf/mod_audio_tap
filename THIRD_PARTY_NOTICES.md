# Third-party notices

mod_audio_tap is MPL-2.0 ([LICENSE](LICENSE)). This file lists the third-party software that the build, the runtime image and the tests use. This repository includes none of it, except one FreeSWITCH patch and one code of conduct text (below). The container builds fetch everything else at a pinned commit, digest or hash.

The repository ships no binaries. If you publish an image built from it, you take on the licences of what it contains, including the LGPL source terms of sofia-sip, spandsp and libsndfile.

## How the licences were checked

- **Source.** Read in the licence file at the commit pinned in `versions.env` or the Containerfile.
- **Package.** Read in the Debian copyright file or the Python package metadata inside the built image.
- **Not verified.** Not read here. The stated licence is the project's own claim.

## Included in this repository

| File | Origin | Licence | Checked |
|---|---|---|---|
| `patches/freeswitch-3248.patch` | Diff of FreeSWITCH commit `c13adcc`, [pull request 3248](https://github.com/signalwire/freeswitch/pull/3248), not merged upstream, by mirceabh | MPL-1.1, not MPL-2.0; full text in [licences/MPL-1.1.txt](licences/MPL-1.1.txt). The file it changes, `src/switch_core_media.c`, states "Version: MPL 1.1". | Source (that file's header at `c13adcc`) |
| `patches/freeswitch-queue-size.patch` | Written for this project against FreeSWITCH v1.11.4. Takes the queue lock in `switch_apr_queue_size`. Only the test image applies it. | Apache-2.0, not MPL-2.0. The file it changes, `src/switch_apr_queue.c`, carries the Apache License 2.0 header (from APR). | Source (that file's header at v1.11.4) |
| `patches/freeswitch-hostname.patch` | Written for this project against FreeSWITCH v1.11.4. Writes `runtime.hostname` only when the name changes. Only the test image applies it. | MPL-1.1, not MPL-2.0; full text in [licences/MPL-1.1.txt](licences/MPL-1.1.txt). The file it changes, `src/switch_core.c`, states "Version: MPL 1.1". | Source (that file's header at v1.11.4) |
| `patches/freeswitch-pool-cleanup.patch` | Written for this project against FreeSWITCH v1.11.4. Takes the pool mutex in `fspr_pool_cleanup_register` and `fspr_pool_cleanup_kill`. Only the test image applies it. | Apache-2.0, not MPL-2.0. The file it changes, `libs/apr/memory/unix/fspr_pools.c`, carries the Apache License 2.0 header (from APR). | Source (that file's header at v1.11.4) |
| `patches/freeswitch-hard-mute.patch` | Written for this project against FreeSWITCH v1.11.4. Skips the hard mute off that a media bug attach sends when the leg is not muted. Only the test image applies it. | MPL-1.1, not MPL-2.0; full text in [licences/MPL-1.1.txt](licences/MPL-1.1.txt). The file it changes, `src/switch_core_media.c`, states "Version: MPL 1.1". | Source (that file's header at v1.11.4) |
| `CODE_OF_CONDUCT.md` | [Contributor Covenant](https://www.contributor-covenant.org) 2.1, by the Contributor Covenant authors. Only the contact method is changed. | CC BY 4.0, credited in the file | Source |

## Runtime image

The module links libwebsockets, OpenSSL and FreeSWITCH. The other entries come with FreeSWITCH.

| Component | Version | Licence | Checked |
|---|---|---|---|
| libwebsockets | v4.5.8 (`LWS_COMMIT`) | MIT. A few files keep BSD-2, BSD-3, zlib or Apache-2.0 terms; the LICENSE file lists them. | Source |
| OpenSSL (`libssl3t64`) | 3.5.9, Debian 13 | Apache-2.0 | Package |
| FreeSWITCH | v1.11.4 (`FS_COMMIT`) | MPL-1.1. Its LICENSE names other licences for bundled libraries; which of them reach this image was not mapped. | Source |
| cJSON, in FreeSWITCH (`src/cJSON.c`) | at `FS_COMMIT` | MIT | Source |
| sofia-sip | v1.13.19 (`SOFIA_COMMIT`) | LGPL-2.1 | Source |
| spandsp | v3.1.1 (`SPANDSP_COMMIT`) | LGPL-2.1 for the library, GPL-2 for its tests | Source |
| Debian 13 base image and libraries | pinned digest | Each package's licence is in `/usr/share/doc/<package>/copyright` in the image. | Package |

The Debian libraries FreeSWITCH needs, with the first licence their copyright file names:

| Package | Licence |
|---|---|
| libcurl4t64 | curl |
| libedit2, libminiupnpc18, libnatpmp1t64 | BSD-3-Clause |
| libjpeg62-turbo | BSD-BY-LC-NE (IJG), zlib |
| libpcre2-8-0 | BSD-3-Clause |
| libsndfile1 | LGPL-2.1+ |
| libspeex1, libspeexdsp1 | BSD-3-Clause |
| libsqlite3-0 | public domain |
| libtiff6 | libtiff (Hylafax) |
| libuuid1 | GPL-2+ and others, per file |
| zlib1g | zlib |
| ca-certificates | GPL-2+ and MPL-2.0 |

## Test tools

None of these ship in the runtime image.

| Tool | Where | Licence | Checked |
|---|---|---|---|
| Python 3.14 | test runner image | PSF-2.0 | Package |
| websockets 17.4 | `test/requirements.txt` | BSD-3-Clause | Package |
| pytest 9.2.0, iniconfig 2.3.1, pluggy 1.7.0 | `test/requirements.txt` | MIT | Package |
| packaging 26.4 | `test/requirements.txt` | Apache-2.0 or BSD-2-Clause | Package |
| pygments 2.21.0 | `test/requirements.txt` | BSD-2-Clause | Package |
| clang, clang-tidy, clang-format, LLVM 19 | tools image | Apache-2.0 with LLVM exception | Package |
| gcc 14 | tools image | GPL-3+ with the GCC runtime exception | Package |
| cppcheck 2.17.1, make, shellcheck 0.10.0 | tools image | GPL-3+ | Package |
| libcjson (Debian) | tools image | MIT | Package |
| valgrind 3.24.0 | valgrind image | GPL-2+ | Package |
| Trivy 0.76.2 | `make trivy` | Apache-2.0 | Not verified |
