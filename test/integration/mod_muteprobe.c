/* SPDX-License-Identifier: MPL-2.0 */
/* Test-only: "rtpmute <uuid>" prints SWITCH_RTP_FLAG_MUTE of the audio RTP session. */
#include <switch.h>
SWITCH_MODULE_LOAD_FUNCTION(mod_muteprobe_load);
SWITCH_MODULE_DEFINITION(mod_muteprobe, mod_muteprobe_load, NULL, NULL);

SWITCH_STANDARD_API(rtpmute_fn)
{
	switch_core_session_t *s = cmd ? switch_core_session_locate(cmd) : NULL;
	switch_rtp_t *rtp;

	if (!s) {
		stream->write_function(stream, "-ERR no session");
		return SWITCH_STATUS_SUCCESS;
	}
	rtp = switch_core_media_get_rtp_session(s, SWITCH_MEDIA_TYPE_AUDIO);
	stream->write_function(stream, "%d", rtp ? !!switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_MUTE) : -1);
	switch_core_session_rwunlock(s);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_LOAD_FUNCTION(mod_muteprobe_load)
{
	switch_api_interface_t *api;
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	SWITCH_ADD_API(api, "rtpmute", "rtp mute flag", rtpmute_fn, "<uuid>");
	return SWITCH_STATUS_SUCCESS;
}
