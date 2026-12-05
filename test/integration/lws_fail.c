/* SPDX-License-Identifier: MPL-2.0
 * Preloaded into the FreeSWITCH test container only: lws_service fails while /it/out/fail-service exists.
 * libwebsockets ignores poll() errors, so nothing outside the process can make it fail. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <unistd.h>

int lws_service(void *context, int timeout_ms)
{
	static int (*real)(void *, int);

	if (!real) {
		/* The module's dlopen keeps the library out of RTLD_NEXT's reach: ask for it by name. */
		void *lib = dlopen(LWS_SONAME, RTLD_NOW | RTLD_NOLOAD);

		if (!lib) { abort(); }
		real = (int (*)(void *, int))dlsym(lib, "lws_service");
		if (!real) { abort(); }
	}
	if (access("/it/out/fail-service", F_OK) == 0) { return -1; }
	return real(context, timeout_ms);
}
