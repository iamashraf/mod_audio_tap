/* SPDX-License-Identifier: MPL-2.0
 * Preloaded into the FreeSWITCH test container for `make integration` only. While /it/out/fail-bug-add exists,
 * adding an audio_tap media bug fails after 500 ms: long enough for the service thread to see the listed tap. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int switch_core_media_bug_add(void *session, const char *function, const char *target, void *callback,
							  void *user_data, time_t stop_time, unsigned flags, void **new_bug)
{
	static int (*real)(void *, const char *, const char *, void *, void *, time_t, unsigned, void **);

	if (!real) {
		real = (int (*)(void *, const char *, const char *, void *, void *, time_t, unsigned, void **))dlsym(
			RTLD_NEXT, "switch_core_media_bug_add");
		if (!real) { abort(); }
	}
	if (function && !strcmp(function, "audio_tap") && access("/it/out/fail-bug-add", F_OK) == 0) {
		usleep(500 * 1000);
		return 1; /* SWITCH_STATUS_FALSE */
	}
	return real(session, function, target, callback, user_data, stop_time, flags, new_bug);
}
