/* dkgl_config.h -- what a port sets and provides
 *
 * Settings: plain globals, set them before the engine creates its EGL
 * context (they are read when the context, window surface or first
 * glGetString happens).
 *
 * Hooks: dkgl_port.c has working defaults for all of them (a log file and
 * shader cache in a folder on the SD card); edit it to fit your port.
 */
#ifndef DKGL_CONFIG_H
#define DKGL_CONFIG_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- settings ---------------------------------------------------------- */

/* GLES minor version reported by glGetString(GL_VERSION) and
 * GL_MINOR_VERSION: 0 = "OpenGL ES 3.0" (default; what Unity 2019-2022's
 * GLES3 renderer is happiest with), 2 = "OpenGL ES 3.2" (Unreal Engine 4
 * needs it). Shaders compile as ES 3.20 inside dkgl either way. */
extern int dkgl_es_minor;

/* Draw the window as an sRGB target (writes encoded, blending in linear).
 * Turn on for a Unity project in Linear colour space (without it the picture
 * comes out dark and oversaturated); leave off for gamma-space games, which
 * would come out washed out with it on. An engine that asks for
 * EGL_GL_COLORSPACE_SRGB_KHR at eglCreateWindowSurface turns it on itself. */
extern bool dkgl_window_srgb;

/* Swapchain images: 3 (default) keeps the GPU busy in a heavy game; 2 saves
 * one frame of input latency when the GPU needs only a few ms per frame. */
extern int dkgl_swap_images;

/* Frame statistics in release builds: every this many frames a "dkgl
 * frame=" line (fps, GPU time per frame avg/max, acquire wait, draws,
 * uploads). 0 = off; debug builds always print them every 120 frames. */
extern int dkgl_frame_stats;

/* Window size used when the NWindow has none yet (1280x720 default). */
extern int dkgl_window_width;
extern int dkgl_window_height;

/* dkgl32: called first thing on dkgl's shader compile thread (a pthread:
 * libnx makes it at priority 59 on whatever core its creator was on), so the
 * port can give it a priority and cores that keep it running while the
 * engine's own threads and its render thread are busy -- a link waits for
 * it. NULL: left as made. */
extern void (*dkgl_worker_start_hook)(void);

/* --- hooks (dkgl_port.c) ----------------------------------------------- */

/* Folder for dkgl.log, the shader cache (dkgl.pack) and the debug trigger
 * files (README.md). Default "sdmc:/switch/dkgl". Created if missing. */
void dkgl_set_dir(const char *dir);

/* Send dkgl's log lines to your own log instead of <dir>/dkgl.log. line has
 * no trailing newline. flush may be NULL. */
void dkgl_set_log(void (*line)(const char *line), void (*flush)(void));

/* Entry point table, for a port that loads an engine library and resolves
 * its GL/EGL imports itself: the dkgl function for a gl or egl name, else
 * what dkgl_missing_proc returns (NULL by default). eglGetProcAddress
 * answers from the same table. */
void *dkgl_get_proc(const char *name);

/* --- frame generation (optional) ----------------------------------------
 *
 * Lossless Scaling's frame generation (lsfg-deko3d, GPL-3.0-or-later) in
 * eglSwapBuffers: frames made between the app's own, shown before each real
 * one, paced by vsync. Everything below lives in libdkgl_lsfg.a; a port that
 * calls none of it links as before. With it:
 *   -ldkgl_lsfg -ldkgl -luamcore -ldeko3d -lstdc++
 * (a program linking libdkgl_lsfg.a is GPL-3.0-or-later as a whole).
 *
 * The shaders come from the user's own Lossless.dll (Lossless Scaling, on
 * Steam): never ship it. The first time (per DLL and shader set) they are
 * converted and compiled on the console, which takes minutes; presentation
 * goes on meanwhile (state PREPARING) and they are cached for the next run.
 *
 * Call dkgl_framegen_install once, early (before the first eglSwapBuffers is
 * fine; any thread), then dkgl_framegen_configure whenever the settings
 * change (any thread; applied at the next eglSwapBuffers). */

