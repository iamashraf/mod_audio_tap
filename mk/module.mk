# The module's own pure files join the core checks, and the integration test.
# Included after core.mk: it adds to core.mk's lists and passes them into the tools container.
.DEFAULT_GOAL := mod_audio_tap.so

MODULE_PURE := core capture reg
CORE_TESTS += $(MODULE_PURE)
CORE_SRC += $(MODULE_PURE:%=tap_%.c)
# The container runs `make -f mk/core.mk`, which never reads this file: hand the lists over.
CORE_RUN += CORE_TESTS="$(CORE_TESTS)" CORE_SRC="$(CORE_SRC)"

# The registry under real threads: ThreadSanitizer for races, AddressSanitizer for use after free.
unit: unit-threads

unit-threads: core-image
	$(CORE_RUN) -f mk/module.mk unit-threads-in

unit-threads-in:
	clang $(CORE_CFLAGS) -fsanitize=thread test/unit/reg_tsan.c tap_reg.c -lpthread -o build/reg_tsan
	TSAN_OPTIONS=halt_on_error=1 build/reg_tsan
	clang $(CORE_CFLAGS) $(CORE_SAN) test/unit/reg_tsan.c tap_reg.c -lpthread -o build/reg_asan
	ASAN_OPTIONS=detect_leaks=1 build/reg_asan

.PHONY: unit-threads unit-threads-in

# Integration test: the runtime image with a test config, and a runner container in its network
# namespace. The FreeSWITCH container has no network beyond loopback. Artefacts land in build/it.
IT_IMAGE := localhost/audio-tap-it
IT_VOLUME := audio-tap-it
IT_FS := audio-tap-it-fs
IT_SECONDS ?= 30
IT_CONCURRENT ?= 50
IT_SOAK ?= 0
PYTEST_IT ?=
IT_FS_RUN = $(PODMAN) run -d --name $(IT_FS) --network none --user 10001:10001 --cap-drop ALL \
	--security-opt no-new-privileges --read-only --tmpfs /tmp \
	$(foreach d,db log run recordings cache storage,--tmpfs /usr/local/freeswitch/$(d):mode=1777) \
	-v $(IT_VOLUME):/it $(IT_FS_EXTRA) $(IT_FS_IMAGE) $(IT_FS_CMD)
IT_FS_IMAGE ?= $(RUNTIME_IMAGE)
IT_FS_CMD ?= freeswitch -nonat -nf -nort -c -conf /it/conf -log /usr/local/freeswitch/log -db /usr/local/freeswitch/db

it-image:
	$(PODMAN) build -q --build-arg PYTHON_IMAGE=$(PYTHON_IMAGE) -t $(IT_IMAGE) -f test/integration/Containerfile test

# Fresh volume: test config, throwaway PKI, a random event socket password.
it-setup: it-image
	-$(PODMAN) rm -f $(IT_FS) >/dev/null 2>&1
	-$(PODMAN) volume rm -f $(IT_VOLUME) >/dev/null 2>&1
	$(PODMAN) volume create $(IT_VOLUME) >/dev/null
	$(PODMAN) run --rm --network none --user 0:0 -v $(IT_VOLUME):/it -v $(CURDIR)/test:/src:ro $(IT_IMAGE) sh -c '\
		mkdir -p /it/out && cp -r /src/integration/conf /it/conf && sh /src/pki/gen.sh /it/pki >/dev/null 2>&1 && \
		python -c "import secrets; print(secrets.token_hex(16))" > /it/esl.pw && chmod 600 /it/esl.pw && \
		chown -R 10001:10001 /it && chmod 700 /it/pki'

integration: image it-setup
	$(IT_FS_RUN)
	mkdir -p build/it
	$(PODMAN) run --rm --network container:$(IT_FS) --pid container:$(IT_FS) --user 10001:10001 --cap-drop ALL \
		--security-opt no-new-privileges --read-only --tmpfs /tmp -e HOME=/tmp -e IT_CALL_SECONDS=$(IT_SECONDS) \
		-e IT_CONCURRENT=$(IT_CONCURRENT) -e IT_SOAK=$(IT_SOAK) \
		-v $(IT_VOLUME):/it -v $(CURDIR)/test:/test:ro -w /test/integration $(IT_IMAGE) \
		python -B -m pytest -p no:cacheprovider -q -rs $(PYTEST_IT) test_module.py; \
	rc=$$?; $(PODMAN) logs $(IT_FS) > build/it/freeswitch.log 2>&1; $(PODMAN) rm -f $(IT_FS) >/dev/null; exit $$rc

.PHONY: it-image it-setup integration

# FreeSWITCH under valgrind memcheck through one pass of the module's paths. Report: build/it/valgrind.log
# -vg keeps modules mapped at shutdown (src/switch_loadable_module.c do_shutdown, SCF_VG), so their frames
# keep their names in the report.
VG_IMAGE := localhost/mod_audio_tap-valgrind:$(FS_VERSION:v%=%)
VG_TOOL ?= memcheck
VG_FLAGS_memcheck := --leak-check=full --show-leak-kinds=definite,indirect,possible --errors-for-leak-kinds=definite
VG_FLAGS_helgrind :=
VG_FLAGS := --tool=$(VG_TOOL) $(VG_FLAGS_$(VG_TOOL)) --num-callers=30 --error-limit=no --log-file=/it/out/$(VG_TOOL).log

valgrind: image it-setup
	$(PODMAN) build -q --build-arg RUNTIME_IMAGE=$(RUNTIME_IMAGE) -t $(VG_IMAGE) -f test/integration/Containerfile.valgrind test
	$(MAKE) --no-print-directory it-fs IT_FS_IMAGE=$(VG_IMAGE) IT_FS_CMD="valgrind $(VG_FLAGS) $(IT_FS_CMD) -vg"
	mkdir -p build/it
	$(PODMAN) run --rm --network container:$(IT_FS) --user 10001:10001 --cap-drop ALL \
		--security-opt no-new-privileges --read-only --tmpfs /tmp -e HOME=/tmp \
		-v $(IT_VOLUME):/it -v $(CURDIR)/test:/test:ro -w /test/integration $(IT_IMAGE) python -B valgrind_run.py; \
	rc=$$?; $(PODMAN) wait $(IT_FS) >/dev/null; $(PODMAN) logs $(IT_FS) > build/it/freeswitch-valgrind.log 2>&1; \
	$(PODMAN) run --rm -v $(IT_VOLUME):/it:ro $(IT_IMAGE) cat /it/out/$(VG_TOOL).log > build/it/$(VG_TOOL).log; \
	$(PODMAN) rm -f $(IT_FS) >/dev/null; exit $$rc

# The same run under helgrind (lock order and data races). Report: build/it/helgrind.log
helgrind:
	$(MAKE) --no-print-directory valgrind VG_TOOL=helgrind

it-fs:
	$(IT_FS_RUN)

.PHONY: valgrind helgrind it-fs

# cppcheck on the glue files, against the headers of the base image (FreeSWITCH, lws, OpenSSL).
# The core lint covers the pure files; these need FreeSWITCH to compile, which the image build does
# with -Wall -Wextra -Werror. Only findings in our own files count.
GLUE_SRC := mod_audio_tap.c tap_ws.c
lint: lint-module

lint-module: core-image
	@# Timeouts and durations use the monotonic clock: a wall clock step would cut or freeze every tap.
	@if grep -nE 'switch_(micro_)?time_now *\(' $(GLUE_SRC) | grep -v 'wall clock ok'; then \
		echo "wall clock in the glue: use mono_us(), or tag the line 'wall clock ok' with a reason"; exit 1; fi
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
