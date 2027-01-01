# Lws Anland backend recipes (`producers/lws/`)

Adds an **Anland display backend** to [KDJCPM/Lws](https://github.com/KDJCPM/Lws)
and builds Anland-flavoured Lws packages for **Debian 13 (arm64)** and
**Termux Native (aarch64/bionic)**.

Lws remains its upstream pure-C CPU compositor: the desktop is composed on
Lws's RGBA canvas, copied into the dmabuf selected by the Anland Android
consumer, and handed over through the Anland fence channel.  Consumer keyboard,
pointer, touch, wheel and clipboard events are translated into normal Wayland
seat / data-device events, so Wayland clients do not need Anland-specific code.

The Anland protocol core is the canonical `libdisplay_producer` from this
repository (`libdisplay_producer/display_producer.c` + `common/socket_utils.c`);
the Lws-specific adapter is `anland_backend/anland_backend.c`.

## Layout

| Path | Purpose |
| --- | --- |
| `anland_backend/anland_backend.c` | `lws_backend` implementation: Anland handshake, consumer dmabuf import, CPU copy/present/fence, input translation, clipboard bridge, reconnect |
| `lws.patch` | Upstream Lws changes: `--backend=anland`, `ANLAND_SOCKET` / `--anland-socket`, Makefile source list, external clipboard hooks in `data_device.c` |
| `sources.conf` | Pinned upstream Lws source tarball and SHA-256 (`172f33e` = v0.13.0 line) |
| `Debian13_v5/` | Debian 13 arm64 recipe, launcher and session entry |
| `Termux/` | Termux-native recipe, `lws-anland` / `startlws-anland` launchers and session entry |
| `tests/anland_smoke.c` | Fake Anland daemon + consumer end-to-end smoke test (initial frame, pointer cursor, Ctrl+End overview) |

## Anland backend

- `--backend=anland` (or `LWS_BACKEND=anland`) connects as a producer to the
  Anland daemon: `ANLAND_SOCKET` or `--anland-socket`, default
  `/run/display.sock`.  No DRM master, root, libinput or logind is used.
- Startup waits for a connected consumer (default 15 s, override with
  `LWS_ANLAND_WAIT_MS`); the consumer's screen geometry becomes the Lws output
  size.  The child Wayland socket defaults to `lws-0` for this backend.
- Consumer buffers must be CPU-mappable, linear and 8-bit SDR.  Anland carries
  Android HAL pixel formats (not DRM fourccs): `RGBA_8888` (1), `RGBX_8888`
  (2), `BGRA_8888` (5) and `BGRX_8888` (7) are supported; `R10G10B10A2`
  (HDR, format 43) is rejected, so disable HDR in the Anland app.  The backend
  copies the Lws canvas into the selected buffer (`DMA_BUF_IOCTL_SYNC`
  start/end) and signals `trigger_refresh` (an exported render fence is
  attached when the kernel/driver supports it).
- Consumer input maps to the standard Lws seat: evdev keycodes, absolute or
  relative pointer motion, buttons, vertical wheel, touch down/move/up, display
  refresh updates.  Horizontal wheel and tablet/HDR action events are accepted
  and drained but have no Lws-side effect.
- Clipboard is bidirectional for UTF-8 text: consumer `INPUT_TYPE_CLIPBOARD`
  becomes the Lws selection (`text/plain;charset=utf-8`, `text/plain`,
  `UTF8_STRING`); a client selection is read through a non-blocking pipe and
  queued to the consumer as `OUTPUT_TYPE_CLIPBOARD`.  External consumer text is
  not echoed back.
- If the consumer disconnects, the backend drops the session and retries; a new
  consumer with the **same** geometry re-attaches.  A geometry change asks Lws
  to exit so it can be restarted with the new mode.
- Client `zwp_linux_dmabuf_v1` is still advertised through Lws's existing
  software-import fallback (linear RGB/YUV); the Anland backend does not provide
  EGL/GBM GPU composition or parent GPU pass-through.

Limitations: no Xwayland, text-input/IME, audio/camera, multi-output or dynamic
mode switching.  Only one consumer output is supported.

## Debian 13 package

`Debian13_v5/build.sh` builds Lws inside a native `debian:13` arm64 container
(with the cross toolchain for the bundled libdrm/libffi/Wayland):

```sh
ANLAND_WITH_DEPS=1 ANLAND_SMOKE=1 \
  ARTIFACTS_DIR=/build/packages WORKDIR=/build/work JOBS=4 \
  bash producers/lws/Debian13_v5/build.sh
```

Output: `lws_0.13.0+anland1_arm64.deb` (and `.anland-lws-build-info`):

- `/usr/bin/lws` — Anland launcher (also `/usr/bin/startlws-anland` symlink);
  defaults `LWS_BACKEND=anland`, `ANLAND_SOCKET=/run/display.sock`,
  `XDG_RUNTIME_DIR=$HOME/Wayland`, `WAYLAND_DISPLAY=lws-0`, kgsl/Turnip
  environment for clients;
- `/usr/lib/lws/bin/lws` + `/usr/lib/lws/lib/*` — private Lws build and bundled
  liblws/libwayland/libdrm/libffi;
- `/usr/share/wayland-sessions/lws-anland.desktop`, license texts.

Install and run after the Anland daemon and Android consumer are up:

```sh
sudo apt install ./lws_0.13.0+anland1_arm64.deb
lws
```

The launcher passes `--help` / `--version` straight through; `lws --check`
verifies the private build and the Anland socket.

## Termux Native package

`Termux/build.sh` runs in a Termux aarch64 environment (e.g.
`termux/termux-docker:aarch64`) and builds with Termux clang against bionic,
using the vendored Wayland/libdrm/libffi trees:

```sh
ANLAND_WITH_DEPS=1 ARTIFACTS_DIR=/out WORKDIR="$HOME/lws-build" JOBS=4 \
  bash producers/lws/Termux/build.sh
```

Output: `lws-anland_0.13.0+anland1_aarch64.deb`:

- `$PREFIX/bin/lws-anland` — launcher;
- `$PREFIX/bin/startlws-anland` — reuses/starts the Termux `anland` daemon and
  runs Lws; defaults `ANLAND_SOCKET=$TMPDIR/anland/display_daemon.sock`,
  `XDG_RUNTIME_DIR=$TMPDIR/run`, `WAYLAND_DISPLAY=lws-0`;
- `$PREFIX/lib/lws-anland/{bin,lib}` — private Lws build/bundled libraries;
- `$PREFIX/share/wayland-sessions/lws-anland.desktop`.

```sh
pkg reinstall ./lws-anland_0.13.0+anland1_aarch64.deb
startlws-anland
```

The Termux package does not include Xwayland, Mesa, PipeWire or the Anland
daemon/app; those come from the Termux/Anland Termux ecosystem.

## Smoke test

`tests/anland_smoke.c` starts a real Anland daemon in-process, connects a fake
consumer with one 640×480 HAL RGBA_8888 memfd dmabuf, spawns the built Lws binary
with `--backend=anland`, and verifies:

1. the initial frame is non-zero (initial canvas copied into the consumer
   dmabuf);
2. a consumer pointer-motion event changes the frame (software cursor);
3. consumer `KEY_LEFTCTRL` + `KEY_END` changes the frame (recent-tasks
   overview).

It is run by the Debian recipe when `ANLAND_SMOKE=1` and by the `lws` workflow.
Actual Android kgsl rendering/display/input still need a device test.

## Workflow / release

`droidspaces-package`'s [`.github/workflows/lws.yml`](https://github.com/KDJCPM/droidspaces-package/blob/main/.github/workflows/lws.yml)
builds both targets, validates package contents and publishes the rolling
`anland-lws-packages` Release with:

- `anland-lws-debian13-<version>-arm64.tar.gz`
- `anland-lws-termux-<version>-aarch64.tar.gz`
- `anland-lws-manifest`, `SHA256SUMS`

Each tar contains `anland-lws-packages/<target>/<package>.deb` and
`.anland-lws-build-info`.
