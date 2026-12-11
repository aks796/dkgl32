# arm32-softfp.cmake -- CMake toolchain for dkgl32's static libraries: devkitARM (vita2hos's image)
# with exactly the android32 runtime's code generation (runtime.mk ARCH), so the libraries link into
# a 32-bit Android-wrapper port:
#   softfp     the ABI, not a preference: armeabi-v7a, libnx32 and newlib pass floats in core registers
#   -mtp=soft  thread pointer through __aeabi_read_tp (libnx32's TLS), local-exec TLS model
#   -fPIE      the port's program is a PIE (crt0_reloc.c applies its relocations)
#   -fno-short-enums  deko3d, uam and dkgl as every hardware-tested deko3d build has them (AArch64,
#              and Dekopon-32's 32-bit one): int-sized enums. uam's Mesa code does not even compile with
#              devkitARM's default short enums (enum tgsi_opcode opcode:10), and deko3d.h's structs
#              carry enum bitfields that deko3d and dkgl must lay out alike. What crosses into the
#              port is int-typed (gl*/egl*, GLenum, the dkgl_* settings); what crosses into libnx32
#              (short enums) is mutexes, ticks, NWindow pointers, PadState (no enum fields) and enum
#              return values -- as Dekopon-32 links its deko3d.
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(DEVKITPRO /opt/devkitpro)
set(NX_ROOT ${DEVKITPRO}/libnx32)
set(CMAKE_C_COMPILER ${DEVKITPRO}/devkitARM/bin/arm-none-eabi-gcc)
set(CMAKE_CXX_COMPILER ${DEVKITPRO}/devkitARM/bin/arm-none-eabi-g++)
set(CMAKE_AR ${DEVKITPRO}/devkitARM/bin/arm-none-eabi-gcc-ar CACHE FILEPATH "")
set(CMAKE_RANLIB ${DEVKITPRO}/devkitARM/bin/arm-none-eabi-gcc-ranlib CACHE FILEPATH "")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(DKGL32_ARCH "-march=armv8-a+crc+crypto -mtune=cortex-a57 -mfloat-abi=softfp -mfpu=neon-fp-armv8 -mtp=soft -fPIE -ftls-model=local-exec -fno-short-enums")
set(CMAKE_C_FLAGS_INIT "${DKGL32_ARCH} -D__SWITCH__ -ffunction-sections -fdata-sections -isystem ${NX_ROOT}/include")
set(CMAKE_CXX_FLAGS_INIT "${DKGL32_ARCH} -D__SWITCH__ -ffunction-sections -fdata-sections -isystem ${NX_ROOT}/include")

set(CMAKE_FIND_ROOT_PATH ${DEVKITPRO}/devkitARM ${NX_ROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
