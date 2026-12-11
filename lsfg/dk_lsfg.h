// Copyright 2026 aks796
// SPDX-License-Identifier: GPL-3.0-or-later
//
// dkgl32 frame generation: Lossless Scaling's passes run by lsfg-deko3d (PalindromicBreadLoaf, from
// NaGaa95/Cemu-nx) on dkgl's deko3d device. The caller copies its frame into lsfg's source image
// and copies the generated images out with plain deko3d commands. Taken from Spectra (Dekopon-32)
// src/video_core/renderer_deko3d/dk_lsfg.h (round as); dkgl32's changes: a prepare-only open (the
// shader cache made before the chain is needed), progress, a 0/1/-1 open result, no vkdk entry
// points. Internal to libdkgl_lsfg.a.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <deko3d.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DkLsfg DkLsfg;

typedef struct DkLsfgInfo {
    DkDevice device;           ///< dkgl's device (lsfg makes its own queue on it)
    uint32_t width, height;    ///< the frames' size (RGBA8)
    uint32_t generated_frames; ///< frames made between two real ones (multiplier - 1), 1..3
    float flow_scale;          ///< 0.25 .. 1.0: the optical flow's resolution
    int performance_mode;      ///< lsfg's lighter shader set
    int prepare_only;          ///< only make sure the shader cache exists (no chain, no GPU memory)
    const char* dll_path;      ///< the user's Lossless.dll
    const char* shader_cache;  ///< folder for the prepared shaders
    void (*log)(const char* line);
} DkLsfgInfo;

typedef struct DkLsfgOpening DkLsfgOpening;

/// Opens lsfg on a thread of its own (4 MiB of stack, 2 MiB if that cannot be had), so presentation
/// goes on while it works: the first open of a Lossless.dll converts and compiles all of lsfg's
/// shaders (minutes on the console; read from the cache in `shader_cache` after that). `info` and its
/// strings are copied. NULL if no thread could be started.
DkLsfgOpening* dklsfg_open_begin(const DkLsfgInfo* info);
/// 0 while the open runs (only when `wait` is 0). Otherwise the job is freed and the result returned:
/// 1 = done (`*out` = the instance, NULL for a prepare-only open), -1 = failed (reason in `error`).
int dklsfg_open_end(DkLsfgOpening* job, int wait, DkLsfg** out, char* error, size_t error_size);
/// Makes a running open fail soon (after the shader compiling now): shaders not yet compiled are
/// skipped (those done stay in the cache). Still end it with dklsfg_open_end.
void dklsfg_open_cancel(DkLsfgOpening* job);
/// Shaders prepared so far by a running open (0 while it reads the cache or the DLL).
uint32_t dklsfg_open_progress(const DkLsfgOpening* job);

/// Nothing may still use its images on another queue.
void dklsfg_close(DkLsfg* lsfg);

/// Which of the two source images the next frame goes into (copied there by the caller before
/// dklsfg_generate), and its deko3d image.
uint32_t dklsfg_next_source(const DkLsfg* lsfg);
const DkImage* dklsfg_source_image(const DkLsfg* lsfg, uint32_t index);
/// Generated frame `index` (0 .. generated_frames - 1), valid once `done` has signalled.
const DkImage* dklsfg_generated_image(const DkLsfg* lsfg, uint32_t index);

/// The frame is in the source image dklsfg_next_source named once `ready` signals (the caller's
/// queue, submitted and flushed). lsfg's queue waits for it, runs the passes and signals `done`.
/// Returns how many generated frames `done` brings (0 for the first frames after opening or a reset:
/// nothing to interpolate from; 0 too, with nothing submitted or advanced, while lsfg's last frame is
/// still on the GPU), -1 on an error (the reason in `error`).
int dklsfg_generate(DkLsfg* lsfg, DkFence* ready, DkFence* done, char* error, size_t error_size);

/// Starts over from the next frame (a scene cut, a pause): nothing is interpolated across it.
void dklsfg_reset(DkLsfg* lsfg);

/// What dklsfg_generate cost since the last call (Spectra round aw). gpu_us: lsfg's lists on the GPU
/// (gpu_frames of them); skipped: frames not generated while lsfg's last one was on the GPU.
typedef struct DkLsfgStats {
    uint64_t slot_wait_us;
    uint64_t record_us;
    uint64_t gpu_us;
    uint64_t submit_us;
    uint64_t warmup_wait_us;
    uint32_t slot_waits;
    uint32_t gpu_frames;
    uint32_t skipped;
} DkLsfgStats;
void dklsfg_take_stats(DkLsfg* lsfg, DkLsfgStats* out);

#ifdef __cplusplus
}
#endif
