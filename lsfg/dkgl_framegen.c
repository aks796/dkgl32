// Copyright 2026 aks796
// SPDX-License-Identifier: GPL-3.0-or-later
/* dkgl_framegen.c -- frame generation in eglSwapBuffers (libdkgl_lsfg.a)
 *
 * dkgl_framegen_install puts a present hook into dkgl (dkgl.h, DkglPresentHook);
 * eglSwapBuffers calls it once a frame's work is submitted. While frame
 * generation is active it copies the finished back buffer into lsfg's next
 * source image (a blit when lsfg works smaller than the window), lets lsfg
 * (dk_lsfg.h) make the frames in between on its own queue, then presents
 * those and the real frame, in that order:
 *
 *   - The first generated frame goes into the slot the app drew in; every
 *     later frame into a slot acquired here, one at a time (each acquire waits
 *     for the compositor to free an image: that is the pacing). The real frame
 *     comes back from lsfg's source image (or a held full-size copy when lsfg
 *     is smaller), so this works with 2 swapchain images as with 3: never more
 *     than one image is held, and every other one is queued or on screen.
 *   - Each of those presents uses the app's swap interval divided by the
 *     multiplier (at least 1): an app at interval 2 (30 fps) and 2x shows
 *     60 frames a second and keeps its 30.
 *
 * When to generate comes from the app's presents against the system tick
 * (19.2 MHz) over ~1 s windows, as Spectra's gate does against emulated
 * vblanks: the largest multiplier with fps x multiplier under 60 x 1.1 (x 1.2
 * for the one in use). Presenting the generated frames holds a fast app to
 * 60 / multiplier, so a window at that limit cannot show how fast the app
 * could go: then the time it spent blocked in swapchain acquires is left out
 * of the estimate, and if that says it would run faster, real frames only are
 * tried for a window (again after 16, 32 .. 128 s when it was not faster).
 *
 * lsfg is opened on a thread of its own: the first time the shaders are
 * prepared from Lossless.dll (minutes), which starts at the first present
 * after frame generation is turned on, whatever the gate says. A gap of over
 * 250 ms between presents (loading, a pause) starts lsfg over. Any lsfg error
 * closes it (state UNAVAILABLE until the settings change) and the frame is
 * presented as usual.
 */
#include "dkgl.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "config.h"
#include "dk_lsfg.h"
#include "util.h"

#define TICK_HZ 19200000ull /* the system counter (see dkgl.h) */
#define TICKS_MS(ms) ((uint64_t)(ms) * (TICK_HZ / 1000))
#define WINDOW_TICKS TICK_HZ   /* the gate's measuring window */
#define GAP_TICKS TICKS_MS(250) /* longer between presents: lsfg starts over */
#define LOG_TICKS (10 * TICK_HZ)
#define REFRESH_HZ 60.0
#define ENGAGE_MARGIN 1.1    /* Spectra's frame_generation.cpp */
#define DISENGAGE_MARGIN 1.2
#define PROBE_BACKOFF_MIN 16 /* s */
#define PROBE_BACKOFF_MAX 128

enum { CACHE_UNKNOWN, CACHE_PREPARING, CACHE_READY };
enum { JOB_PREPARE = 1, JOB_OPEN };

typedef struct {
  DkglFramegenSettings s; /* string pointers unused: the copies below */
  char dll[DKGL_FRAMEGEN_MAX_DLL_PATHS][256];
  char cache[256];
} FgConfig;

static const DkglPresentHook fg_hook;

static struct {
  /* shared with the port's threads, under lock */
  Mutex lock;
  bool installed;
  FgConfig pending;
  uint32_t pending_gen;
  DkglFramegenStatus status;

