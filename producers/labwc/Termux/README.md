# labwc Termux-native recipe

Builds `labwc-anland` for **Termux Native** (aarch64, bionic libc) with the
Anland v5 display backend.  The package is meant for the
[Anland: Termux](https://github.com/lfdevs/anland-termux) ecosystem: the
`anland` display daemon and the Anland Termux Android app still come from that
project; this recipe only adds the labwc compositor.

## Output

`labwc-anland_0.8.3+anland5_aarch64.deb`:

* `$PREFIX/bin/labwc-anland` — launcher for the private build;
* `$PREFIX/bin/startlabwc-anland` — helper that reuses/starts the `anland`
  daemon, prepares kgsl/Turnip and PipeWire, and runs `labwc-anland`;
* `$PREFIX/lib/labwc-anland/bin/labwc` — labwc 0.8.3 with the Anland backend;
* `$PREFIX/lib/labwc-anland/lib/libwlroots-0.18.so`,
  `libdisplay_producer.so` — matched private libraries;
* `$PREFIX/share/wayland-sessions/labwc-anland.desktop`;
* `$PREFIX/share/doc/labwc-anland/copyright`.

## Build

Run inside an aarch64 Termux environment (for example
`termux/termux-docker:aarch64`).  The droidspaces-package `build-anland-packages.yml`
workflow does this automatically for `labwc_target=termux`.

```sh
ARTIFACTS_DIR=/out WORKDIR="$HOME/labwc-build" JOBS=4 \
  bash producers/labwc/Termux/build.sh
```

The script installs Termux build dependencies through `pkg` (including
`x11-repo`), downloads the pinned wlroots/labwc tarballs from `sources.conf`,
applies the base `Debian13_v5` patches plus the Termux patches in this
directory, builds `libdisplay_producer`, wlroots, labwc, packages the `.deb`,
installs it inside Termux and smoke-tests `labwc-anland --version`,
`labwc-anland --help` and `startlabwc-anland --help`.

## Patches

* `wlroots.patch` — applied on top of `../Debian13_v5/wlroots.patch`:
  Android `shm_open` under the Termux tmp directory, Xwayland/xcursor paths,
  `EGL_MESA_platform_surfaceless` when no DRM render node exists, a DMABUF
  placeholder allocator for wlroots' internal modeset buffer, and a Termux
  shebang for the shader-embed script.
* `labwc.patch` — applied on top of `../Debian13_v5/labwc.patch`:
  compiles out libinput and DRM/session code paths, defaults
  `ANLAND_SOCKET`/`XDG_RUNTIME_DIR`/`XKB_CONFIG_ROOT` for Termux, and enables
  `ANLAND_SURFACELESS_EGL=1` by default (set to `0` to disable).
* `libinput-shim/` — header-only `libinput` stub so labwc's configure step
  finds libinput even though Termux has no libinput package; the calls are
  compiled out by `labwc.patch`.

## Usage (Termux Native)

```sh
pkg reinstall ./labwc-anland_0.8.3+anland5_aarch64.deb
pkill -f anland; anland > /dev/null 2>&1 &      # Anland daemon from anland-termux
startlabwc-anland                              # starts labwc + PipeWire helpers
```

Useful environment variables: `ANLAND_SOCKET`, `ANLAND_LABWC_DEBUG=1`,
`ANLAND_LABWC_SOFTWARE=1`, `ANLAND_AUDIO_DEBUG=1`, `ANLAND_LOG_DIR`,
`XKB_DEFAULT_LAYOUT`.

The package does not include Xwayland, Mesa or the Anland daemon; install
Termux's `xwayland`, `mesa` (kgsl/Turnip: `mfac-mesa`, `mfac-mesa-global`) and
the `anland` package from Anland: Termux.
