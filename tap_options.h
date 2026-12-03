/* Validation of start options, URLs and headers. No FreeSWITCH dependency. */
#ifndef TAP_OPTIONS_H
#define TAP_OPTIONS_H
#include <stddef.h>

#define TAP_URL_MAX 2048
#define TAP_NAME_MAX 64        /* [A-Za-z0-9_.-] */
#define TAP_HEADERS_MAX 16
#define TAP_HNAME_MAX 64
#define TAP_HVALUE_MAX 1024
#define TAP_BEARER_MAX 4096
#define TAP_OPTIONS_MAX 16384

typedef enum { TAP_MIX_STEREO, TAP_MIX_MONO_CALLER, TAP_MIX_MONO_AGENT, TAP_MIX_MIXED } tap_mix_t;
typedef enum { TAP_SUB_V1, TAP_SUB_DRACHTIO } tap_sub_t;

typedef struct { char name[TAP_HNAME_MAX + 1]; char value[TAP_HVALUE_MAX + 1]; } tap_header_t;

typedef struct {
	char name[TAP_NAME_MAX + 1];       /* "default" */
	int rate;                          /* 8000|16000|24000|48000, default 16000 */
	tap_mix_t mix;
	tap_sub_t subprotocol;
	int subprotocol_set;               /* 0: caller applies the config default */
	char *metadata_json;               /* object, "{}" by default; owned */
	tap_header_t headers[TAP_HEADERS_MAX];
	size_t header_count;
	char bearer[TAP_BEARER_MAX + 1];   /* secret; empty if unset */
} tap_options_t;

/* json may be NULL/empty (defaults). Unknown fields, wrong types and out-of-range values fail.
 * Header names that collide with Host, Authorization, Upgrade, Connection or Sec-WebSocket-*
 * fail. 0 on success; -1 with a reason in err (never containing secret values). */
int tap_options_parse(const char *json, tap_options_t *out, char *err, size_t errlen);
/* Frees owned memory and wipes secrets. Safe after a failed parse. */
void tap_options_free(tap_options_t *o);

typedef struct {
	int tls;
	char host[256];
	int port;                          /* default 80/443 */
	char path[TAP_URL_MAX + 1];        /* includes query, default "/" */
} tap_url_t;

/* Strict ws:// or wss:// parse. Rejects userinfo, fragments, whitespace, control bytes. */
int tap_url_parse(const char *url, tap_url_t *out, char *err, size_t errlen);
/* Copy for logs and status: userinfo removed and query replaced by "?...". */
void tap_url_redact(const char *url, char *out, size_t outlen);
#endif
