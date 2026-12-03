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
	$(PODMAN) run --rm --network container:$(IT_FS) --user 10001:10001 --cap-drop ALL \
		--security-opt no-new-privileges --read-only --tmpfs /tmp -e HOME=/tmp -e IT_CALL_SECONDS=$(IT_SECONDS) \
		-v $(IT_VOLUME):/it -v $(CURDIR)/test:/test:ro -w /test/integration $(IT_IMAGE) \
		python -B -m pytest -p no:cacheprovider -q -rs $(PYTEST_IT) test_module.py; \
	rc=$$?; $(PODMAN) logs $(IT_FS) > build/it/freeswitch.log 2>&1; $(PODMAN) rm -f $(IT_FS) >/dev/null; exit $$rc

.PHONY: it-image it-setup integration
