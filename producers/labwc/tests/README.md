# Anland labwc backend test harness

Small tools used to validate the backend against a real display daemon on an
Adreno/kgsl container.  They link against the consumer side of the Anland
protocol (`libdisplay_consumer`) and GBM.

* `consumer_gbm.c` — allocates `NBUFS` linear `ABGR8888` dmabufs with GBM,
  registers them with the daemon and rotates frames, waiting for the producer's
  render fence.  Prints how many frames were presented.
* `input_consumer.c` — same, but also sends keyboard/pointer/touch input events
  through the data channel.  Use it with `input-client.c`.
* `text_consumer.c` — sends `INPUT_TYPE_TEXT_INPUT` committed-text payloads
  through the variable-length event API.
* `input-client.c` — minimal Wayland/xdg-shell client that maps a 1280x720
  window, binds `wl_seat`, prints keyboard key events (decoded through the
  compositor keymap), pointer and touch events.

Build (inside the chroot/container, with the Anland build tree available):

```sh
B=/path/to/anland-build          # cmake build dir of the Anland repository
gcc -O2 -o consumer_gbm consumer_gbm.c \
    -I$ANLAND/libdisplay_consumer -I$ANLAND/common \
    $B/libdisplay_consumer.so -Wl,-rpath,$B -lgbm -ldrm

# input-client also needs wayland-client, xkbcommon and generated xdg-shell code
wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.h
wayland-scanner private-code  /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-protocol.c
gcc -O2 -o input-client input-client.c xdg-shell-protocol.c \
    $(pkg-config --cflags --libs wayland-client xkbcommon)
```

Run (one possible ordering; the consumer may start before or after labwc):

```sh
display_daemon /tmp/anland.sock &
ANLAND_DRM_DEVICE=/dev/dri/renderD128 consumer_gbm /tmp/anland.sock &
ANLAND_SOCKET=/tmp/anland.sock ANLAND=1 ANLAND_DRM_DEVICE=/dev/dri/renderD128 \
  EGL_PLATFORM=surfaceless MESA_LOADER_DRIVER_OVERRIDE=kgsl \
  GALLIUM_DRIVER=freedreno LD_LIBRARY_PATH=$PREFIX/lib \
  $PREFIX/bin/labwc -d &
WAYLAND_DISPLAY=wayland-0 input-client
```

Expected results on a working stack:

* `consumer_gbm`: `total 88 frames presented` (out of 90 requested; the first
  frames race with session establishment), each with a valid sync-file fence.
* `input-client`: `RESULT keyboard=YES pointer=YES touch=YES` and the injected
  key `a`, pointer motion/buttons/axis and touch down/motion/up events.
* committed text: the client decodes the injected UTF-8 text (`Anland`,
  `你好A`) through the private Unicode keymap.
* killing the consumer and starting a second one does not restart labwc; the
  second session renders again.

These tools are diagnostics, not part of the installed package.
