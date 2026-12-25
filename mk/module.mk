# SPDX-License-Identifier: MPL-2.0
.DEFAULT_GOAL := mod_audio_tap.so

MODULE_PURE := core capture reg evq
CORE_TESTS += $(MODULE_PURE)
CORE_SRC += $(MODULE_PURE:%=tap_%.c)
CORE_RUN += CORE_TESTS="$(CORE_TESTS)" CORE_SRC="$(CORE_SRC)"

# The registry and the event queue under real threads: ThreadSanitizer for races, AddressSanitizer for use after free.
unit: unit-threads

unit-threads: core-image
	$(CORE_RUN) -f mk/module.mk unit-threads-in

unit-threads-in:
	clang $(CORE_CFLAGS) -fsanitize=thread test/unit/reg_tsan.c tap_reg.c -lpthread -o build/reg_tsan
	TSAN_OPTIONS=halt_on_error=1 build/reg_tsan
	clang $(CORE_CFLAGS) $(CORE_SAN) test/unit/reg_tsan.c tap_reg.c -lpthread -o build/reg_asan
	ASAN_OPTIONS=detect_leaks=1 build/reg_asan
	clang $(CORE_CFLAGS) -fsanitize=thread test/unit/evq_tsan.c tap_evq.c -lpthread -o build/evq_tsan
	TSAN_OPTIONS=halt_on_error=1 build/evq_tsan
	clang $(CORE_CFLAGS) $(CORE_SAN) test/unit/evq_tsan.c tap_evq.c -lpthread -o build/evq_asan
	ASAN_OPTIONS=detect_leaks=1 build/evq_asan

.PHONY: unit-threads unit-threads-in

# The FreeSWITCH test container has no network beyond loopback; IT_CRED is test-only.
IT_IMAGE := localhost/audio-tap-it
IT_VOLUME := audio-tap-it
IT_FS := audio-tap-it-fs
IT_SECONDS ?= 30
IT_CONCURRENT ?= 50
IT_SOAK ?= 0
PYTEST_IT ?=
IT_TESTS ?= test_module.py test_conference.py
IT_FS_RUN = $(PODMAN) run -d --name $(IT_FS) --network none --user 10001:10001 --cap-drop ALL \
	--security-opt no-new-privileges --read-only --tmpfs /tmp -e SSL_CERT_FILE=/it/pki/sys-ca.crt \
	-e "IT_CRED=it-user:pa ss:7f3a9c" --sysctl net.ipv4.ip_unprivileged_port_start=53 \
	$(if $(IT_RESOLV),-v $(IT_RESOLV):/etc/resolv.conf:ro) \
	$(foreach d,db log run recordings cache storage,--tmpfs /usr/local/freeswitch/$(d):mode=1777) \
	-v $(IT_VOLUME):/it $(IT_PRELOAD) $(IT_FS_EXTRA) $(IT_PROBE_MOUNT) $(IT_FS_IMAGE) $(IT_FS_CMD)
IT_FS_IMAGE ?= $(RUNTIME_IMAGE)
IT_RESOLV ?= $(CURDIR)/build/it/resolv.conf
IT_FS_CMD ?= freeswitch -nonat -nf -nort -c -conf /it/conf -log /usr/local/freeswitch/log -db /usr/local/freeswitch/db

it-image:
	$(PODMAN) build -q --build-arg PYTHON_IMAGE=$(PYTHON_IMAGE) -t $(IT_IMAGE) -f test/integration/Containerfile test

