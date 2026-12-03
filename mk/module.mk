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
