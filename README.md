# dkgl32

**OpenGL ES on deko3d for 32-bit (AArch32) Nintendo Switch programs**

> **Experimental.** This is an early version. Only a few games have been tried
> with it, and things may change between versions. Mesa
> ([mesa32](https://github.com/aks796/mesa32)) is still the safe choice.

dkgl is OpenGL ES 3.x and EGL 1.4 written on top of deko3d. It exports the
standard `gl*` and `egl*` functions, so a game that draws through Mesa can draw
through deko3d instead. Shaders are compiled on the console by uam, deko3d's
GLSL compiler.

This is the 32-bit build, for ports made with
[android32](https://github.com/aks796/android32) and
[libnx32](https://github.com/aks796/libnx32). It can be faster than Mesa, but
that depends on the game: try both with yours.

---

## What you get

Static libraries for AArch32 (softfp), with headers:

* `libdkgl.a`: OpenGL ES and EGL
* `libdeko3d.a`, `libdeko3dd.a`: deko3d 0.5.0 with fixes
  ([deko3d/PATCHES.md](deko3d/PATCHES.md)), and its checked build
* `libuamcore.a`: uam, as a library
* `libdkgl_lsfg.a`: frame generation, optional and **GPL** (see below)

---

## Status

* 32-bit: a test build of Asphalt 8: Retry ran on hardware with an earlier
  version. Its public release still uses Mesa.
* 64-bit ports on Unreal Engine 4.27, Godot 4.4 and Unity 2022 run on hardware
  with the same code.
* Frame generation has only been confirmed on hardware in Spectra so far, not
  in a port that uses this library.

Test on hardware. Emulators accept GPU state that the console rejects.

---

## Requirements

* Docker
* The AArch32 toolchain image `ghcr.io/vita2hos/devcontainer/vita2hos`
* [libnx32](https://github.com/aks796/libnx32), built, or its release

Docker is only needed to build it yourself: the prebuilt libraries are in the
[releases](https://github.com/aks796/dkgl32/releases).

---

## Building

With a libnx32 checkout next to this one:

```bash
(cd libnx32 && ./build.sh)
(cd dkgl32 && ./build.sh)
```

To use a libnx32 installed somewhere else, such as the unzipped release:

```bash
DCR_LIBNX32=/path/to/libnx32 ./build.sh
```

The libraries go into `prefix/` (`include/` and `lib/`), and build files into
`build32/`. `./build.sh clean` removes both.

---

## Using it

**In an android32 port** (v2.0.0 or newer): unzip the release into the port's
folder, which gives it a `dkgl32/` folder. If you built it yourself, link
`prefix/` there instead:

```bash
ln -s ../dkgl32/prefix dkgl32
```

Then set the renderer in the port's `Makefile`:

```make
PORT_GL := dkgl
```

**In any other 32-bit program:** put `prefix/include` before libnx32's include
folder (libnx32 has its own `deko3d.h`, and dkgl needs this one), and link
`-ldkgl -luamcore -ldeko3d -lstdc++`. Build with `-fPIE` and the softfp ABI, as
in [cmake/arm32-softfp.cmake](cmake/arm32-softfp.cmake).

A loader for an Android `.so` resolves the library's `gl*` and `egl*` imports
with `dkgl_get_proc(name)`. The window is the `NWindow *` passed to
`eglCreateWindowSurface`; NULL means `nwindowGetDefault()`.

### Settings

Set these before the game creates its context (`dkgl_config.h`):

| Setting | Default | Use |
|---|---|---|
| `dkgl_set_dir(path)` | | Folder for the log, the shader cache and debug files. |
| `dkgl_set_log(line, flush)` | | Send dkgl's log lines to your own log. |
| `dkgl_es_minor` | 0 | The OpenGL ES version reported: 0 = 3.0, 2 = 3.2. Unity 2019-2022 should see 3.0. Unreal Engine 4 needs 2. |
| `dkgl_window_srgb` | false | Draw the window as an sRGB target. Turn it on for a Unity game in Linear colour space if the picture is dark and oversaturated. |
| `dkgl_swap_images` | 3 | 2 saves a frame of input latency when the GPU has time to spare. |
| `dkgl_window_width`, `dkgl_window_height` | 1280x720 | Window size when the NWindow has none yet. |

### Shader cache

Compiled shaders are kept in `<dir>/shadercache/dkgl.pack`. The first run of a
scene can stall while its shaders compile. A `dkgl.pack` from a test run can be
shipped with the port to avoid that.

---

## Frame generation

`libdkgl_lsfg.a` adds Lossless Scaling's frame generation to `eglSwapBuffers`
(`dkgl_framegen_*` in `dkgl_config.h`). Link `-ldkgl_lsfg` first. A port that
does not use it links none of it.

* **The licence is GPL-3.0-or-later.** A port that links it has to be released
  under the GPL, with its source.
* **It needs the player's own `Lossless.dll`**, from Lossless Scaling on Steam,
  in `sdmc:/config/lsfg/`. One copy there works for every app that looks in that
  folder. Never ship that file, or the shaders made from it, with a port.
* The first time, its shaders take a few minutes to prepare on the console.

---

## When something looks wrong

A shader that fails writes `<dir>/dkgl-fail-<hash>.txt`, with the compiler's
log, the rewritten source and the original.

Creating one of these files in the dkgl folder turns on a debug feature:

| File | Effect |
|---|---|
| `dkgl_capture.txt` | Log every draw and keep the shader sources in `dkgl_trace/`. A number N in the file also saves every Nth frame as a `.bmp` (at most 16). |
| `dkgl_capture_now` | The same for the next frame only. Pressing L3+R3 does it too. |
| `dkgl_safe_sched_off` | Turn off conservative scheduling for the shaders listed in `conservative_hashes`. |

If an effect is wrong on the console but right in an emulator, add its shader's
hash (the log shows it) to `conservative_hashes` in `dkgl_shader.c`.

---

## Limits

* No program binaries and no framebuffer fetch.
* A few colour blits and texture formats are missing. Each one is logged when a
  game uses it.
* Transform feedback is emulated and not tested much.

---

## Credits

* **dkgl**: aks796
* **deko3d and uam**: fincs and devkitPro
* **Mesa**: the compiler that uam is built on
* **SwitchWakerHD**: the blend and shader scheduling fixes
* **PalindromicBreadLoaf**: lsfg-deko3d, the frame generation
* **NaGaa95**: Cemu-nx, where lsfg-deko3d comes from
* **xerpi**: vita2hos and its 32-bit toolchain

---

## License

dkgl is [MIT](LICENSE). deko3d, uam, the patches from SwitchWakerHD and the
Khronos headers keep their own licences: see [THIRD_PARTY.md](THIRD_PARTY.md).

Everything in `lsfg/` that is marked so, and `libdkgl_lsfg.a` as a whole, is
[GPL-3.0-or-later](lsfg/LICENSE).