# Fresh volume: test config, throwaway PKI, a random event socket password.
it-setup: it-image
	mkdir -p build/it && printf 'nameserver 127.0.0.1\noptions timeout:3 attempts:2\n' > build/it/resolv.conf
	-$(PODMAN) rm -f $(IT_FS) >/dev/null 2>&1
	-$(PODMAN) volume rm -f $(IT_VOLUME) >/dev/null 2>&1
	$(PODMAN) volume create $(IT_VOLUME) >/dev/null
	$(PODMAN) run --rm --network none --user 0:0 -v $(IT_VOLUME):/it -v $(CURDIR)/test:/src:ro $(IT_IMAGE) sh -c '\
		mkdir -p /it/out && cp -r /src/integration/conf /it/conf && sh /src/pki/gen.sh /it/pki >/dev/null 2>&1 && \
		python -c "import secrets; print(secrets.token_hex(16))" > /it/esl.pw && chmod 600 /it/esl.pw && \
		chown -R 10001:10001 /it && chmod 700 /it/pki'

# A test-only lws_service that can be made to fail, preloaded for integration and valgrind runs only.
LWS_FAIL := $(CURDIR)/build/it/lws_fail.so

lws-fail: image
	mkdir -p build/it
	$(PODMAN) run --rm --network none --user 0:0 --cap-drop ALL --security-opt no-new-privileges \
		-v $(CURDIR)/test/integration:/src:ro -v $(CURDIR)/build/it:/out $(BASE_IMAGE) sh -c '\
		so=$$(basename $$(ls /usr/local/lib/libwebsockets.so.[0-9]* | head -n 1)) && \
		cc -shared -fPIC -O2 -Wall -Wextra -Werror -DLWS_SONAME="\"$$so\"" -o /out/lws_fail.so /src/lws_fail.c -ldl'

# Test only: reads the RTP hard mute flag, for test_conference.py.
MUTE_PROBE := $(CURDIR)/build/it/mod_muteprobe.so

mute-probe: image
	mkdir -p build/it
	$(PODMAN) run --rm --network none --user 0:0 --cap-drop ALL --security-opt no-new-privileges \
		-v $(CURDIR)/test/integration:/src:ro -v $(CURDIR)/build/it:/out $(BASE_IMAGE) sh -c '\
		cc -shared -fPIC -O2 -Wall -Werror -o /out/mod_muteprobe.so /src/mod_muteprobe.c $$(pkg-config --cflags freeswitch)'

# Test only: widens mod_sofia's codec write then sofia_mutex window. Preloaded for `make stress` only.
CODEC_SLOW := $(CURDIR)/build/it/codec_write_slow.so

codec-slow: image
	mkdir -p build/it
	$(PODMAN) run --rm --network none --user 0:0 --cap-drop ALL --security-opt no-new-privileges \
		-v $(CURDIR)/test/integration:/src:ro -v $(CURDIR)/build/it:/out $(BASE_IMAGE) sh -c '\
		cc -shared -fPIC -O2 -Wall -Wextra -Werror -o /out/codec_write_slow.so /src/codec_write_slow.c -ldl'

# Test only: a media bug add that fails on demand, for test_bug_add_fails. Preloaded for `make integration` only.
BUG_ADD_FAIL := $(CURDIR)/build/it/bug_add_fail.so

bug-add-fail: image
	mkdir -p build/it
	$(PODMAN) run --rm --network none --user 0:0 --cap-drop ALL --security-opt no-new-privileges \
		-v $(CURDIR)/test/integration:/src:ro -v $(CURDIR)/build/it:/out $(BASE_IMAGE) sh -c '\
		cc -shared -fPIC -O2 -Wall -Wextra -Werror -o /out/bug_add_fail.so /src/bug_add_fail.c -ldl'

# Test only: holds an audio_tap::connect event for 3 s while a flag file exists, as a blocked event queue would.
EVENT_SLOW := $(CURDIR)/build/it/event_slow.so

event-slow: image
	mkdir -p build/it
	$(PODMAN) run --rm --network none --user 0:0 --cap-drop ALL --security-opt no-new-privileges \
		-v $(CURDIR)/test/integration:/src:ro -v $(CURDIR)/build/it:/out $(BASE_IMAGE) sh -c '\
		cc -shared -fPIC -O2 -Wall -Wextra -Werror -o /out/event_slow.so /src/event_slow.c -ldl $$(pkg-config --cflags freeswitch)'

