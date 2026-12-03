# SPDX-License-Identifier: MPL-2.0
# Load test (test/integration/load.py): N tone calls held steady, untapped and tapped, in the release and the
# probe build, and a receiver kill and restart. One fresh FreeSWITCH per case. Every image, volume and
# container name ends in -load, so a run never touches the shared ones. Results: build/load/<case>.json
.DEFAULT_GOAL := mod_audio_tap.so

LOAD_RUNTIME := localhost/mod_audio_tap-load:$(FS_VERSION:v%=%)
LOAD_PROBE := localhost/mod_audio_tap-probe-load:$(FS_VERSION:v%=%)
LOAD_NAMES := IT_IMAGE=localhost/audio-tap-it-load IT_VOLUME=audio-tap-it-load IT_FS=audio-tap-it-fs-load
LOAD_CASES ?= release-50 release-200 release-500 probe-50 probe-200 probe-500 storm-200
LOAD_SECONDS ?= 60
# Taps per receiver process, and the address receivers listen on.
LOAD_PER_RECEIVER ?= 50
LOAD_RX_HOST ?= 127.0.0.1
# Stop before a case when the host has less memory free than this (macOS memory_pressure), or podman hangs.
LOAD_MIN_FREE ?= 20

load:
	$(MAKE) --no-print-directory image RUNTIME_IMAGE=$(LOAD_RUNTIME)
	$(PODMAN) build -q $(IMAGE_ARGS) --build-arg TAP_EXTRA_CFLAGS=-DTAP_PROBE -t $(LOAD_PROBE) -f Containerfile .
	mkdir -p build/load
	@rc=0; for c in $(LOAD_CASES); do \
		if command -v memory_pressure >/dev/null; then \
			free=$$(memory_pressure -Q | sed -n 's/.*percentage: \([0-9]*\)%.*/\1/p'); echo "load: $$free% memory free"; \
			if [ -z "$$free" ] || [ "$$free" -lt $(LOAD_MIN_FREE) ]; then echo "load: stopping before $$c"; rc=1; break; fi; \
		fi; \
		$(PODMAN) info >/dev/null || { echo "load: podman not responding, stopping before $$c"; rc=1; break; }; \
		$(MAKE) --no-print-directory load-case $(LOAD_NAMES) LOAD_CASE=$$c || rc=1; \
	done; $(PODMAN) volume rm -f audio-tap-it-load >/dev/null; exit $$rc

# Two sessions per call: max-sessions and the container's thread limit are raised; info logging, not debug.
load-case: IT_FS_IMAGE = $(if $(filter probe-%,$(LOAD_CASE)),$(LOAD_PROBE),$(LOAD_RUNTIME))
load-case: IT_FS_EXTRA = --pids-limit 8192
load-case: it-setup
	$(PODMAN) run --rm --network none --user 10001:10001 -v $(IT_VOLUME):/it $(IT_IMAGE) sed -i \
		-e 's/"max-sessions" value="400"/"max-sessions" value="1200"/' -e 's/"loglevel" value="debug"/"loglevel" value="info"/g' \
		/it/conf/freeswitch.xml
	$(IT_FS_RUN)
	$(PODMAN) run --rm --network container:$(IT_FS) --pid container:$(IT_FS) --user 10001:10001 --cap-drop ALL \
		--security-opt no-new-privileges --read-only --tmpfs /tmp -e HOME=/tmp -e LOAD_CASE=$(LOAD_CASE) \
		-e LOAD_SECONDS=$(LOAD_SECONDS) -e LOAD_PER_RECEIVER=$(LOAD_PER_RECEIVER) -e LOAD_RX_HOST=$(LOAD_RX_HOST) \
		-v $(IT_VOLUME):/it -v $(CURDIR)/test:/test:ro -w /test/integration \
		$(IT_IMAGE) python -B load.py > build/load/$(LOAD_CASE).json; \
	rc=$$?; $(PODMAN) logs $(IT_FS) > build/load/$(LOAD_CASE).freeswitch.log 2>&1; $(PODMAN) rm -f $(IT_FS) >/dev/null; exit $$rc

.PHONY: load load-case
