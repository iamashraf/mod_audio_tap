# SPDX-License-Identifier: MPL-2.0
# Checks for the pure C core (no FreeSWITCH). Each target runs in the tools container.
# This file is included above the module rule, which must stay the default goal.
.DEFAULT_GOAL := mod_audio_tap.so

FUZZ_TIME ?= 600
CORE_IMAGE := localhost/audio-tap-tools
# The tools image's own user cannot write to build/ on Linux: run as the caller.
HOST_USER = $(shell id -u):$(shell id -g)
CORE_RUN = mkdir -p build && podman run --rm --network none --read-only --tmpfs /tmp:exec \
	--cap-drop all --security-opt no-new-privileges --userns keep-id --user $(HOST_USER) \
	-v $(CURDIR):/src:ro -v $(CURDIR)/build:/src/build $(CORE_IMAGE) make -f mk/core.mk

# The default gnu dialect is needed: strict -std=c11 would hide explicit_bzero.
CORE_CFLAGS := -g -O1 -Wall -Wextra -Werror -DTAP_STANDALONE -I.
CORE_SAN := -fsanitize=address,undefined -fno-sanitize-recover=all

core-image:
	podman build -q -t $(CORE_IMAGE) -f test/Containerfile.tools test

unit: core-image
	$(CORE_RUN) unit-in

# CJSON=system uses Debian's libcjson. CJSON=fs compiles FreeSWITCH's bundled copy, instrumented,
# which is what the module links.
CJSON ?= system
CJSON_INC_fs := -I/opt/fscjson
CJSON_LINK_system := -lcjson
CJSON_LINK_fs = $(CJSON_OBJ) -lm
CJSON_INC = $(CJSON_INC_$(CJSON))
CJSON_LINK = $(CJSON_LINK_$(CJSON))
# $(call build_cjson,extra flags): nothing to build for the system library.
build_cjson = $(if $(filter fs,$(CJSON)),clang -g -O1 $(CORE_SAN) $(1) -I/opt/fscjson -c /opt/fscjson/cJSON.c -o $(CJSON_OBJ))

# Both cJSON builds, then ThreadSanitizer on the buffer. AddressSanitizer includes LeakSanitizer.
unit-in: export ASAN_OPTIONS = detect_leaks=1
unit-in:
	$(MAKE) -f mk/core.mk unit-pass CJSON=system
	$(MAKE) -f mk/core.mk unit-pass CJSON=fs
	clang $(CORE_CFLAGS) -fsanitize=thread test/unit/buffer_tsan.c tap_buffer.c -lpthread -o build/buffer_tsan
	TSAN_OPTIONS=halt_on_error=1 build/buffer_tsan

# Each test links only the source it covers.
unit-pass: CJSON_OBJ = build/unit-cjson.o
unit-pass:
	@echo "== unit tests, cJSON: $(CJSON)"
	$(call build_cjson)
	@for name in $(CORE_TESTS); do \
		clang $(CORE_CFLAGS) $(CJSON_INC) $(CORE_SAN) test/unit/$${name}_test.c tap_$${name}.c $(CJSON_LINK) \
			-o build/$${name}_test_$(CJSON) && build/$${name}_test_$(CJSON) || exit 1; \
	done
	clang $(CORE_CFLAGS) $(CJSON_INC) $(CORE_SAN) -Wl,--wrap=malloc,--wrap=strdup test/unit/oom_test.c tap_proto.c \
		tap_options.c $(CJSON_LINK) -o build/oom_test_$(CJSON)
	build/oom_test_$(CJSON)

CORE_TESTS := proto buffer options

.PHONY: core-image unit unit-in unit-pass

# One container per target, so `make -j5 fuzz` runs them side by side.
FUZZ_SRC_hdr := tap_proto.c
FUZZ_SRC_options := tap_options.c
FUZZ_SRC_server := tap_proto.c
FUZZ_LEN_hdr := 64
FUZZ_LEN_options := 20000
FUZZ_LEN_server := 8192
# The header decoder never reaches cJSON, so it has no FreeSWITCH variant.
FUZZ_FS := fuzz-options-fs fuzz-server-fs

fuzz: fuzz-hdr fuzz-options fuzz-server $(FUZZ_FS)

# Only the checks against FreeSWITCH's cJSON.
fscjson: unit-fs $(FUZZ_FS)

unit-fs: core-image
	$(CORE_RUN) unit-pass CJSON=fs

