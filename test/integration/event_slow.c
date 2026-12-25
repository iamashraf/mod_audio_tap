/* SPDX-License-Identifier: MPL-2.0
 * Preloaded into the FreeSWITCH test container for `make integration` only. While /it/out/slow-connect-event
 * exists, firing an audio_tap::connect event takes 3 s, as if FreeSWITCH's event queue were full and the push
 * blocked. Every other event passes at once. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <switch.h>
#include <unistd.h>

static switch_status_t (*real)(const char *, const char *, int, switch_event_t **, void *);

/* Resolved at load, so no event thread races to fill the pointer. Child processes of FreeSWITCH (the config's
 * exec-set runs cat) inherit LD_PRELOAD and have no such symbol: they must not abort here. */
__attribute__((constructor)) static void resolve(void)
{
	real = (switch_status_t(*)(const char *, const char *, int, switch_event_t **, void *))dlsym(
		RTLD_NEXT, "switch_event_fire_detailed");
}

SWITCH_DECLARE(switch_status_t)
switch_event_fire_detailed(const char *file, const char *func, int line, switch_event_t **event, void *user_data)
{
	if (!real) { abort(); }
	if (event && *event && (*event)->subclass_name && !strcmp((*event)->subclass_name, "audio_tap::connect") &&
		access("/it/out/slow-connect-event", F_OK) == 0) {
		sleep(3);
	}
	return real(file, func, line, event, user_data);
}