integration valgrind: IT_PRELOAD = -v $(LWS_FAIL):/lws_fail.so:ro -e LD_PRELOAD=/lws_fail.so
integration: IT_PRELOAD = -v $(LWS_FAIL):/lws_fail.so:ro -v $(BUG_ADD_FAIL):/bug_add_fail.so:ro \
	-v $(EVENT_SLOW):/event_slow.so:ro -e LD_PRELOAD=/lws_fail.so:/bug_add_fail.so:/event_slow.so
integration: IT_PROBE_MOUNT = -v $(MUTE_PROBE):/usr/local/freeswitch/mod/mod_muteprobe.so:ro
integration: image it-setup lws-fail mute-probe bug-add-fail event-slow
	$(IT_FS_RUN)
	mkdir -p build/it
	$(PODMAN) run --rm --network container:$(IT_FS) --pid container:$(IT_FS) --user 10001:10001 --cap-drop ALL \
		--security-opt no-new-privileges --read-only --tmpfs /tmp -e HOME=/tmp -e IT_CALL_SECONDS=$(IT_SECONDS) \
		-e IT_CONCURRENT=$(IT_CONCURRENT) -e IT_SOAK=$(IT_SOAK) \
		-v $(IT_VOLUME):/it -v $(CURDIR)/test:/test:ro -v $(CURDIR)/contrib:/contrib:ro -w /test/integration $(IT_IMAGE) \
		python -B -m pytest -p no:cacheprovider -q -rs $(PYTEST_IT) $(IT_TESTS); \
	rc=$$?; $(PODMAN) logs $(IT_FS) > build/it/freeswitch.log 2>&1; $(PODMAN) rm -f $(IT_FS) >/dev/null; exit $$rc

.PHONY: it-image it-setup lws-fail mute-probe codec-slow bug-add-fail event-slow integration

# The thread pairs behind the helgrind reports, driven at the same moment many times (test_stress.py).
stress: codec-slow
	$(MAKE) --no-print-directory integration IT_TESTS=test_stress.py PYTEST_IT=-s \
		IT_PRELOAD="-v $(LWS_FAIL):/lws_fail.so:ro -v $(CODEC_SLOW):/codec_write_slow.so:ro \
		-e LD_PRELOAD=/lws_fail.so:/codec_write_slow.so"

.PHONY: stress

# Every check a change must pass before review. Fuzzing, valgrind and trivy run separately.
check: unit lint integration

.PHONY: check

# -vg keeps module frames named; vg_gate.py fails on any unknown module report.
VG_IMAGE := localhost/mod_audio_tap-valgrind:$(FS_VERSION:v%=%)
VG_DEBUG_IMAGE = $(VG_IMAGE)-debug
VG_TOOL ?= memcheck
VG_FLAGS_memcheck := --track-origins=yes --leak-check=full --show-leak-kinds=definite,indirect,possible --errors-for-leak-kinds=definite
VG_FLAGS_helgrind :=
VG_FLAGS := --tool=$(VG_TOOL) $(VG_FLAGS_$(VG_TOOL)) --num-callers=30 --error-limit=no --log-file=/it/out/$(VG_TOOL).log

