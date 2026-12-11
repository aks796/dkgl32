# dkgl32: dkgl (OpenGL ES 3.x + EGL 1.4 on deko3d) for 32-bit (AArch32) Switch programs, with the
# two libraries it stands on built the same way:
#   libdeko3d.a   deko3d 0.5.0 + dkgl's patches (deko3d/PATCHES.md), from source: the vita2hos
#                 image's prebuilt libdeko3d.a does not match its own deko3d.h (Dekopon-32 found
#                 DkImageLayoutMaker read 4 bytes off)
#   libuamcore.a  uam 5a5afc2 (GLSL -> DKSH on the console) + dkgl's four patches + its C bridge
#   libdkgl.a     dkgl's src/ (the merged standalone package of 2026-11-09)
#   libdkgl_lsfg.a  optional frame generation (lsfg/, GPL-3.0-or-later), at the end of this file
# Built by ./build.sh in the toolchain container with cmake/arm32-softfp.cmake.
cmake_minimum_required(VERSION 3.16)
project(dkgl32 C CXX)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(UAM_PYTHON ${Python3_EXECUTABLE})
set(UAM_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/uam/src CACHE PATH "" FORCE)

add_subdirectory(deko3d)
# Ryubing's AArch32 JIT lacks VFPv3's fixed-point VCVT that GCC writes for deko3d's float -> fixed
# conversions (sampler LOD...): VFPv2 there, as Dekopon-32 builds it. Same calling convention.
target_compile_options(deko3d PRIVATE -mfpu=vfpv2)
target_compile_options(deko3dd PRIVATE -mfpu=vfpv2)
add_subdirectory(uam)

