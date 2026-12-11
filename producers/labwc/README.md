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

| Recipe | Distribution | Sources |
|--------|--------------|---------|
| `Debian13_v5/` | Debian 13 (trixie) arm64 | wlroots 0.18.2, labwc 0.8.3 (pinned tarballs in `sources.conf`), Xwayland from APT source |
| `Ubuntu2604_v5/` | Ubuntu 26.04 arm64 | same pinned wlroots/labwc, Xwayland from APT source |

Both recipes build:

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

## Test harness

`tests/` contains the GBM consumer, input/text injectors and Wayland test
client used to validate the backend against a real display daemon (see
`tests/README.md`).

## Limitations

* One output; Anland extended-display events are ignored.
* 8-bit SDR consumer buffers only (10-bit HDR is rejected with a log message).
* Native tablet input is consumed but not forwarded yet.

Other distributions (Fedora, Arch) are planned; only Debian 13 and Ubuntu
26.04 recipes are provided so far.
