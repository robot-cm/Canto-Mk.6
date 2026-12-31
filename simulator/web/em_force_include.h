/* Web (Emscripten/musl) build compatibility header.
 *
 * Some src/ files rely on <time.h>/<sys/time.h> being pulled in transitively by
 * glibc headers (e.g. src/services/time/cos_service_time.c in the
 * COS_SIMULATOR branch). musl/emscripten does not do that, and src/ must stay
 * untouched for the firmware build, so the web target force-includes this
 * header for every translation unit of cantomk6os_lib.
 */
#ifndef COS_WEB_FORCE_INCLUDE_H
#define COS_WEB_FORCE_INCLUDE_H

#include <time.h>
#include <sys/time.h>

#endif /* COS_WEB_FORCE_INCLUDE_H */
