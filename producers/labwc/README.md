# labwc Anland backend

An Anland display backend for [labwc](https://github.com/labwc/labwc),
replacing the distribution compositor package with an Anland-capable `labwc`
command.

The Anland consumer (Android app) owns the display buffers.  The backend
imports the consumer's dmabufs as a wlroots external swapchain, lets the labwc
scene render into the selected buffer, presents with a render fence, and
translates the consumer's input/clipboard/committed-text events into normal
wlroots input devices.  No DRM master, no libinput and no `wlr_session` are
required inside the container.

## Recipes

| Recipe | Runtime | Sources |
|--------|---------|---------|
| `Debian13_v5/` | Debian 13 (trixie) arm64 container | wlroots 0.18.2, labwc 0.8.3 (pinned tarballs in `sources.conf`), Xwayland from APT source |
| `Ubuntu2604_v5/` | Ubuntu 26.04 arm64 container | same pinned wlroots/labwc, Xwayland from APT source |
| `Termux/` | Termux Native (aarch64, bionic) | same pinned wlroots/labwc; Termux packages, no Xwayland build (Termux's `xwayland` package is a dependency) |
| `Portable/` | relocatable Debian 13 glibc prefix (chroot or relocated, arm64) | pinned wlroots/labwc, Debian 13 Xwayland source, Mesa from `mesa-for-android-container`; full runtime closure |
| `Slim/` | minimal Debian 13 Slim Docker chroot rootfs (busybox userland) | prebuilt labwc/Xwayland `.deb` from `anland-labwc-packages`; Mesa/EGL/Vulkan from the **Latest** `mesa-for-android-container` release; rest from Debian 13 apt; nothing compiled |
| `Static/` | any modern Linux kernel arm64 (musl, pixman) | wlroots/labwc/cairo/pango pinned in the script; no dynamic dependencies |
| `StaticGpu/` | glibc arm64 (Ubuntu 24.04+, Debian 13, ...) with kgsl/Turnip Mesa | wlroots/labwc/wayland/glib/cairo/pango/... static; only glibc + EGL/GLES/GBM/Vulkan dynamic |

The Debian 13 and Ubuntu 26.04 recipes build:

* `labwc_<version>+anland5_arm64.deb` — program and package name are `labwc`
  (the command stays `labwc`); it carries the matched private
  `libwlroots-0.18.so` and `libdisplay_producer.so` under `/usr/lib/labwc/`,
  installs `/usr/bin/labwc` (Anland launcher), `/usr/bin/anland-env` and the
  `/usr/share/wayland-sessions/labwc.desktop` session entry, and replaces the
  distribution `labwc` package;
* a kgsl/Turnip-patched `xwayland_*+anland_arm64.deb` built from the
  distribution source with `xwayland.patch`.

`wlroots.patch` adds the external-swapchain support and the private keymap
hook used by committed-text input; `labwc.patch` integrates the backend and
whole-buffer repaint.  Backend sources live in `anland_backend/` and are
copied into `labwc/src/anland_backend/` by the build scripts.

## Portable Debian 13 glibc prefix (`Portable/`)

`Portable/` builds a **relocatable Debian 13 (glibc) userland subset** for
labwc while keeping the full feature set of the container package: kgsl/Turnip
GPU rendering, Vulkan, Xwayland, PipeWire audio/camera, XKB and GLES2.

The `portable` workflow in `droidspaces-package` creates a Debian 13 arm64
chroot with `debootstrap`, clones `mesa-for-android-container` into the runner
and runs this recipe inside the chroot.  The chroot root is the bundle root
(`$PREFIX`), so the result is a rootfs-like prefix:

```text
labwc-portable/
├── bin -> usr/bin          lib -> usr/lib
├── etc/ var/ run/ tmp/ dev/ proc/ sys/ ...
└── usr/{bin,lib,share,local,...}
```

* `usr/bin/labwc` is a launcher (`startup.sh`), `usr/bin/labwc.bin` is the
  private build, `usr/bin/startlabwc-anland` starts a private D-Bus session
  bus, PipeWire, WirePlumber and `pipewire-pulse` and then labwc, and
  `usr/bin/anland-env` computes `PREFIX` from its own path
  (`$PREFIX/bin/anland-env` or `$PREFIX/usr/bin/anland-env`).
* `anland-env` sets `XKB_CONFIG_ROOT=$PREFIX/usr/share/X11/xkb`,
  `XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-$PREFIX/Wayland}` and keeps
  `ANLAND_SOCKET`/`ANLAND_DRM_DEVICE` unchanged.
* Every ELF object gets a `$ORIGIN` RUNPATH (`$ORIGIN/../lib` for executables,
  `$ORIGIN` plus flat/multiarch lib dirs for libraries) and `usr/lib` exposes
  flat entry points to the Debian multiarch libraries, DRI drivers, GBM,
  PipeWire/SPA modules and Vulkan/EGL drivers.
* Debian 13's `ld-linux-aarch64.so.1` is bundled; the launchers and the
  generated `usr/bin` wrappers invoke it explicitly so relocated prefixes do
  not depend on the host glibc.
* Xwayland is rebuilt from Debian source with `xwayland.patch`; Mesa is
  compiled from `mesa-for-android-container` with the fork's full
  `debian-trixie` flags (`freedreno,zink,virgl,llvmpipe`, Vulkan `freedreno`
  with `kgsl`, EGL/GLES/GLX/GBM/VA).

See `Portable/README.md` for the bundle layout, usage (chroot and relocated)
and build details.

## Minimal Debian 13 Slim Docker rootfs (`Slim/`)

`Slim/` builds a **busybox-minimal Debian 13 chroot rootfs** directly from
Docker's `debian:13-slim` image.  Nothing is compiled: the Anland-patched
labwc and Xwayland `.deb` files come from the prebuilt `anland-labwc-packages`
Release, Mesa/EGL/Vulkan/DRI drivers from the **Latest**
`mesa-for-android-container` release (`debian_trixie_arm64` asset), and audio/
video/desktop dependencies from Debian 13 apt.  `bash`, `coreutils`, `procps`,
`apt`, `dpkg`, `systemd`, docs/locales and package databases are removed after
installation; `busybox --install -s /usr/bin` supplies `ls`, `mkdir`, `ps`,
`sh`, `awk`, etc.

The rootfs launcher mounts `/dev/dri`, essential `/dev` nodes, `/proc`, `/sys`,
`/run/display.sock` and the host `XDG_RUNTIME_DIR` (at `rootfs/xdg_dir`) before
`chroot rootfs /bin/startlabwc-anland`.  `startlabwc-anland` pins
`XDG_RUNTIME_DIR=/xdg_dir` and starts the private D-Bus/PipeWire/WirePlumber/
pipewire-pulse stack.  The rootfs intentionally omits terminal/launcher apps
(`foot`/`fuzzel`) and CLI query/debug helpers, keeps the SPA `.so` plugins and
`fc-cache`, and pre-generates the font cache with `fc-cache -fv` during the
Docker build.  See `Slim/README.md` and the `slim` workflow in
`droidspaces-package`.

## Termux Native (`Termux/`)

`Termux/` builds `labwc-anland_<version>_aarch64.deb` for Termux Native
(Anland: Termux, bionic libc).  It uses the same `anland_backend/` and applies
the Termux delta patches on top of the `Debian13_v5` base patches:

* `wlroots.patch` — Android `shm_open`/Xwayland/xcursor paths, surfaceless EGL
  when there is no DRM render node, a DMABUF placeholder allocator for
  wlroots' internal modeset buffer, and Termux-friendly script shebangs;
* `labwc.patch` — compiles out libinput and DRM/session paths, defaults
  Termux socket/runtime/xkb paths and enables `ANLAND_SURFACELESS_EGL=1`;
* `libinput-shim/` — header-only libinput stub for configure-time detection;
* `startlabwc-anland.sh` — session helper (starts/reuses the `anland` daemon,
  sets up kgsl/Turnip + PipeWire, launches `labwc-anland`).

The recipe runs inside a Termux aarch64 environment such as
`termux/termux-docker:aarch64`; `droidspaces-package`'s labwc workflow builds
it as target `termux` and publishes `anland-labwc-termux-<version>-aarch64.tar.gz`
in the `anland-labwc-packages` release:

```sh
# inside Termux (aarch64)
ARTIFACTS_DIR=/out WORKDIR="$HOME/labwc-build" JOBS=4 \
  bash producers/labwc/Termux/build.sh
```

The package installs `$PREFIX/bin/labwc-anland`,
`$PREFIX/bin/startlabwc-anland`, private libraries under
`$PREFIX/lib/labwc-anland/`, a Wayland session file and license texts.  See
`Termux/README.md` for usage and dependencies.  The container recipes keep
publishing `.deb` packages with the distribution `labwc` command name; the
Termux package uses `labwc-anland` so it can coexist with a distribution
`labwc` package in Termux's `$PREFIX`.

## Build environment

The recipes are driven by `droidspaces-package`'s
`build-anland-compositor.yml` and normally build inside the native ARM64
distribution container:

```sh
# inside a Debian 13 or Ubuntu 26.04 arm64 container, as a normal user
cd producers/labwc/Debian13_v5      # or Ubuntu2604_v5
ANLAND_WITH_DEPS=1 ANLAND_INSTALL=0 ARTIFACTS_DIR=/build/packages \
WORKDIR=/build/work JOBS=4 bash build.sh
```

Artifacts (`labwc_*.deb`, `xwayland_*.deb`, `SHA256SUMS`) are written to
`$ARTIFACTS_DIR` (default `artifacts/`).  `ANLAND_WITH_DEPS=1` installs the
native build dependencies through `sudo`; `ANLAND_INSTALL=1` installs the
finished packages.  `WLROOTS_PATCH`, `LABWC_PATCH` and `XWAYLAND_PATCH`
override the patches next to a recipe.

The Anland consumer/daemon are not part of this package; the backend connects
to `/run/display.sock` (overridable with `ANLAND_SOCKET`) and retries until the
Android consumer appears.

## Runtime

```sh
labwc              # launcher: applies anland-env and execs the private build
labwc --check      # verify private build, socket and DRM node
```

The container environment expected by the launcher is documented in
`Debian13_v5/anland-env.sh` (kgsl/Turnip Mesa, `EGL_PLATFORM=surfaceless`,
`ANLAND_DRM_DEVICE=/dev/dri/renderD128`, ...).

## Fully static build (`static` workflow)

`Static/` contains a self-contained recipe for a **fully static** ARM64 `labwc`
executable for Anland.  It is built only by `droidspaces-package`'s `static`
workflow (`.github/workflows/static.yml`) inside an Alpine 3.22 (musl) container
and published as a tar package to the rolling `labwc-static` Release.  The
regular package workflow is unchanged and keeps publishing `.deb` packages.

The CPU static recipe and `static.yml` were rolled back to the `labwc-static`
tag era (`droidspaces-package` tag `ef7a3da`; anland recipe state `7b0aab3`)
while keeping only the cairo release-tarball pin fix required for builds.  As a
result, `Static/` **does not** include the later `/dev/shm` override or the fake
consumer smoke test: on Android containers without `/dev/shm`, `labwc-static`
can fail with `Failed to allocate shm file for keymap`.  Use
`labwc-static-gpu` (which carries its own shm override) on such devices, or
provide `/dev/shm`.

A second recipe, `StaticGpu/`, keeps the same static stack but leaves glibc and
the EGL/GLES/GBM (and optionally Vulkan) runtime dynamic so wlroots can render
on the GPU with the kgsl/Turnip stack, exactly like the dynamic package.  It
builds two binaries: `labwc` (gles2/EGL + GBM; same GPU closure as the dynamic
package and no `libvulkan.so.1` dependency) and `labwc-vulkan` (adds the wlroots
Vulkan renderer and `libvulkan.so.1`; uses the target's
`libvulkan_freedreno.so` ICD).  It is built by `static-gpu.yml` and published to
`labwc-static-gpu`; see `StaticGpu/README.md`.  The two recipes can coexist:
`labwc-static` is the CPU-only, no-glibc, no-Mesa variant for devices without a
usable GPU stack (or with `/dev/shm`), while `labwc-static-gpu` is the hybrid
GPU variant.

What makes it static and portable:

* Alpine musl toolchain; `labwc`, patched `wlroots`, the Anland backend,
  `libdisplay_producer` and all UI dependencies (wayland, xkbcommon, glib,
  cairo, pango, harfbuzz, fontconfig, freetype, pixman, libxml2, libpng, ...)
  are linked into one ELF with no `DT_NEEDED` and no dynamic interpreter;
* `wlroots` is built with `-Dauto_features=disabled` (pixman renderer only, no
  GLES/EGL/GBM, no backends, no Xwayland); `libinput` is compiled out of labwc
  and `libdisplay_producer` is built without PipeWire audio/camera, so no GPU
  stack, libinput, udev or PipeWire libraries are needed at runtime;
* rendering uses wlroots' pixman renderer into CPU-mapped consumer dmabufs
  (the backend's `anland_buffer` implements `begin/end_data_ptr_access` via
  `mmap` + `DMA_BUF_IOCTL_SYNC`);
* `Static/labwc-static.patch` adds the `LABWC_STATIC_ANLAND` /
  `LABWC_STATIC_NO_LIBINPUT` compile-out and portable defaults:
  `ANLAND_SOCKET=/run/display.sock`, `XDG_RUNTIME_DIR=$HOME/Wayland` and
  `XKB_CONFIG_ROOT` preferring the bundled `xkb/` directory;
* `Static/wlroots-static-compat.c` supplies the DRM-lease/session symbols
  labwc references that wlroots omits when DRM/session backends are disabled
  (no shm override in the tag-era CPU static recipe; `StaticGpu/` carries its
  own copy with the file-backed shm override).

Build entry point (run inside Alpine 3.22 arm64; the workflow does this in
Docker and never compiles locally):

```sh
ARTIFACTS_DIR=/out WORKDIR=/work JOBS=4 bash producers/labwc/Static/build-static.sh
```

The resulting `labwc-static-<version>-arm64.tar.gz` contains `labwc/` with the
stripped static executable, `anland-env`, a README and the `xkb` data tree.
`SHA256SUMS` and `labwc-static-manifest` are published next to the tar.

## Hybrid static/GPU build (`static-gpu` workflow)

`StaticGpu/` is the GPU-capable counterpart: labwc, wlroots, wayland,
xkbcommon, pixman, glib, cairo, pango, harfbuzz, fontconfig, freetype and
libxml2 are static, while only glibc plus the GPU runtime is dynamic.  It
produces two binaries: `labwc` (wlroots `gles2` renderer + `gbm` allocator;
dynamic `libEGL.so.1`, `libGLESv2.so.2`, `libgbm.so.1` only, no
`libvulkan.so.1`) and `labwc-vulkan` (also builds the wlroots Vulkan renderer,
so it additionally links `libvulkan.so.1` and can load the target's
`libvulkan_freedreno.so` ICD).  The Anland backend reports the kgsl render
node; both binaries fall back to pixman in `auto` mode if the GPU renderer
cannot be created, and `WLR_RENDERER=pixman` forces CPU.

`StaticGpu/` owns `wlroots-static-compat.c` (the `Static/` stubs plus the
file-backed `shm_open` override, so no `/dev/shm` mount is needed) and
`tests/anland_labwc_smoke.c` (the fake Anland consumer smoke test).

Built by `droidspaces-package`'s `.github/workflows/static-gpu.yml` inside
Ubuntu 24.04 arm64 and published to the `labwc-static-gpu` Release as
`labwc-static-gpu-<version>-arm64.tar.gz`.  The workflow validates both
`DT_NEEDED` whitelists and runs the Anland fake-consumer smoke test for both
binaries in a clean Ubuntu 24.04 runtime container with `/dev/shm` isolated.
Actual GPU rendering needs a device with the Mesa for Android Container/Turnip
stack.  See `StaticGpu/README.md`.

## Test harness

`tests/` contains the GBM consumer, input/text injectors and Wayland test
client used to validate the backend against a real display daemon (see
`tests/README.md`).

## Limitations

* One output; Anland extended-display events are ignored.
* 8-bit SDR consumer buffers only (10-bit HDR is rejected with a log message).
* Native tablet input is consumed but not forwarded yet.

Other distributions (Fedora, Arch) are planned; Debian 13, Ubuntu 26.04,
Termux Native and the portable Debian 13 glibc prefix recipes are provided so
far.  Termux Native needs a device with a working kgsl/Turnip Mesa stack; on
other devices, use the containers, the portable prefix, the hybrid
`labwc-static-gpu` build (GPU) or the pure `labwc-static` build (CPU only).
