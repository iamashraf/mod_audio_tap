# Checks for the pure C core (no FreeSWITCH). Each target runs in the tools container.
# This file is included above the module rule, which must stay the default goal.
.DEFAULT_GOAL := mod_audio_tap.so

FUZZ_TIME ?= 600
CORE_IMAGE := localhost/audio-tap-tools
CORE_RUN = mkdir -p build && podman run --rm --network none --read-only --tmpfs /tmp:exec \
	--cap-drop all --security-opt no-new-privileges --userns keep-id \
	-v $(CURDIR):/src:ro -v $(CURDIR)/build:/src/build $(CORE_IMAGE) make -f mk/core.mk

# The default gnu dialect is needed: strict -std=c11 would hide explicit_bzero.
CORE_CFLAGS := -g -O1 -Wall -Wextra -Werror -DTAP_STANDALONE -I.
CORE_SAN := -fsanitize=address,undefined -fno-sanitize-recover=all

core-image:
	podman build -q -t $(CORE_IMAGE) -f test/Containerfile.tools test

unit: core-image
	$(CORE_RUN) unit-in

# Each test links only the source it covers.
unit-in:
	@for name in $(CORE_TESTS); do \
		clang $(CORE_CFLAGS) $(CORE_SAN) test/unit/$${name}_test.c tap_$${name}.c -lcjson -o build/$${name}_test \
		&& build/$${name}_test || exit 1; \
	done

CORE_TESTS := $(patsubst test/unit/%_test.c,%,$(wildcard test/unit/*_test.c))

.PHONY: core-image unit unit-in

# The private header is not in the root Makefile's HDR list.
mod_audio_tap.so: tap_text.h
