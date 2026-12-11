Frame generation for dkgl32 (libdkgl_lsfg.a)
=============================================

Optional: Lossless Scaling's frame generation in dkgl's eglSwapBuffers. API in dkgl_config.h
(dkgl_framegen_*); link -ldkgl_lsfg -ldkgl -luamcore -ldeko3d -lstdc++. A port that does not call it
does not link any of it. Built by ../CMakeLists.txt with dkgl32's toolchain flags
(cmake/arm32-softfp.cmake: -fno-short-enums, softfp, -fPIE), so deko3d's structs are laid out as in
libdkgl.a and libdeko3d.a. Never link Spectra's prebuilt archives instead (default short enums).

Licence: GPL-3.0-or-later. A program that links libdkgl_lsfg.a is GPL-3.0-or-later as a whole.
libdkgl.a itself stays MIT: it only has the hook (dkgl.h DkglPresentHook) this archive fills in.

What is here
------------
lsfg-deko3d/   lsfg-deko3d by PalindromicBreadLoaf (palindromicbreadloaf@tuta.com),
               GPL-3.0-or-later (per file). From NaGaa95/Cemu-nx third_party/lsfg-deko3d at
               2979481dfd2e1933e453af8a6e8e6f1476538530, as Spectra (Dekopon-32,
               externals/lsfg-deko3d) has it: src/, include/ and version.hpp.in unchanged;
               README.Spectra.txt is Spectra's provenance note.
  shim/UamBridge.h  dkgl32's: lsfg's UamCompileGlsl onto dkgl32's uam bridge
                    (uam/bridge/uam_bridge.h), inline.
spirv_cross/   SPIRV-Cross (Khronos; Apache-2.0, some files "Apache-2.0 OR MIT"; LICENSE inside),
               d8e3e2b: the copy Spectra builds 32-bit (externals/vkdk/spirv_cross), unchanged.
dk_lsfg.h/.cpp Spectra's src/video_core/renderer_deko3d/dk_lsfg.h + dk_lsfg_native.cpp
               (aks796, GPL-3.0-or-later; modelled on Cemu-nx's DKFrameGenerator.cpp,
               GPL-2.0-or-later, PalindromicBreadLoaf / Dolphin Emulator Project). dkgl32's
               changes are listed at the top of dk_lsfg.cpp.
dkgl_framegen.c  dkgl32's (aks796, GPL-3.0-or-later): the present hook, the frame rate gate
               (Spectra's frame_generation.cpp margins against real time) and the API.

The shader cache is keyed by SPIRV-Cross d8e3e2b and "5a5afc2+dkgl32" (dkgl32's uam with its four
patches): change either and the shaders are prepared again.

Lossless.dll
------------
The shaders are read at run time from the user's own Lossless.dll (Lossless Scaling, bought on
Steam): at the paths the port passes in, then at sdmc:/config/lsfg/Lossless.dll, the folder every app
can share (DKGL_FRAMEGEN_SHARED_DLL). No part of Lossless Scaling is included here, and the DLL
must never be put into this folder, prefix/, a port's package or any repository.
