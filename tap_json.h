/* cJSON: FreeSWITCH's bundled copy in the module, system libcjson in standalone tests. */
#ifndef TAP_JSON_H
#define TAP_JSON_H
#ifdef TAP_STANDALONE
#include <cjson/cJSON.h>
#else
#include <switch.h>
#endif
#endif
