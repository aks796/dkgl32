/* dkgl_port.c -- dkgl's hooks into the port: logging, its folder, fatal
 * errors, GL functions it does not have. Working defaults; edit to fit.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <switch.h>

#include "config.h"
#include "util.h"

static char dkgl_dir[512] = "sdmc:/switch/dkgl";
static void (*log_line)(const char *line);
static void (*log_flush_fn)(void);
static FILE *log_file;
static Mutex log_lock;

static void make_dirs(const char *dir) {
  char tmp[512];
  snprintf(tmp, sizeof tmp, "%s", dir);
  for (char *p = strchr(tmp, '/'); p; p = strchr(p + 1, '/')) {
    if (p == tmp || p[-1] == ':')
      continue;
    *p = '\0';
    mkdir(tmp, 0777);
    *p = '/';
  }
  mkdir(tmp, 0777);
}

void dkgl_set_dir(const char *dir) {
  snprintf(dkgl_dir, sizeof dkgl_dir, "%s", dir);
  make_dirs(dkgl_dir);
}

void dkgl_set_log(void (*line)(const char *line), void (*flush)(void)) {
  log_line = line;
  log_flush_fn = flush;
}

void dkgl_log(const char *fmt, ...) {
  char line[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  size_t n = strlen(line);
  while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
    line[--n] = '\0';
  const char *text = strncmp(line, "dkgl: ", 6) ? line : line + 6;
  if (log_line) {
    char out[1040];
    snprintf(out, sizeof out, "[dkgl] %s", text);
    log_line(out);
    return;
  }
  mutexLock(&log_lock);
  if (!log_file) {
    make_dirs(dkgl_dir);
    log_file = fopen(dkgl_path("dkgl.log"), "w");
  }
  if (log_file)
    fprintf(log_file, "[dkgl] %s\n", text);
  mutexUnlock(&log_lock);
}

void dkgl_log_flush(void) {
  if (log_flush_fn) {
    log_flush_fn();
    return;
  }
  mutexLock(&log_lock);
  if (log_file)
    fflush(log_file);
  mutexUnlock(&log_lock);
}

const char *dkgl_path(const char *name) {
  static char bufs[4][600];
  static unsigned rr;
  char *out = bufs[__atomic_fetch_add(&rr, 1, __ATOMIC_RELAXED) & 3];
  snprintf(out, sizeof bufs[0], "%s/%s", dkgl_dir, name);
  return out;
}

void dkgl_fatal_error(const char *fmt, ...) {
  char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  dkgl_log("fatal: %s", msg);
  dkgl_log_flush();
  ErrorApplicationConfig c;
  if (R_SUCCEEDED(errorApplicationCreate(&c, msg, NULL)))
    errorApplicationShow(&c);
  exit(1);
}

// GL functions dkgl does not have: engines that check extension pointers for
// NULL (Godot, Unity's optional extensions) skip them. An engine that calls
// whatever it got back would need a stub that logs and returns 0 instead.
void *dkgl_missing_proc(const char *name) {
  if (dkgl_rate_limit("missing proc", name, 1))
    dkgl_log("eglGetProcAddress(%s): not implemented", name);
  return NULL;
}

int dkgl_rate_limit(const char *key_a, const char *key_b, unsigned int budget) {
  static struct {
    uint64_t key;
    unsigned count;
  } slots[64];
  static Mutex lock;
  uint64_t key = 1469598103934665603ull;
  for (const char *p = key_a ? key_a : ""; *p; p++)
    key = (key ^ (uint8_t)*p) * 1099511628211ull;
  key ^= 0x2e;
  for (const char *p = key_b ? key_b : ""; *p; p++)
    key = (key ^ (uint8_t)*p) * 1099511628211ull;
  mutexLock(&lock);
  unsigned count = budget + 2; // (table full: quiet)
  for (unsigned i = 0; i < 64; i++) {
    const unsigned k = (unsigned)((key + i) % 64);
    if (!slots[k].key || slots[k].key == key) {
      slots[k].key = key;
      count = ++slots[k].count;
      break;
    }
  }
  mutexUnlock(&lock);
  if (count == budget + 1)
    dkgl_log("further \"%s%s%s\" messages suppressed", key_a ? key_a : "", key_b && *key_b ? "." : "",
             key_b ? key_b : "");
  return count <= budget;
}