file(GLOB DKGL_SOURCES CONFIGURE_DEPENDS dkgl/src/*.c)
add_library(dkgl STATIC ${DKGL_SOURCES})
# dkgl's deko3d.h (with dkCmdBufDecompressImage) before libnx32's own copy
target_include_directories(dkgl BEFORE PRIVATE deko3d/include)
target_include_directories(dkgl PRIVATE dkgl/src uam/bridge include)
set_target_properties(dkgl PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_compile_options(dkgl PRIVATE -O2 -g -Wall -Wno-unused-parameter -Wno-unused-function
                                    -Werror=implicit-function-declaration -Werror=int-conversion
                                    -Werror=incompatible-pointer-types)

# libdkgl_lsfg.a: optional frame generation for dkgl (dkgl_config.h, dkgl_framegen_*), a separate
# archive so ports without it link nothing of it. GPL-3.0-or-later (lsfg/README.dkgl32.txt):
#   lsfg-deko3d   PalindromicBreadLoaf's Lossless Scaling passes on deko3d (as Spectra has it)
#   SPIRV-Cross   Khronos (Apache-2.0), d8e3e2b, the copy Spectra builds 32-bit
#   dk_lsfg.cpp   Spectra's glue; dkgl_framegen.c: the present hook, gate and API
# All with this toolchain's flags (-fno-short-enums: deko3d's structs as libdkgl.a lays them out).
# Link: -ldkgl_lsfg -ldkgl -luamcore -ldeko3d -lstdc++
option(DKGL32_LSFG "build libdkgl_lsfg.a (frame generation)" ON)
if(DKGL32_LSFG)
  set(_lsfg ${CMAKE_CURRENT_SOURCE_DIR}/lsfg)
  add_library(dkgl_lsfg_spirv_cross OBJECT
    ${_lsfg}/spirv_cross/spirv_cross.cpp
    ${_lsfg}/spirv_cross/spirv_parser.cpp
    ${_lsfg}/spirv_cross/spirv_cross_parsed_ir.cpp
    ${_lsfg}/spirv_cross/spirv_cfg.cpp
    ${_lsfg}/spirv_cross/spirv_glsl.cpp)
  target_include_directories(dkgl_lsfg_spirv_cross PRIVATE ${_lsfg}/spirv_cross/spirv_cross)
  set_target_properties(dkgl_lsfg_spirv_cross PROPERTIES CXX_STANDARD 17 CXX_EXTENSIONS OFF)
  target_compile_options(dkgl_lsfg_spirv_cross PRIVATE -O2 -w -fexceptions)

  # The shader cache is keyed by these: another SPIRV-Cross or uam prepares the shaders again.
  set(LSFG_SPIRV_CROSS_COMMIT "d8e3e2b")
  set(LSFG_UAM_COMMIT "5a5afc2+dkgl32")
  configure_file(${_lsfg}/lsfg-deko3d/version.hpp.in
                 ${CMAKE_CURRENT_BINARY_DIR}/lsfg-include/lsfg/common/version.hpp @ONLY)
  add_library(dkgl_lsfg_core OBJECT
    ${_lsfg}/lsfg-deko3d/src/binding.cpp
    ${_lsfg}/lsfg-deko3d/src/cache_format.cpp
    ${_lsfg}/lsfg-deko3d/src/cache_load.cpp
    ${_lsfg}/lsfg-deko3d/src/cache_store.cpp
    ${_lsfg}/lsfg-deko3d/src/compile_uam.cpp
    ${_lsfg}/lsfg-deko3d/src/dksh.cpp
    ${_lsfg}/lsfg-deko3d/src/error.cpp
    ${_lsfg}/lsfg-deko3d/src/image_graph.cpp
    ${_lsfg}/lsfg-deko3d/src/layout.cpp
    ${_lsfg}/lsfg-deko3d/src/pe_resources.cpp
    ${_lsfg}/lsfg-deko3d/src/prepare.cpp
    ${_lsfg}/lsfg-deko3d/src/schedule.cpp
    ${_lsfg}/lsfg-deko3d/src/sha256.cpp
    ${_lsfg}/lsfg-deko3d/src/shader_set.cpp
    ${_lsfg}/lsfg-deko3d/src/spirv_module.cpp
    ${_lsfg}/lsfg-deko3d/src/translate.cpp
    ${_lsfg}/dk_lsfg.cpp)
  # dkgl's deko3d.h (the one libdeko3d.a is built from) before libnx32's own copy
  target_include_directories(dkgl_lsfg_core BEFORE PRIVATE deko3d/include)
  target_include_directories(dkgl_lsfg_core PRIVATE
    ${_lsfg}/lsfg-deko3d/include ${CMAKE_CURRENT_BINARY_DIR}/lsfg-include
    ${_lsfg}/lsfg-deko3d/shim uam/bridge ${_lsfg}/spirv_cross/spirv_cross)
  set_target_properties(dkgl_lsfg_core PROPERTIES CXX_STANDARD 20 CXX_EXTENSIONS OFF)
  # Exceptions: SPIRV-Cross throws on what it cannot translate (translate.cpp catches it), and a
  # cancelled open leaves prepare::run by throwing from its progress callback.
  target_compile_options(dkgl_lsfg_core PRIVATE -O2 -fexceptions -Wno-unused-parameter)

  add_library(dkgl_lsfg_hook OBJECT ${_lsfg}/dkgl_framegen.c)
  target_include_directories(dkgl_lsfg_hook BEFORE PRIVATE deko3d/include)
  target_include_directories(dkgl_lsfg_hook PRIVATE dkgl/src uam/bridge include ${_lsfg})
  set_target_properties(dkgl_lsfg_hook PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
  target_compile_options(dkgl_lsfg_hook PRIVATE -O2 -g -Wall -Wno-unused-parameter
                                                -Werror=implicit-function-declaration
                                                -Werror=int-conversion
                                                -Werror=incompatible-pointer-types)

  add_library(dkgl_lsfg STATIC $<TARGET_OBJECTS:dkgl_lsfg_spirv_cross>
                               $<TARGET_OBJECTS:dkgl_lsfg_core> $<TARGET_OBJECTS:dkgl_lsfg_hook>)
endif()
