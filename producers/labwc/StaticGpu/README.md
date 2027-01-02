# labwc hybrid static/GPU build (`StaticGpu/`)

`StaticGpu/` builds the **hybrid** ARM64 `labwc` for Anland: the compositor and
the whole Wayland/UI stack are linked statically, while the device's graphics
runtime stays dynamic so wlroots can use the same kgsl/Turnip GPU path as the
dynamic Anland `labwc` package.

This complements `Static/` (the tag-era fully static musl + pixman build,
published as `labwc-static`).  The hybrid build is published as
`labwc-static-gpu` and carries its own `wlroots-static-compat.c` (including the
file-backed shm override) and `tests/anland_labwc_smoke.c`.

## Binaries

Two executables are produced from the same static dependency stack:

* **`labwc`** (default) — wlroots built with the `gles2` renderer and the GBM
  allocator.  Its dynamic dependencies are exactly the same GPU closure as the
  dynamic labwc package: `libEGL.so.1`, `libGLESv2.so.2`, `libgbm.so.1` (plus
  glibc).  It starts even when no Vulkan loader is installed.
* **`labwc-vulkan`** — wlroots built with `gles2` + `vulkan` renderers and the
  GBM allocator.  It additionally requires `libvulkan.so.1` at startup and can
  use the target's `libvulkan_freedreno.so` ICD for `WLR_RENDERER=vulkan`.
  Vulkan clients work with either binary when the system provides the Vulkan
  loader and ICD.

Static (linked into both ELFs):

* labwc 0.8.3, patched wlroots 0.18.2, Anland backend, `libdisplay_producer`
* wayland 1.24.0 (server/client/egl/cursor), libxkbcommon 1.8.1, pixman 0.46.4
* glib 2.80.5, libxml2 2.13.8, harfbuzz 10.4.0, cairo 1.18.4, pango 1.56.1
* system static archives: fontconfig, freetype, fribidi, libpng, zlib, expat,
  pcre2, libffi, brotli, bz2, lzma, zstd
* wlroots has no DRM/libinput/session backends (the Anland backend replaces
  them); the pixman renderer is always compiled in for CPU fallback
* Xwayland, physical libinput devices and PipeWire audio/camera are not part
  of this build (same as the pure static build)

Dynamic (must match the target's GPU/Mesa stack):

* glibc / `ld-linux-aarch64.so.1` (required by glibc-built EGL/GLES/Vulkan)
* `labwc`: `libEGL.so.1`, `libGLESv2.so.2`, `libgbm.so.1`
* `labwc-vulkan`: the above plus `libvulkan.so.1`; the actual Vulkan driver is
  the target's `libvulkan_freedreno.so` ICD loaded by the loader

The Anland backend opens `/dev/dri/renderD128` (or `ANLAND_DRM_DEVICE` /
`WLR_RENDER_DRM_DEVICE`) and returns it to wlroots, so
`wlr_renderer_autocreate()` selects the GLES2 renderer.  With
`WLR_RENDERER=vulkan` (and `labwc-vulkan`) wlroots uses the Vulkan renderer.
In the default `auto` mode, if the GPU renderer cannot be created (for example
the EGL/Vulkan stack is not available), wlroots falls back to pixman even when
a DRM render node is present (`wlroots-hybrid.patch`); explicit
`WLR_RENDERER=gles2`/`vulkan` never falls back, and `WLR_RENDERER=pixman`
forces CPU composition.  The Anland backend exposes DMABUF + DATA_PTR + SHM
buffer caps so both paths work.

## Build

Run inside Ubuntu 24.04 arm64 (glibc 2.39) with network access; the
`droidspaces-package` `static-gpu` workflow runs it in a container:

```sh
ARTIFACTS_DIR=/out WORKDIR=/work JOBS=4 STATIC_VERSION=0.8.3+anland6 \
  bash producers/labwc/StaticGpu/build-static-gpu.sh
```

The script installs the Ubuntu build dependencies, fetches pinned sources,
removes the shared development symlinks of all non-GPU libraries so the link
resolves to static archives, builds each dependency statically, then builds
wlroots+labwc twice (gles2-only for `labwc`, gles2+vulkan for `labwc-vulkan`)
with the hybrid compiler wrapper (`-static-libgcc -static-libstdc++` and
`-Wl,--exclude-libs,ALL` but no `-static`).

Output: `labwc-static-gpu-<version>-arm64.tar.gz` containing
`labwc-static/{labwc,labwc-vulkan,anland-env,xkb/,README.md}`.

## Runtime

Requirements on the target:

* glibc >= 2.39 (Ubuntu 24.04+, Debian 13, Ubuntu 26.04, ...)
* Mesa for Android Container / kgsl Turnip runtime providing `libEGL.so.1`,
  `libGLESv2.so.2`, `libgbm.so.1`; `labwc-vulkan` (or Vulkan clients) also need
  `libvulkan.so.1` and the `libvulkan_freedreno.so` ICD
  (e.g. the `mesa-for-android-container` bundle)
* `/dev/dri/renderD128` exposed to the container (or `ANLAND_DRM_DEVICE`)
* Anland display daemon and Android consumer

```sh
tar -xzf labwc-static-gpu-0.8.3+anland6-arm64.tar.gz
cd labwc-static
bash ../wayland ./anland-env ./labwc
# optional Vulkan renderer variant (needs libvulkan.so.1):
bash ../wayland ./anland-env ./labwc-vulkan
```

`anland-env` sets the same kgsl/Turnip environment as the dynamic package
(`EGL_PLATFORM=surfaceless`, `MESA_LOADER_DRIVER_OVERRIDE=kgsl`,
`TURNIP_KMD=kgsl`, `GALLIUM_DRIVER=freedreno`, `FD_FORCE_KGSL=1`,
`ANLAND_DRM_DEVICE=/dev/dri/renderD128`, ...), `XDG_RUNTIME_DIR`, the bundled
`xkb/` tree and `ANLAND_SOCKET=/run/display.sock`.  Values already present in
the environment (for example from a container `wayland` wrapper that points at
an external Mesa bundle) are preserved.  If `WLR_RENDERER=vulkan` is set and
the first argument is `./labwc`, `anland-env` automatically selects
`./labwc-vulkan` when present.

Select the renderer with `WLR_RENDERER=gles2` (default GPU path),
`WLR_RENDERER=vulkan` (Vulkan via `libvulkan_freedreno.so`, `labwc-vulkan`), or
`WLR_RENDERER=pixman` (CPU fallback).  If the GPU libraries live outside the
default loader path, set `LD_LIBRARY_PATH` (or the wrapper's equivalent) before
starting.

`StaticGpu/wlroots-static-compat.c` (based on `Static/`'s DRM/session stubs)
adds a file-backed `shm_open` override that keeps POSIX shm objects (XKB
keymap, linux-dmabuf feedback table) under `$TMPDIR` /
`$XDG_RUNTIME_DIR` / `/tmp` / `/data/local/tmp`, so `/dev/shm` is not required.
The reverted CPU `Static/` recipe does not include this override.

## Verification

The `static-gpu` workflow checks both ELFs: dynamic interpreter present,
`DT_NEEDED` restricted to the glibc runtime plus the GPU stack for that binary
(`labwc` must not link `libvulkan.so.1`), no non-GPU library dynamically
linked, all dynamic libraries resolve (`ldd`) in a clean Ubuntu 24.04 runtime
container, and `StaticGpu/tests/anland_labwc_smoke.c` passes for both binaries
with `/dev/shm` isolated (explicit pixman and auto-fallback paths).  Actual
kgsl/Turnip GPU rendering and input still need a device test.
