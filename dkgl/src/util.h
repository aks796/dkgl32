/* util.h -- what dkgl's sources ask of the port: logging and where its
 * files go. Implemented in dkgl_port.c. */
#ifndef DKGL_PORT_UTIL_H
#define DKGL_PORT_UTIL_H

#include <stdint.h>

// into the log (dkgl's lines may end in \n; the sink adds its own)
void dkgl_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define debugPrintf dkgl_log

// "<dkgl dir>/<name>": dkgl's shader cache and debug files (a few rotating
// buffers)
const char *dkgl_path(const char *name);

// the log onto the card now (before a fatal error)
void dkgl_log_flush(void);
#define debug_log_flush dkgl_log_flush
static inline void thread_registry_report_cpu(void) {}

// 1 for the first budget messages of a kind (key_a.key_b), then 0
int dkgl_rate_limit(const char *key_a, const char *key_b, unsigned int budget);
#define debug_rate_limit dkgl_rate_limit

// a GL function dkgl does not have (eglGetProcAddress): NULL, logged once
void *dkgl_missing_proc(const char *name);

#endif