  /* eglSwapBuffers' own (under the GL lock) */
  FgConfig cfg;
  uint32_t cfg_gen;
  char dll[256];   /* the Lossless.dll in use, "" = none found */
  char cache[320]; /* the shader cache folder, ends in '/' */
  DkglSurface *surf;
  uint32_t surf_w, surf_h;
  uint32_t fw, fh; /* lsfg's frame size */
  int cache_state;
  DkLsfgOpening *job;
  int job_kind, job_mult;
  uint32_t job_w, job_h;
  bool job_stale;
  uint64_t job_start;
  DkLsfg *lsfg;
  int lsfg_mult;
  bool failed;
  char reason[160];
  /* the real frame while the generated ones are shown, when lsfg is
   * smaller than the window (else lsfg's source image holds it) */
  DkImageLayout hold_layout;
  DkImage hold;
  DkglAlloc hold_mem;
  bool has_hold;
  DkFence ready, done, acquire;
  /* the gate */
  bool classified;
  int mult; /* 0 = real frames only */
  uint64_t win_start, win_blocked;
  uint32_t win_frames, win_shown, win_generated;
  uint64_t last_tick, acq_seen;
  uint64_t probe_until;
  uint32_t probe_backoff;
  int probe_from;
  float app_fps, shown_fps;
  uint64_t generated_total;
  uint64_t log_tick;
  int last_state;
} fg = {.last_state = -1};

/* ------------------------------------------------------------ settings */

void dkgl_framegen_defaults(DkglFramegenSettings *s) {
  memset(s, 0, sizeof(*s));
  s->mode = DKGL_FRAMEGEN_OFF;
  s->max_multiplier = 2;
  s->flow_scale = 0.25f;
  s->performance_mode = 1;
  s->max_height = 0;
}

static void sanitize(FgConfig *c, const DkglFramegenSettings *in) {
  memset(c, 0, sizeof(*c));
  if (in)
    c->s = *in;
  else
    dkgl_framegen_defaults(&c->s);
  DkglFramegenSettings *s = &c->s;
  if (s->mode != DKGL_FRAMEGEN_AUTO && s->mode != DKGL_FRAMEGEN_ON)
    s->mode = DKGL_FRAMEGEN_OFF;
  if (s->max_multiplier < 2)
    s->max_multiplier = 2;
  if (s->max_multiplier > 4)
    s->max_multiplier = 4;
  if (!(s->flow_scale >= 0.25f)) /* NaN too */
    s->flow_scale = 0.25f;
  if (s->flow_scale > 1.0f)
    s->flow_scale = 1.0f;
  s->performance_mode = s->performance_mode != 0;
  if (s->max_height < 0)
    s->max_height = 0;
  if (s->max_height > 0 && s->max_height < 240)
    s->max_height = 240;
  for (int i = 0; i < DKGL_FRAMEGEN_MAX_DLL_PATHS; i++) {
    if (in && in->dll_paths[i] && in->dll_paths[i][0])
      snprintf(c->dll[i], sizeof(c->dll[i]), "%s", in->dll_paths[i]);
    s->dll_paths[i] = NULL;
  }
  if (in && in->cache_dir && in->cache_dir[0])
    snprintf(c->cache, sizeof(c->cache), "%s", in->cache_dir);
  s->cache_dir = NULL;
}

void dkgl_framegen_configure(const DkglFramegenSettings *settings) {
  FgConfig *c = malloc(sizeof(*c)); /* ~1.3 KB: off the caller's stack */
  if (!c)
    return;
  sanitize(c, settings);
  mutexLock(&fg.lock);
  fg.pending = *c;
  fg.pending_gen++;
  mutexUnlock(&fg.lock);
  free(c);
}

void dkgl_framegen_install(const DkglFramegenSettings *settings) {
  dkgl_framegen_configure(settings);
  mutexLock(&fg.lock);
  const bool first = !fg.installed;
  fg.installed = true;
  mutexUnlock(&fg.lock);
  __atomic_store_n(&dkgl_present_hook, &fg_hook, __ATOMIC_RELEASE);
  if (first)
    debugPrintf("dkgl: framegen: installed (lsfg-deko3d)\n");
}

