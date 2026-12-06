/* SPDX-License-Identifier: MPL-2.0
 * Preloaded into the FreeSWITCH test container for `make stress` only. While /it/out/slow-codec-write exists, a
 * thread that is not the session's own sleeps 200 ms after taking the session's codec write lock. mod_sofia takes
 * that lock just before sofia_mutex (mod_sofia.c 1604-1605), so this widens the window of the lock order that
 * helgrind reports there. Each sleep appends a line to /it/out/slow-codec-write.hits. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

int switch_core_session_in_thread(void *session);

void switch_core_session_lock_codec_write(void *session)
{
	static void (*real)(void *);

	if (!real) {
		real = (void (*)(void *))dlsym(RTLD_NEXT, "switch_core_session_lock_codec_write");
		if (!real) { abort(); }
	}
	real(session);
	if (access("/it/out/slow-codec-write", F_OK) == 0 && !switch_core_session_in_thread(session)) {
		int fd = open("/it/out/slow-codec-write.hits", O_WRONLY | O_CREAT | O_APPEND, 0644);

		if (fd >= 0) {
			if (write(fd, "1\n", 2) < 0) { /* the count is only evidence */ }
			close(fd);
		}
		usleep(200 * 1000);
	}
}
