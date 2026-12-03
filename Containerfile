# SPDX-License-Identifier: MPL-2.0
# Stages: freeswitch (FreeSWITCH + libwebsockets, with headers) -> builder (module) -> runtime.
# Build through make, which passes the versions from versions.env.
# Sources and package lists live on tmpfs mounts, so they never reach a layer.
ARG DEBIAN=docker.io/library/debian:trixie-slim@sha256:8aa5a7bf5a1955bddbe7d74fcdd0b91ab30e74362a8b73af672b0481b35b44a0

FROM ${DEBIAN} AS freeswitch
ARG FS_VERSION
ARG LWS_VERSION
ARG LWS_COMMIT
ARG SOFIA_COMMIT
ARG SPANDSP_COMMIT
# Full commit ids: git verifies the content it fetches against them.
ARG FS_COMMIT=795228ad43ecc8ebd679d15fc189e66de94c252a

RUN --mount=type=tmpfs,target=/var/lib/apt/lists \
    apt-get update && apt-get install -y --no-install-recommends \
      autoconf automake build-essential ca-certificates cmake git libtool libtool-bin pkg-config uuid-dev \
      libcurl4-openssl-dev libedit-dev libjpeg-dev libminiupnpc-dev libnatpmp-dev libpcre2-dev libsndfile1-dev \
      libspeex-dev libspeexdsp-dev libsqlite3-dev libssl-dev libtiff-dev zlib1g-dev

# fetch <dir> <url> <commit>
RUN printf '%s\n' '#!/bin/sh' 'set -eu' 'git init -q "$1"' 'git -C "$1" fetch -q --depth 1 "$2" "$3"' \
      'git -C "$1" checkout -q FETCH_HEAD' 'test "$(git -C "$1" rev-parse HEAD)" = "$3"' > /usr/local/bin/fetch \
 && chmod 755 /usr/local/bin/fetch

RUN --mount=type=tmpfs,target=/usr/src \
    : "${SPANDSP_COMMIT:?build with make}" \
 && fetch /usr/src/spandsp https://github.com/freeswitch/spandsp "$SPANDSP_COMMIT" \
 && cd /usr/src/spandsp \
 && { { ./bootstrap.sh && ./configure --disable-static && make -j"$(nproc)" && make install; } >/usr/src/build.log 2>&1 \
      || { tail -50 /usr/src/build.log; false; }; }

RUN --mount=type=tmpfs,target=/usr/src \
    : "${SOFIA_COMMIT:?build with make}" \
 && fetch /usr/src/sofia-sip https://github.com/freeswitch/sofia-sip "$SOFIA_COMMIT" \
 && cd /usr/src/sofia-sip \
 && { { ./bootstrap.sh && ./configure --disable-static && make -j"$(nproc)" && make install; } >/usr/src/build.log 2>&1 \
      || { tail -50 /usr/src/build.log; false; }; }

# An empty conf directory stops `make install` from adding the vanilla config and its default passwords.
RUN --mount=type=tmpfs,target=/usr/src \
    : "${FS_VERSION:?build with make}" \
 && git ls-remote https://github.com/signalwire/freeswitch "refs/tags/$FS_VERSION" | grep -q "^$FS_COMMIT" \
 && fetch /usr/src/freeswitch https://github.com/signalwire/freeswitch "$FS_COMMIT" \
 && ldconfig \
 && cd /usr/src/freeswitch \
 && { { ./bootstrap.sh -j \
        && printf '%s\n' applications/mod_commands applications/mod_dptools dialplans/mod_dialplan_xml \
             endpoints/mod_loopback endpoints/mod_sofia event_handlers/mod_event_socket formats/mod_local_stream \
             formats/mod_native_file formats/mod_sndfile formats/mod_tone_stream loggers/mod_console > modules.conf \
        && ./configure --disable-core-odbc-support --disable-libvpx --disable-libyuv --without-png --without-freetype \
        && make -j"$(nproc)" && mkdir -p /usr/local/freeswitch/conf && make install; } >/usr/src/build.log 2>&1 \
      || { tail -80 /usr/src/build.log; false; }; }

