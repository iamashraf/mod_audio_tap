# SPDX-License-Identifier: MPL-2.0
# Out-of-tree build. Needs FreeSWITCH (pkg-config) and libwebsockets >= 4.5.
include versions.env
-include mk/*.mk

SRC := mod_audio_tap.c tap_ws.c tap_proto.c tap_buffer.c tap_options.c tap_core.c tap_capture.c tap_reg.c
HDR := tap_probe.h tap_ws.h tap_proto.h tap_buffer.h tap_options.h tap_json.h tap_core.h tap_capture.h tap_reg.h
VERSION := 0.1.0
HARDEN := -fPIC -fstack-protector-strong -D_FORTIFY_SOURCE=3 -Wformat -Wformat-security -Werror=format-security
# TAP_EXTRA_CFLAGS=-DTAP_PROBE builds the timing probe (tap_probe.h); never for release.
CFLAGS += $(shell pkg-config --cflags freeswitch libwebsockets) $(HARDEN) $(TAP_EXTRA_CFLAGS) -O2 -Wall -Wextra -Werror -Wno-unused-parameter -DTAP_VERSION=\"$(VERSION)\"
LDLIBS += $(shell pkg-config --libs freeswitch libwebsockets) -lssl -lcrypto -lpthread
MODDIR = $(shell pkg-config --variable=modulesdir freeswitch)

mod_audio_tap.so: $(SRC) $(HDR)
	$(CC) $(CFLAGS) -shared -o $@ $(SRC) -Wl,-z,relro,-z,now $(LDLIBS)

install: mod_audio_tap.so
	install -m 755 mod_audio_tap.so $(DESTDIR)$(MODDIR)/

clean:
	rm -rf mod_audio_tap.so build

.PHONY: install clean
