#!/bin/sh
# build.sh -- build dkgl32 (libdkgl.a, libdeko3d.a, libuamcore.a, libdkgl_lsfg.a) in the AArch32
# toolchain container (vita2hos's image) and install them with their headers into prefix/:
#   prefix/lib/libdkgl.a libdeko3d.a libdeko3dd.a libuamcore.a libdkgl_lsfg.a
#   prefix/include/deko3d.h deko3d.hpp uam_bridge.h dkgl_config.h EGL/ GLES2/ GLES3/ KHR/
# A port links -ldkgl -luamcore -ldeko3d -lstdc++ (android32: PORT_GL=dkgl); with frame generation
# (dkgl_framegen_*, GPL-3.0-or-later: lsfg/README.dkgl32.txt) -ldkgl_lsfg first.
#
#   ./build.sh          configure (first time) and build
#   ./build.sh clean    remove build32/ and prefix/
#
# libnx32 (github.com/aks796/libnx32) is mounted over the image's, as the ports' builds do: from
# ../libnx32/prefix, or DCR_LIBNX32. MIT (dkgl), zlib (deko3d, uam), MIT (Mesa parts of uam).
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
IMAGE="${DCR_TOOLCHAIN_IMAGE:-ghcr.io/vita2hos/devcontainer/vita2hos:latest}"
LIBNX32="$(cd "${DCR_LIBNX32:-$HERE/../libnx32/prefix}" && pwd)"
JOBS="${JOBS:-8}"
NXD=/opt/devkitpro/libnx32

if [ "${1:-}" = clean ]; then
  rm -rf "$HERE/build32" "$HERE/prefix"
  exit 0
fi

cmd='set -e
[ -f /work/build32/build.ninja ] || cmake -S /work -B /work/build32 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/work/cmake/arm32-softfp.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build /work/build32 -j'"$JOBS"'
P=/work/prefix
mkdir -p $P/lib $P/include
cp /work/build32/libdkgl.a /work/build32/deko3d/libdeko3d.a /work/build32/deko3d/libdeko3dd.a \
   /work/build32/uam/libuamcore.a $P/lib/
if [ -f /work/build32/libdkgl_lsfg.a ]; then cp /work/build32/libdkgl_lsfg.a $P/lib/; fi
cp /work/deko3d/include/deko3d.h /work/deko3d/include/deko3d.hpp /work/uam/bridge/uam_bridge.h \
   /work/dkgl/src/dkgl_config.h $P/include/
cp -R /work/include/EGL /work/include/GLES2 /work/include/GLES3 /work/include/KHR $P/include/
ls -la $P/lib'

exec docker run --rm --platform linux/amd64 -v "$HERE:/work" -w /work \
  -v "$LIBNX32/include/switch:$NXD/include/switch:ro" \
  -v "$LIBNX32/include/switch.h:$NXD/include/switch.h:ro" \
  -v "$LIBNX32/lib/libnx.a:$NXD/lib/libnx.a:ro" \
  -v "$LIBNX32/lib/libnxd.a:$NXD/lib/libnxd.a:ro" \
  "$IMAGE" bash -lc "$cmd"