void dkgl_framegen_status(DkglFramegenStatus *status) {
  mutexLock(&fg.lock);
  *status = fg.status;
  mutexUnlock(&fg.lock);
}

const char *dkgl_framegen_state_name(int state) {
  switch (state) {
  case DKGL_FRAMEGEN_STATE_WAITING:
    return "Waiting";
  case DKGL_FRAMEGEN_STATE_BYPASSED:
    return "Bypassed";
  case DKGL_FRAMEGEN_STATE_PREPARING:
    return "Preparing";
  case DKGL_FRAMEGEN_STATE_ACTIVE:
    return "Active";
  case DKGL_FRAMEGEN_STATE_UNAVAILABLE:
    return "Unavailable";
  default:
    return "Off";
  }
}

/* ------------------------------------------------------------ lsfg */

static void lsfg_log(const char *line) { dkgl_log("framegen: %s", line); }

static void set_failed(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_failed(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(fg.reason, sizeof(fg.reason), fmt, ap);
  va_end(ap);
  fg.failed = true;
  debugPrintf("dkgl: framegen: unavailable: %s\n", fg.reason);
}

/* lsfg and the held frame go (nothing on dkgl's queue may still use them) */
static void drop_chain(void) {
  if (fg.lsfg || fg.has_hold)
    dkgl_finish();
  if (fg.lsfg) {
    dklsfg_close(fg.lsfg);
    fg.lsfg = NULL;
    fg.lsfg_mult = 0;
  }
  if (fg.has_hold) {
    dkgl_free_deferred(&fg.hold_mem);
    fg.has_hold = false;
  }
}

/* a running open ends at its next shader; dropped when reaped */
static void cancel_job(void) {
  if (fg.job && !fg.job_stale) {
    dklsfg_open_cancel(fg.job);
    fg.job_stale = true;
  }
}

static void frame_size(void) {
  uint32_t w = fg.surf_w, h = fg.surf_h;
  const uint32_t max_h = (uint32_t)fg.cfg.s.max_height;
  if (max_h && h > max_h) {
    w = (uint32_t)(((uint64_t)w * max_h + h / 2) / h);
    w = (w + 1) & ~1u;
    h = max_h;
  }
  fg.fw = w;
  fg.fh = h;
}

static bool alloc_hold(void) {
  DkImageLayoutMaker maker;
  dkImageLayoutMakerDefaults(&maker, dkg.device);
  maker.flags = DkImageFlags_Usage2DEngine;
  maker.format = DkImageFormat_RGBA8_Unorm;
  maker.dimensions[0] = fg.surf_w;
  maker.dimensions[1] = fg.surf_h;
  dkImageLayoutInitialize(&fg.hold_layout, &maker);
  if (!dkgl_alloc(DKGL_HEAP_IMAGE, (uint32_t)dkImageLayoutGetSize(&fg.hold_layout),
                  dkImageLayoutGetAlignment(&fg.hold_layout), &fg.hold_mem))
    return false;
  dkImageInitialize(&fg.hold, &fg.hold_layout, fg.hold_mem.block, fg.hold_mem.offset);
  fg.has_hold = true;
  return true;
}

static void start_job(int kind, int mult) {
  DkLsfgInfo info;
  memset(&info, 0, sizeof(info));
  info.device = dkg.device;
  info.width = fg.fw;
  info.height = fg.fh;
  info.generated_frames = (uint32_t)(mult > 1 ? mult - 1 : 1);
  info.flow_scale = fg.cfg.s.flow_scale;
  info.performance_mode = fg.cfg.s.performance_mode;
  info.prepare_only = kind == JOB_PREPARE;
  info.dll_path = fg.dll;
  info.shader_cache = fg.cache;
  info.log = lsfg_log;
  fg.job = dklsfg_open_begin(&info);
  if (!fg.job) {
    set_failed("no memory for the thread that opens lsfg");
    return;
  }
  fg.job_kind = kind;
  fg.job_mult = mult;
  fg.job_w = fg.fw;
  fg.job_h = fg.fh;
  fg.job_stale = false;
  fg.job_start = armGetSystemTick();
  if (kind == JOB_PREPARE) {
    fg.cache_state = CACHE_PREPARING;
    debugPrintf("dkgl: framegen: shaders from %s (cache %s)\n", fg.dll[0] ? fg.dll : "the cache only",
                fg.cache);
  } else {
    debugPrintf("dkgl: framegen: opening lsfg %ux%u %dx\n", fg.fw, fg.fh, mult);
  }
}

static void reap(bool wait) {
  if (!fg.job)
    return;
  DkLsfg *out = NULL;
  char error[160] = "";
  const int r = dklsfg_open_end(fg.job, wait ? 1 : 0, &out, error, sizeof(error));
  if (!r)
    return;
  fg.job = NULL;
  const unsigned long long ms =
      (unsigned long long)((armGetSystemTick() - fg.job_start) / TICKS_MS(1));
  const bool open = fg.job_kind == JOB_OPEN;
  if (fg.job_stale || (open && (fg.job_w != fg.fw || fg.job_h != fg.fh))) {
    if (out)
      dklsfg_close(out); /* never used on dkgl's queue */
    if (!open && fg.cache_state == CACHE_PREPARING)
      fg.cache_state = CACHE_UNKNOWN;
    debugPrintf("dkgl: framegen: %s dropped after %llu ms (settings or window changed)\n",
                open ? "open" : "shader preparation", ms);
    return;
  }
  if (r < 0) {
    if (!open)
      fg.cache_state = CACHE_UNKNOWN;
    if (!open && !fg.dll[0])
      set_failed("Lossless.dll not found (%s)", DKGL_FRAMEGEN_SHARED_DLL);
    else
      set_failed("%s", error);
    return;
  }
  if (!open) {
    fg.cache_state = CACHE_READY;
    debugPrintf("dkgl: framegen: shaders ready in %llu ms\n", ms);
    return;
  }
  if ((fg.fw != fg.surf_w || fg.fh != fg.surf_h) && !alloc_hold()) {
    dklsfg_close(out);
    set_failed("no GPU memory for a %ux%u frame", fg.surf_w, fg.surf_h);
    return;
  }
  fg.lsfg = out;
  fg.lsfg_mult = fg.job_mult;
  debugPrintf("dkgl: framegen: lsfg open (%ux%u for a %ux%u window, %dx) in %llu ms\n", fg.fw,
              fg.fh, fg.surf_w, fg.surf_h, fg.lsfg_mult, ms);
}

/* What the gate wants and lsfg does not have yet. */
static void start_jobs(void) {
  if (fg.job || fg.failed)
    return;
  if (fg.cache_state == CACHE_UNKNOWN) {
    /* without the DLL too: shaders already in the cache need none */
    start_job(JOB_PREPARE, 0);
    return;
  }
  if (fg.cache_state != CACHE_READY || !fg.classified || fg.mult < 2)
    return;
  if (fg.lsfg && fg.lsfg_mult == fg.mult)
    return;
  drop_chain(); /* another multiplier */
  start_job(JOB_OPEN, fg.mult);
}

/* ------------------------------------------------------------ settings */

static void resolve_dll(const FgConfig *c, char *out, size_t size) {
  out[0] = '\0';
  /* the port's own places, then the folder every app shares */
  for (int i = 0; i <= DKGL_FRAMEGEN_MAX_DLL_PATHS; i++) {
    const char *path = i < DKGL_FRAMEGEN_MAX_DLL_PATHS ? c->dll[i] : DKGL_FRAMEGEN_SHARED_DLL;
    struct stat st;
    if (path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
      snprintf(out, size, "%s", path);
      return;
    }
  }
}

static void window_restart(uint64_t now) {
  fg.win_start = now;
  fg.win_blocked = 0;
  fg.win_frames = fg.win_shown = fg.win_generated = 0;
  fg.acq_seen = dkg.stat_acquire_ticks;
}

static void gate_forget(uint64_t now) {
  fg.classified = false;
  fg.mult = 0;
  fg.probe_until = 0;
  fg.probe_backoff = 0;
  fg.probe_from = 0;
  fg.app_fps = fg.shown_fps = 0.0f;
  window_restart(now);
}

static void apply_settings(uint64_t now) {
  mutexLock(&fg.lock);
  if (fg.pending_gen == fg.cfg_gen) {
    mutexUnlock(&fg.lock);
    return;
  }
  static FgConfig next; /* GL lock: one caller at a time */
  next = fg.pending;
  fg.cfg_gen = fg.pending_gen;
  mutexUnlock(&fg.lock);
  /* the same settings again: nothing to do, unless that is a retry */
  if (!fg.failed && memcmp(&next, &fg.cfg, sizeof(next)) == 0)
    return;

  const DkglFramegenSettings prev = fg.cfg.s;
  const bool was_off = prev.mode == DKGL_FRAMEGEN_OFF || prev.max_multiplier == 0;
  fg.cfg = next;
  const DkglFramegenSettings *s = &fg.cfg.s;
  char dll[256], cache[320];
  resolve_dll(&fg.cfg, dll, sizeof(dll));
  snprintf(cache, sizeof(cache), "%s", fg.cfg.cache[0] ? fg.cfg.cache : dkgl_path("lsfg_cache"));
  const size_t len = strlen(cache);
  if (len && cache[len - 1] != '/' && len + 1 < sizeof(cache))
    strcat(cache, "/");
  const bool shaders_changed = strcmp(dll, fg.dll) != 0 || strcmp(cache, fg.cache) != 0 ||
                               prev.performance_mode != s->performance_mode;
  const bool chain_changed = shaders_changed || prev.flow_scale != s->flow_scale ||
                             prev.max_height != s->max_height;
  snprintf(fg.dll, sizeof(fg.dll), "%s", dll);
  snprintf(fg.cache, sizeof(fg.cache), "%s", cache);
  fg.failed = false; /* tried again with the new settings */
  fg.reason[0] = '\0';
  static const char *const modes[] = {"off", "auto", "on"};
  debugPrintf("dkgl: framegen: %s, up to %dx, flow %.2f, %s, max height %d, dll %s\n",
              modes[s->mode], s->max_multiplier, (double)s->flow_scale,
              s->performance_mode ? "performance" : "quality", s->max_height,
              fg.dll[0] ? fg.dll : "(none found)");

  if (s->mode == DKGL_FRAMEGEN_OFF) {
    cancel_job();
    drop_chain();
    if (shaders_changed)
      fg.cache_state = CACHE_UNKNOWN;
    gate_forget(now);
    return;
  }
  if (shaders_changed) {
    cancel_job();
    fg.cache_state = CACHE_UNKNOWN;
  }
  if (chain_changed) {
    if (fg.job && fg.job_kind == JOB_OPEN)
      cancel_job();
    drop_chain();
    frame_size();
  }
  if (was_off || prev.mode != s->mode)
    gate_forget(now);
  else if (fg.mult > s->max_multiplier)
    fg.mult = s->max_multiplier;
}

/* ------------------------------------------------------------ the gate */

/* swap interval of each present while generating: the app's spread over
 * the frames shown for one of its own, at least 1 */
static int present_interval(int app_interval, int multiplier) {
  return app_interval >= multiplier ? app_interval / multiplier : 1;
}

/* Spectra's FitMultiplier against 60 Hz */
static int fit(double fps, int ceiling, int current) {
  for (int m = ceiling; m >= 2; m--) {
    const double margin = m == current ? DISENGAGE_MARGIN : ENGAGE_MARGIN;
    if (fps * m < REFRESH_HZ * margin)
      return m;
  }
  return 0;
}

static void gate_window(uint64_t now, int app_interval) {
  const uint64_t ticks = now - fg.win_start;
  const double secs = (double)ticks / (double)TICK_HZ;
  const double rate = fg.win_frames / secs;
  fg.app_fps = (float)rate;
  fg.shown_fps = (float)(fg.win_shown / secs);
  const int cur = fg.classified ? fg.mult : 0;
  double input = rate;
  bool estimated = false;
  /* nearly every frame of the window had its generated frames: presented
   * at the pacing's limit, the app may have been held back by it */
  if (cur >= 2 && fg.win_generated * 10ull >= (uint64_t)fg.win_frames * (cur - 1) * 9) {
    const double pace = REFRESH_HZ / (cur * present_interval(app_interval, cur));
    const double own = app_interval >= 1 ? REFRESH_HZ / app_interval : 1e9;
    if (rate >= 0.95 * pace && own > 1.05 * pace) {
      uint64_t busy = ticks > fg.win_blocked ? ticks - fg.win_blocked : 0;
      if (busy < ticks / 20)
        busy = ticks / 20;
      double est = fg.win_frames / ((double)busy / (double)TICK_HZ);
      if (est > own)
        est = own;
      if (est > input) {
        input = est;
        estimated = true;
      }
    }
  }
  int next = fit(input, fg.cfg.s.max_multiplier, cur);
  if (fg.cfg.s.mode == DKGL_FRAMEGEN_ON && next < 2)
    next = 2;
  if (estimated && next < cur) {
    if (now < fg.probe_until) {
      next = cur; /* tried lately: it was not faster */
    } else {
      fg.probe_from = cur;
      debugPrintf("dkgl: framegen: %.1f fps at %dx, ~%.1f without: trying %dx\n", rate, cur,
                  input, next);
    }
  } else if (fg.probe_from) {
    if (next >= fg.probe_from) {
      fg.probe_backoff = fg.probe_backoff ? fg.probe_backoff * 2 : PROBE_BACKOFF_MIN;
      if (fg.probe_backoff > PROBE_BACKOFF_MAX)
        fg.probe_backoff = PROBE_BACKOFF_MAX;
      fg.probe_until = now + fg.probe_backoff * TICK_HZ;
      debugPrintf("dkgl: framegen: %.1f fps without it: back to %dx (next try in %u s)\n", rate,
                  next, fg.probe_backoff);
    } else {
      fg.probe_backoff = 0;
    }
    fg.probe_from = 0;
  }
  fg.mult = next;
  fg.classified = true;
}

/* ------------------------------------------------------------ present */

static int acquire_slot(DkglSurface *surf) {
  int slot = 0;
  const uint64_t t0 = armGetSystemTick();
  dkSwapchainAcquireImage(surf->swapchain, &slot, &fg.acquire);
  const uint64_t dt = armGetSystemTick() - t0;
  dkg.stat_acquire_ticks += dt;
  fg.win_blocked += dt;
  /* recorded into the queue now: dkgl's next list comes after it */
  dkQueueWaitFence(dkg.queue, &fg.acquire);
  return slot;
}

/* true: the frame and its generated ones are presented; *generated = how
 * many. false: dkgl presents `slot` as usual (its contents untouched). */
static bool present_generated(DkglSurface *surf, int slot, int *generated) {
  const bool scaled = fg.has_hold;
  const DkImageRect window_rect = {0, 0, 0, fg.surf_w, fg.surf_h, 1};
  const DkImageRect frame_rect = {0, 0, 0, fg.fw, fg.fh, 1};
  const DkImage *source = dklsfg_source_image(fg.lsfg, dklsfg_next_source(fg.lsfg));
  DkImageView back, src, dst;
  dkImageViewDefaults(&back, &surf->images[slot]);
  dkImageViewDefaults(&src, source);

  /* the finished frame into lsfg's next source image */
  dkgl_rt_barrier();
  dkgl_before_copy();
  DkCmdBuf cmd = dkgl_cmd();
  if (scaled) {
    dkImageViewDefaults(&dst, &fg.hold);
    dkCmdBufCopyImage(cmd, &back, &window_rect, &dst, &window_rect, 0);
    dkCmdBufBlitImage(cmd, &back, &window_rect, &src, &frame_rect, DkBlitFlag_FilterLinear, 0);
  } else {
    dkCmdBufCopyImage(cmd, &back, &window_rect, &src, &window_rect, 0);
  }
  dkgl_flush();
  dkQueueSignalFence(dkg.queue, &fg.ready, true);
  dkQueueFlush(dkg.queue); /* lsfg may wait for it on the CPU (warm-up) */

  char error[160] = "";
  const int n = dklsfg_generate(fg.lsfg, &fg.ready, &fg.done, error, sizeof(error));
  if (n < 0) {
    set_failed("lsfg: %s", error);
    drop_chain();
    return false;
  }
  if (n == 0) /* warming up, or lsfg's last frame still on the GPU */
    return false;
  dkQueueWaitFence(dkg.queue, &fg.done);

  const int app_interval = surf->swap_interval;
  const int interval = present_interval(app_interval, n + 1);
  if (interval != app_interval)
    dkSwapchainSetSwapInterval(surf->swapchain, (uint32_t)interval);
  int target = slot;
  for (int i = 0; i <= n; i++) {
    const bool gen = i < n;
    if (i > 0)
      target = acquire_slot(surf);
    dkImageViewDefaults(&src, gen ? dklsfg_generated_image(fg.lsfg, (uint32_t)i)
                                  : scaled ? &fg.hold : source);
    dkImageViewDefaults(&dst, &surf->images[target]);
    dkgl_before_copy();
    cmd = dkgl_cmd();
    if (gen && scaled)
      dkCmdBufBlitImage(cmd, &src, &frame_rect, &dst, &window_rect, DkBlitFlag_FilterLinear, 0);
    else
      dkCmdBufCopyImage(cmd, &src, &window_rect, &dst, &window_rect, 0);
    dkCmdBufBarrier(cmd, DkBarrier_Full, 0); /* written before the present's fence */
    dkgl_flush();
    dkQueuePresentImage(dkg.queue, surf->swapchain, target);
  }
  if (interval != app_interval)
    dkSwapchainSetSwapInterval(surf->swapchain, (uint32_t)app_interval);
  *generated = n;
  return true;
}

static int current_state(void) {
  if (fg.cfg.s.mode == DKGL_FRAMEGEN_OFF)
    return DKGL_FRAMEGEN_STATE_OFF;
  if (fg.failed)
    return DKGL_FRAMEGEN_STATE_UNAVAILABLE;
  if (fg.job)
    return DKGL_FRAMEGEN_STATE_PREPARING;
  if (!fg.classified)
    return DKGL_FRAMEGEN_STATE_WAITING;
  if (fg.mult < 2)
    return DKGL_FRAMEGEN_STATE_BYPASSED;
  if (fg.lsfg && fg.lsfg_mult == fg.mult)
    return DKGL_FRAMEGEN_STATE_ACTIVE;
  return DKGL_FRAMEGEN_STATE_PREPARING;
}

static void publish(uint64_t now) {
  DkglFramegenStatus st;
  memset(&st, 0, sizeof(st));
  st.state = current_state();
  st.multiplier = st.state == DKGL_FRAMEGEN_STATE_ACTIVE ? fg.mult : 0;
  st.app_fps = fg.app_fps;
  st.shown_fps = fg.shown_fps;
  st.generated_shown = fg.generated_total;
  st.shaders_prepared = fg.job ? dklsfg_open_progress(fg.job) : 0;
  if (st.state == DKGL_FRAMEGEN_STATE_UNAVAILABLE)
    snprintf(st.reason, sizeof(st.reason), "%s", fg.reason);
  mutexLock(&fg.lock);
  fg.status = st;
  mutexUnlock(&fg.lock);

  if (st.state != fg.last_state) {
    fg.last_state = st.state;
    if (st.state == DKGL_FRAMEGEN_STATE_ACTIVE)
      debugPrintf("dkgl: framegen: Active %dx (app %.1f fps)\n", fg.mult, (double)fg.app_fps);
    else if (st.state == DKGL_FRAMEGEN_STATE_BYPASSED)
      debugPrintf("dkgl: framegen: Bypassed (app %.1f fps)\n", (double)fg.app_fps);
    else if (st.state != DKGL_FRAMEGEN_STATE_UNAVAILABLE) /* set_failed said why */
      debugPrintf("dkgl: framegen: %s\n", dkgl_framegen_state_name(st.state));
    fg.log_tick = now;
  }
  if (st.state == DKGL_FRAMEGEN_STATE_ACTIVE && now - fg.log_tick >= LOG_TICKS) {
    DkLsfgStats stats;
    dklsfg_take_stats(fg.lsfg, &stats);
    debugPrintf("dkgl: framegen: %dx, app %.1f fps, shown %.1f, lsfg %.2f ms a frame on the GPU, "
                "%u skipped\n",
                fg.mult, (double)fg.app_fps, (double)fg.shown_fps,
                stats.gpu_frames ? (double)stats.gpu_us / stats.gpu_frames / 1000.0 : 0.0,
                stats.skipped);
    fg.log_tick = now;
  }
}

static bool fg_present(DkglSurface *surf, int slot) {
  const uint64_t now = armGetSystemTick();
  apply_settings(now);
  if (fg.cfg.s.mode == DKGL_FRAMEGEN_OFF) {
    reap(false); /* a cancelled open finishing */
    if (fg.last_state != DKGL_FRAMEGEN_STATE_OFF)
      publish(now);
    return false;
  }
  if (surf != fg.surf || surf->width != fg.surf_w || surf->height != fg.surf_h) {
    if (fg.job && fg.job_kind == JOB_OPEN)
      cancel_job();
    drop_chain();
    fg.surf = surf;
    fg.surf_w = surf->width;
    fg.surf_h = surf->height;
    frame_size();
    if (fg.failed && fg.cache_state == CACHE_READY)
      fg.failed = false; /* a chain that did not fit the old window */
    gate_forget(now);
  }
  /* CPU time blocked in swapchain acquires since the last present */
  const uint64_t acq = dkg.stat_acquire_ticks;
  fg.win_blocked += acq >= fg.acq_seen ? acq - fg.acq_seen : acq;
  if (fg.last_tick && now - fg.last_tick > GAP_TICKS) {
    if (fg.lsfg)
      dklsfg_reset(fg.lsfg);
    window_restart(now);
  }
  fg.last_tick = now;
  reap(false);
  if (fg.win_frames && now - fg.win_start >= WINDOW_TICKS) {
    gate_window(now, surf->swap_interval);
    window_restart(now);
  }
  start_jobs();

  int generated = 0;
  bool presented = false;
  if (!fg.failed && fg.classified && fg.mult >= 2 && fg.lsfg && fg.lsfg_mult == fg.mult)
    presented = present_generated(surf, slot, &generated);
  else if (fg.lsfg)
    dklsfg_reset(fg.lsfg); /* what it saw last is stale when it runs again */
  fg.win_frames++;
  fg.win_shown += 1u + (uint32_t)generated;
  fg.win_generated += (uint32_t)generated;
  fg.generated_total += (uint64_t)generated;
  fg.acq_seen = dkg.stat_acquire_ticks; /* this present's own acquires are counted */
  publish(now);
  return presented;
}

static void fg_surface_destroyed(DkglSurface *surf) {
  if (surf != fg.surf)
    return;
  if (fg.job && fg.job_kind == JOB_OPEN)
    cancel_job();
  drop_chain();
  fg.surf = NULL;
  fg.surf_w = fg.surf_h = 0;
  gate_forget(armGetSystemTick());
}

static const DkglPresentHook fg_hook = {fg_present, fg_surface_destroyed};
