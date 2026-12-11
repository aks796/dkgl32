lsfg-deko3d in Spectra
======================

Source: https://github.com/NaGaa95/Cemu-nx, third_party/lsfg-deko3d, commit
2979481dfd2e1933e453af8a6e8e6f1476538530 (pushed 2026-11-24).
Author: PalindromicBreadLoaf (palindromicbreadloaf@tuta.com). License: GPL-3.0-or-later (per file).
Cemu-nx's deko3d glue (src/Cafe/HW/Latte/Renderer/Deko3D/DKFrameGenerator.cpp and
DKFrameGenerationShaders.cpp, GPL-2.0-or-later, PalindromicBreadLoaf / Dolphin Emulator Project) is
the model for Spectra's src/video_core/renderer_deko3d/dk_lsfg_native.cpp.

The library's files are unchanged. Spectra adds CMakeLists.txt (Cemu-nx's is CMakeLists.cemu-nx.txt)
and shim/UamBridge.h. It reads the shaders from the user's own Lossless.dll (Lossless Scaling, bought
on Steam); no part of Lossless Scaling is included.