# One service thread, so LWS_MAX_SMP stays at its default of 1. The module is only a client:
# no server and no HTTP/2. No digest auth: it stalls on a 401 that names a scheme. No secure streams:
# unused, and they add a default vhost. Async DNS stays off: in this release lws_create_context writes
# through a freed wsi when it sets up the resolver (valgrind, lws_create_adopt_udp), so lookups block the
# service thread. Same hardening as the module itself.
# Extra lws cmake options, for experiments only (make adns-check); empty for every image that ships.
ARG LWS_EXTRA_CMAKE=
RUN --mount=type=tmpfs,target=/usr/src \
    : "${LWS_VERSION:?build with make}" "${LWS_COMMIT:?build with make}" \
 && git ls-remote https://github.com/warmcat/libwebsockets "refs/tags/$LWS_VERSION" "refs/tags/$LWS_VERSION^{}" \
      | grep -q "^$LWS_COMMIT" \
 && fetch /usr/src/lws https://github.com/warmcat/libwebsockets "$LWS_COMMIT" \
 && { { cmake -S /usr/src/lws -B /usr/src/lws/build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_LIBDIR=lib \
          -DLWS_WITH_SSL=ON -DLWS_IPV6=ON -DLWS_WITHOUT_EXTENSIONS=ON -DLWS_WITH_STATIC=OFF \
          -DLWS_WITHOUT_TESTAPPS=ON -DLWS_WITH_MINIMAL_EXAMPLES=OFF -DLWS_WITHOUT_SERVER=ON -DLWS_WITH_HTTP2=OFF \
          -DLWS_WITH_HTTP_DIGEST_AUTH=OFF -DLWS_WITH_SECURE_STREAMS=OFF $LWS_EXTRA_CMAKE \
          -DCMAKE_C_FLAGS="-fstack-protector-strong -D_FORTIFY_SOURCE=3 -Wformat -Werror=format-security" \
          -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-z,relro,-z,now" \
        && cmake --build /usr/src/lws/build -j"$(nproc)" && cmake --install /usr/src/lws/build; } >/usr/src/build.log 2>&1 \
      || { tail -50 /usr/src/build.log; false; }; }

RUN printf '%s\n' /usr/local/freeswitch/lib > /etc/ld.so.conf.d/freeswitch.conf \
 && ldconfig \
 && groupadd -g 10001 freeswitch \
 && useradd -u 10001 -g 10001 -M -d /usr/local/freeswitch -s /usr/sbin/nologin freeswitch \
 && cd /usr/local/freeswitch \
 && mkdir -p cache conf/autoload_configs db log recordings run storage \
 && chown freeswitch:freeswitch cache db log recordings run storage

# Minimal config: no SIP profiles, event socket on loopback with a random password per start.
# mod_local_stream is built but not loaded: it refuses to load without a configured directory.
COPY <<'XML' /usr/local/freeswitch/conf/freeswitch.xml
<?xml version="1.0"?>
<document type="freeswitch/xml">
  <X-PRE-PROCESS cmd="exec-set" data="esl_password=cat /proc/sys/kernel/random/uuid"/>
  <section name="configuration">
    <configuration name="switch.conf">
      <settings/>
    </configuration>
    <configuration name="modules.conf">
      <modules>
        <load module="mod_console"/>
        <load module="mod_event_socket"/>
        <load module="mod_commands"/>
        <load module="mod_dptools"/>
        <load module="mod_dialplan_xml"/>
        <load module="mod_loopback"/>
        <load module="mod_sofia"/>
        <load module="mod_sndfile"/>
        <load module="mod_native_file"/>
        <load module="mod_tone_stream"/>
      </modules>
    </configuration>
    <configuration name="console.conf">
      <mappings>
        <map name="all" value="console,info,notice,warning,err,crit,alert"/>
      </mappings>
      <settings>
        <param name="loglevel" value="info"/>
      </settings>
    </configuration>
    <configuration name="event_socket.conf">
      <settings>
        <param name="listen-ip" value="127.0.0.1"/>
        <param name="listen-port" value="8021"/>
        <param name="password" value="$${esl_password}"/>
      </settings>
    </configuration>
    <configuration name="sofia.conf">
      <profiles/>
    </configuration>
    <X-PRE-PROCESS cmd="include" data="autoload_configs/*.conf.xml"/>
  </section>
  <section name="dialplan">
    <context name="default"/>
  </section>
</document>
XML

ENV PATH=/usr/local/freeswitch/bin:$PATH \
    PKG_CONFIG_PATH=/usr/local/freeswitch/lib/pkgconfig
USER 10001:10001
CMD ["freeswitch", "-nonat", "-nf", "-nort", "-c"]

FROM freeswitch AS builder
USER root
WORKDIR /src
COPY Makefile versions.env *.c *.h ./
COPY mk mk/
# Empty for release images. make probe sets -DTAP_PROBE for a timing build.
ARG TAP_EXTRA_CFLAGS=
RUN make TAP_EXTRA_CFLAGS="$TAP_EXTRA_CFLAGS" && mkdir -p /out/usr/local/freeswitch/mod && make install DESTDIR=/out

FROM ${DEBIAN} AS runtime
RUN --mount=type=tmpfs,target=/var/lib/apt/lists \
    apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates libcurl4t64 libedit2 libjpeg62-turbo libminiupnpc18 libnatpmp1t64 libpcre2-8-0 libsndfile1 \
      libspeex1 libspeexdsp1 libsqlite3-0 libssl3t64 libtiff6 libuuid1 zlib1g \
 && apt-get install -y --no-install-recommends --only-upgrade libzstd1 \
 && groupadd -g 10001 freeswitch \
 && useradd -u 10001 -g 10001 -M -d /usr/local/freeswitch -s /usr/sbin/nologin freeswitch
COPY --from=freeswitch /usr/local/lib/ /usr/local/lib/
COPY --from=freeswitch /usr/local/freeswitch/bin/ /usr/local/freeswitch/bin/
COPY --from=freeswitch /usr/local/freeswitch/lib/ /usr/local/freeswitch/lib/
COPY --from=freeswitch /usr/local/freeswitch/mod/ /usr/local/freeswitch/mod/
COPY --from=freeswitch /usr/local/freeswitch/conf/ /usr/local/freeswitch/conf/
COPY --from=freeswitch /etc/ld.so.conf.d/freeswitch.conf /etc/ld.so.conf.d/
COPY --from=builder /out/ /
COPY conf/autoload_configs/audio_tap.conf.xml /usr/local/freeswitch/conf/autoload_configs/
RUN ldconfig \
 && sed -i 's|<load module="mod_tone_stream"/>|&<load module="mod_audio_tap"/>|' /usr/local/freeswitch/conf/freeswitch.xml \
 && grep -q '<load module="mod_audio_tap"/>' /usr/local/freeswitch/conf/freeswitch.xml \
 && cd /usr/local/freeswitch \
 && mkdir -p cache db log recordings run storage \
 && chown freeswitch:freeswitch cache db log recordings run storage
ENV PATH=/usr/local/freeswitch/bin:$PATH
USER 10001:10001
CMD ["freeswitch", "-nonat", "-nf", "-nort", "-c"]
