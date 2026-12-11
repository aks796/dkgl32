// dkgl32: lsfg-deko3d's compile_uam.cpp calls UamCompileGlsl (PalindromicBreadLoaf's uam bridge API,
// as Cemu-nx and Spectra have it). dkgl32's libuamcore has its own C bridge (uam/bridge/uam_bridge.h):
// this maps the one onto the other, inline, so no UamCompileGlsl symbol is exported from
// libdkgl_lsfg.a. Calls are serialised inside uam_bridge_compile2 (dkgl's compile thread shares it).
#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstring>

#include "uam_bridge.h"

// Mirrors uam's pipeline_stage enum.
enum UamStage {
    UamStage_Vertex = 0,
    UamStage_TessControl = 1,
    UamStage_TessEval = 2,
    UamStage_Geometry = 3,
    UamStage_Fragment = 4,
    UamStage_Compute = 5,
};

// Compiles GLSL to a DKSH blob (malloc'd; NULL on failure). *out_log: uam's messages (malloc'd, or
// NULL when there are none).
static inline void* UamCompileGlsl(const char* glsl, int stage, std::size_t* out_size,
                                   char** out_log) {
    constexpr std::size_t kLogSize = 4096;
    *out_size = 0;
    *out_log = nullptr;
    char* log = static_cast<char*>(std::malloc(kLogSize));
    void* dksh = nullptr;
    std::size_t size = 0;
    const int ok = uam_bridge_compile2(stage, glsl, 0, &dksh, &size, log, log ? kLogSize : 0);
    if (log && log[0] != '\0') {
        *out_log = log;
    } else {
        std::free(log);
    }
    if (!ok || !dksh) {
        std::free(dksh);
        return nullptr;
    }
    *out_size = size;
    return dksh;
}