fuzz-hdr fuzz-options fuzz-server: fuzz-%: core-image
	$(CORE_RUN) fuzz-in-$* FUZZ_TIME=$(FUZZ_TIME)

$(FUZZ_FS): fuzz-%-fs: core-image
	$(CORE_RUN) fuzz-in-$* CJSON=fs FUZZ_TIME=$(FUZZ_TIME)

# New inputs go to build/, the committed seeds are only read.
fuzz-in-%: CJSON_OBJ = build/fuzz-cjson-$*.o
fuzz-in-%:
	@mkdir -p build/corpus-tmp/$*-$(CJSON)
	$(call build_cjson,-fsanitize=fuzzer-no-link)
	clang $(CORE_CFLAGS) $(CJSON_INC) $(CORE_SAN) -fsanitize=fuzzer test/fuzz/$*_fuzz.c $(FUZZ_SRC_$*) $(CJSON_LINK) \
		-o build/$*_fuzz_$(CJSON)
	build/$*_fuzz_$(CJSON) -max_total_time=$(FUZZ_TIME) -max_len=$(FUZZ_LEN_$*) -timeout=10 -print_final_stats=1 \
		-artifact_prefix=build/$*-$(CJSON)- build/corpus-tmp/$*-$(CJSON) test/fuzz/corpus/$*

lint: core-image
	$(CORE_RUN) lint-in

CORE_SRC := tap_proto.c tap_buffer.c tap_options.c
# The greps cover every C file, including the ones that need FreeSWITCH to compile.
LINT_FILES := $(wildcard *.c *.h test/unit/*.c test/fuzz/*.c)
# Disabled checks, each with its reason:
#  DeprecatedOrUnsafeBufferHandling asks for the C11 Annex K functions (memcpy_s), which glibc lacks.
#  easily-swappable-parameters flags the signatures that the public headers fix.
#  cppcheck's missingIncludeSystem: it analyses these sources without reading system headers.
TIDY_CHECKS := -*,bugprone-*,cert-*,clang-analyzer-*,security-*,-clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling,-bugprone-easily-swappable-parameters
# The flags of the module rule, for gcc warnings that clang does not have.
GCC_FLAGS := -fPIC -fstack-protector-strong -D_FORTIFY_SOURCE=3 -Wformat -Wformat-security -Werror=format-security \
	-O2 -Wall -Wextra -Werror -Wno-unused-parameter -DTAP_STANDALONE -I.

# Rewrites the sources, so unlike the checks it mounts them writable.
format: core-image
	podman run --rm --network none --read-only --tmpfs /tmp --cap-drop all --security-opt no-new-privileges \
		--userns keep-id --user $(HOST_USER) -v $(CURDIR):/src $(CORE_IMAGE) clang-format -i --style=file $(LINT_FILES)

lint-in:
	clang-format --dry-run --Werror --style=file $(LINT_FILES)
	@if grep -nE '\b(strcpy|strcat|sprintf|vsprintf|gets|strtok|atoi) *\(' $(LINT_FILES); then \
		echo "banned function"; exit 1; fi
	@if grep -nE '\b(rand|srand|strtok|localtime|gmtime|asctime|ctime) *\(' $(LINT_FILES); then \
		echo "libc call with hidden shared state: use a reentrant one"; exit 1; fi
	@if grep -nE '^[[:space:]]+static ' $(LINT_FILES) | grep -vE '__thread|static ok|static inline'; then \
		echo "static inside a function is hidden shared state: move it, or tag it static ok with a reason"; exit 1; fi
	@if grep -nwE 'volatile' $(LINT_FILES); then echo "volatile is not synchronisation"; exit 1; fi
	@for f in $(CORE_SRC); do gcc $(GCC_FLAGS) -c $$f -o /tmp/$$f.o || exit 1; done
	clang-tidy --quiet --warnings-as-errors='*' --header-filter='.*' --checks='$(TIDY_CHECKS)' $(CORE_SRC) -- -DTAP_STANDALONE -I.
	cppcheck --quiet --error-exitcode=1 --enable=warning,style,performance,portability --inline-suppr \
		--check-level=exhaustive --suppress=missingIncludeSystem -DTAP_STANDALONE -I. $(CORE_SRC)
	shellcheck $(wildcard test/*/*.sh)

.PHONY: fuzz fuzz-hdr fuzz-options fuzz-server $(FUZZ_FS) fscjson unit-fs lint lint-in format

# The private header is not in the root Makefile's HDR list.
mod_audio_tap.so: tap_text.h