#define DKGL_FRAMEGEN_OFF 0  /* never (default) */
#define DKGL_FRAMEGEN_AUTO 1 /* when the app's frame rate x the multiplier fits
                                60 Hz: 2x from ~33 fps down, 3x from ~22, 4x
                                from ~16.5; real frames only above that */
#define DKGL_FRAMEGEN_ON 2   /* always, with the largest multiplier that fits
                                (at least 2x: a faster app is held to 60 / 2) */

/* Where players put Lossless.dll once for every app that uses it. Always
 * looked in, after the port's own dll_paths. */
#define DKGL_FRAMEGEN_SHARED_DLL "sdmc:/config/lsfg/Lossless.dll"
#define DKGL_FRAMEGEN_MAX_DLL_PATHS 4

typedef struct DkglFramegenSettings {
  int mode;           /* DKGL_FRAMEGEN_OFF / _AUTO / _ON */
  int max_multiplier; /* 2..4: shown frames per real frame at most (2) */
  float flow_scale;   /* 0.25..1.0: optical flow resolution (0.25); raised
                         by itself where a small frame needs it */
  int performance_mode; /* 1: lsfg's lighter shader set (1) */
  int max_height;     /* 0: lsfg works on the window's own size (0); else at
                         most this many lines: frames scaled down into it and
                         the generated ones scaled back up (720 for a 1080p
                         window: under half the pixels to work on) */
  /* other places to look for Lossless.dll before DKGL_FRAMEGEN_SHARED_DLL:
   * the first that exists is used, NULL entries are skipped (a new port
   * needs none). The strings are copied. */
  const char *dll_paths[DKGL_FRAMEGEN_MAX_DLL_PATHS];
  /* writable folder for the prepared shaders (copied); NULL: "lsfg_cache"
   * in dkgl's folder (dkgl_set_dir) */
  const char *cache_dir;
} DkglFramegenSettings;

/* The defaults above (mode OFF, Lossless.dll in the shared folder). */
void dkgl_framegen_defaults(DkglFramegenSettings *settings);
/* Puts frame generation into eglSwapBuffers (until then, and while the mode
 * is OFF, eglSwapBuffers presents as it does without libdkgl_lsfg.a).
 * Applies `settings` (NULL: the defaults). Safe to call again. */
void dkgl_framegen_install(const DkglFramegenSettings *settings);
/* New settings, applied at the next eglSwapBuffers. */
void dkgl_framegen_configure(const DkglFramegenSettings *settings);

/* For an on-screen overlay */
#define DKGL_FRAMEGEN_STATE_OFF 0         /* mode OFF (or not installed) */
#define DKGL_FRAMEGEN_STATE_WAITING 1     /* measuring the app's frame rate */
#define DKGL_FRAMEGEN_STATE_BYPASSED 2    /* AUTO: the app is too fast for it */
#define DKGL_FRAMEGEN_STATE_PREPARING 3   /* shaders compiling (the first time:
                                             minutes) or lsfg opening */
#define DKGL_FRAMEGEN_STATE_ACTIVE 4      /* generating */
#define DKGL_FRAMEGEN_STATE_UNAVAILABLE 5 /* see reason; tried again when the
                                             settings change */

typedef struct DkglFramegenStatus {
  int state;            /* DKGL_FRAMEGEN_STATE_* */
  int multiplier;       /* frames shown per real frame while ACTIVE, else 0 */
  float app_fps;        /* real frames the app presented per second (last
                           ~1 s window; 0 before the first) */
  float shown_fps;      /* frames presented per second, generated included */
  unsigned long long generated_shown; /* generated frames presented in all */
  unsigned shaders_prepared; /* PREPARING: shaders compiled so far */
  char reason[160];     /* UNAVAILABLE: why; else empty */
} DkglFramegenStatus;

void dkgl_framegen_status(DkglFramegenStatus *status);
/* "Off", "Waiting", "Bypassed", "Preparing", "Active", "Unavailable" */
const char *dkgl_framegen_state_name(int state);

#ifdef __cplusplus
}
#endif

#endif
