# Third-party code

## deko3d (`deko3d/`)

deko3d 0.5.0 by fincs, https://github.com/devkitPro/deko3d (tag v0.5.0).
Licence: zlib, `deko3d/LICENSE`. Modified: every change is listed in
`deko3d/PATCHES.md` and marked in the source ("SwitchWakerHD patch N",
"dkgl patch N").

## uam (`uam/src/`)

uam by fincs, https://github.com/devkitPro/uam at `5a5afc2`. Licence: zlib for
uam's own files. The parts imported from Mesa (`mesa-imported/`) are under
Mesa's MIT licence. Both are in `uam/src/LICENSE`. Modified by the patches in
`uam/patches/`, which are already applied here.

## SwitchWakerHD patches (MPL-2.0)

deko3d patch 1 (separate alpha destination blend factor) and uam patch 0003
(GM107 scheduling fixes) come from the SwitchWakerHD port and are under the
Mozilla Public License 2.0 (https://mozilla.org/MPL/2.0/). The files they
touch stay under the MPL-2.0 for those changes: keep the notices and make the
source of those files available with any binary.

## Khronos headers (`include/`)

`EGL/`, `GLES2/`, `GLES3/` and `KHR/` are Khronos's, as devkitPro's portlibs
have them, under the licence stated in each header.

## Frame generation (`lsfg/`, libdkgl_lsfg.a only)

lsfg-deko3d by PalindromicBreadLoaf (GPL-3.0-or-later), SPIRV-Cross by Khronos
(Apache-2.0) and the code that connects them to dkgl (GPL-3.0-or-later), built
into a separate library that a port links only when it uses
`dkgl_framegen_*`. Sources and licences: `lsfg/README.dkgl32.txt`,
`lsfg/LICENSE`. libdkgl.a holds no part of them.