valgrind: it-setup lws-fail
	$(PODMAN) build -q $(IMAGE_ARGS) --build-arg 'TAP_EXTRA_CFLAGS=-g -O1 -fno-omit-frame-pointer' -t $(VG_DEBUG_IMAGE) -f Containerfile .
	$(PODMAN) build -q --build-arg RUNTIME_IMAGE=$(VG_DEBUG_IMAGE) -t $(VG_IMAGE) -f test/integration/Containerfile.valgrind test
	$(MAKE) --no-print-directory it-fs IT_FS_IMAGE=$(VG_IMAGE) IT_PRELOAD="$(IT_PRELOAD)" \
		IT_FS_CMD="valgrind $(VG_FLAGS) $(IT_FS_CMD) -vg"
	mkdir -p build/it
	$(PODMAN) run --rm --network container:$(IT_FS) --user 10001:10001 --cap-drop ALL \
		--security-opt no-new-privileges --read-only --tmpfs /tmp -e HOME=/tmp \
		-v $(IT_VOLUME):/it -v $(CURDIR)/test:/test:ro -w /test/integration $(IT_IMAGE) python -B valgrind_run.py; \
	rc=$$?; $(PODMAN) wait $(IT_FS) >/dev/null; $(PODMAN) logs $(IT_FS) > build/it/freeswitch-valgrind.log 2>&1; \
	$(PODMAN) run --rm -v $(IT_VOLUME):/it:ro $(IT_IMAGE) cat /it/out/$(VG_TOOL).log > build/it/$(VG_TOOL).log; \
	$(PODMAN) rm -f $(IT_FS) >/dev/null; exit $$rc
	$(PODMAN) run --rm --network none --cap-drop ALL --security-opt no-new-privileges --read-only --tmpfs /tmp \
		-v $(CURDIR):/src:ro -w /src $(IT_IMAGE) sh -c 'python -B test/integration/vg_gate_test.py && \
		python -B test/integration/vg_gate.py build/it/$(VG_TOOL).log .'

# The same run under helgrind (lock order and data races). Report: build/it/helgrind.log
helgrind:
	$(MAKE) --no-print-directory valgrind VG_TOOL=helgrind

it-fs:
	$(IT_FS_RUN)

.PHONY: valgrind helgrind it-fs

GLUE_SRC := mod_audio_tap.c tap_ws.c
lint: lint-module

lint-module: core-image
	@if grep -nE 'switch_(micro_|epoch_)?time_now *\(|CLOCK_REALTIME' $(GLUE_SRC) tap_ws.h | grep -v 'wall clock ok'; then \
		echo "wall clock in the glue: use tap_mono_us(), or tag the line 'wall clock ok' with a reason"; exit 1; fi
	rm -rf build/hdr && mkdir -p build/hdr
	$(PODMAN) create --name audio-tap-hdr $(BASE_IMAGE) >/dev/null
	$(PODMAN) cp audio-tap-hdr:/usr/local/freeswitch/include/freeswitch build/hdr/ && \
	$(PODMAN) cp audio-tap-hdr:/usr/local/include build/hdr/local && \
	$(PODMAN) cp audio-tap-hdr:/usr/include/openssl build/hdr/; rc=$$?; \
	$(PODMAN) rm audio-tap-hdr >/dev/null; exit $$rc
	$(PODMAN) run --rm --network none --read-only --tmpfs /tmp --cap-drop all --security-opt no-new-privileges \
		--userns keep-id -v $(CURDIR):/src:ro $(CORE_IMAGE) sh -c 'cppcheck --enable=warning,style,performance,portability \
		--check-level=exhaustive --inline-suppr --suppress=missingIncludeSystem --suppress=missingInclude \
		-DOPENSSL_CONFIGURED_API=30000 -I build/hdr/freeswitch -I build/hdr/local -I build/hdr -I . $(GLUE_SRC) \
		2>&1 | grep -E "^(mod_audio_tap|tap_ws)\.c:" -A2 > /tmp/glue.txt; cat /tmp/glue.txt; test ! -s /tmp/glue.txt'

.PHONY: lint-module

# The integration suite against an ASan and UBSan build; the first report kills FreeSWITCH. Leak checks stay
# with memcheck: the container is killed, so LeakSanitizer would never run. The grep catches a late report.
ASAN_IMAGE := localhost/mod_audio_tap-asan:$(FS_VERSION:v%=%)
ASAN_CFLAGS := -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -U_FORTIFY_SOURCE
# verify_asan_link_order=0: the preloaded lws_fail.so comes before libasan.
ASAN_ENV := -e ASAN_OPTIONS=halt_on_error=1:abort_on_error=1:detect_leaks=0:verify_asan_link_order=0 \
	-e UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1

asan:
	$(PODMAN) build -q $(IMAGE_ARGS) --build-arg 'TAP_EXTRA_CFLAGS=$(ASAN_CFLAGS)' -t $(ASAN_IMAGE)-build -f Containerfile .
	$(PODMAN) build -q --build-arg RUNTIME_IMAGE=$(ASAN_IMAGE)-build -t $(ASAN_IMAGE) -f test/integration/Containerfile.asan test
	rm -f build/it/freeswitch.log
	@rc=0; $(MAKE) --no-print-directory integration IT_FS_IMAGE=$(ASAN_IMAGE) IT_FS_EXTRA='$(ASAN_ENV)' || rc=1; \
	if grep -aE -A40 'ERROR: [A-Za-z]*Sanitizer|:[0-9]+:[0-9]+: runtime error:' build/it/freeswitch.log; then rc=1; fi; \
	exit $$rc

.PHONY: asan

# Every gate, one after another, before a merge. Stops at the first failure.
VERIFY := base unit lint receiver-test integration stress helgrind valgrind asan fuzz trivy

verify:
	@set -e; for t in $(VERIFY); do echo "== verify: $$t"; $(MAKE) --no-print-directory $$t; done
	@echo "== verify: all passed"

.PHONY: verify

PROBE_IMAGE := localhost/mod_audio_tap-probe:$(FS_VERSION:v%=%)

probe:
	$(PODMAN) build -q $(IMAGE_ARGS) --build-arg TAP_EXTRA_CFLAGS=-DTAP_PROBE -t $(PROBE_IMAGE) -f Containerfile .
	$(MAKE) --no-print-directory integration IT_FS_IMAGE=$(PROBE_IMAGE) IT_PRELOAD= PYTEST_IT="-s -rA -k probe"

.PHONY: probe

ADNS_IMAGE := localhost/mod_audio_tap-adns:test
ADNS_MAKE = $(MAKE) --no-print-directory valgrind RUNTIME_IMAGE=$(ADNS_IMAGE) VG_IMAGE=$(ADNS_IMAGE)-vg \
	LWS_EXTRA_CMAKE=-DLWS_WITH_SYS_ASYNC_DNS=ON
IMAGE_ARGS += --build-arg LWS_EXTRA_CMAKE=$(LWS_EXTRA_CMAKE)

adns-check:
	mkdir -p build/it
	printf 'nameserver 127.0.0.1\n' > build/it/resolv-local.conf
	-$(ADNS_MAKE) IT_RESOLV=
	cp build/it/memcheck.log build/it/adns-default.log
	-$(ADNS_MAKE) IT_RESOLV=$(CURDIR)/build/it/resolv-local.conf
	cp build/it/memcheck.log build/it/adns-local.log

.PHONY: adns-check

# Known HIGH and CRITICAL vulnerabilities with a fix, in the runtime image. Trivy is pinned by digest.
TRIVY_IMG := docker.io/aquasec/trivy:0.76.2@sha256:8f6bb947dbc528902e11f2f5be52f7b519f6a39d5d148f41166f2040499768fb

trivy: image
	mkdir -p build/trivy
	$(PODMAN) save -q -o build/trivy/img.tar $(RUNTIME_IMAGE)
	$(PODMAN) run --rm --cap-drop ALL --security-opt no-new-privileges -v audio-tap-trivy-cache:/root/.cache \
		-v $(CURDIR)/build/trivy:/in:ro $(TRIVY_IMG) image --quiet --input /in/img.tar --severity HIGH,CRITICAL \
		--ignore-unfixed --exit-code 1; rc=$$?; rm -f build/trivy/img.tar; exit $$rc

.PHONY: trivy
