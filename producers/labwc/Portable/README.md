# labwc portable Debian 13 glibc prefix

Builds a **relocatable Debian 13 (glibc) userland subset** for labwc with the
Anland v5 display backend, preserving the full feature set of the container
package: kgsl/Turnip GPU rendering, Vulkan, Xwayland, PipeWire audio/camera,
XKB, GLES2 and the complete glibc dependency chain.

The build runs inside a Debian 13 (trixie) arm64 chroot created by the
`portable` workflow in `droidspaces-package`.  The chroot root is the bundle
root (`$PREFIX`): everything is installed in place, then pruned, relocated and
packaged as `labwc-portable/`.

## What is inside

* `labwc` 0.8.3 with the Anland backend (`/usr/bin/labwc` launcher,
  `/usr/bin/labwc.bin` private build, `/usr/bin/startlabwc-anland` helper);
* `wlroots` 0.18.2 with the Anland external-swapchain patch and
  `libdisplay_producer` (PipeWire audio/camera);
* patched `Xwayland` built from Debian source with `xwayland.patch`
  (kgsl/Turnip fixes);
* Mesa built from
  [`mesa-for-android-container`](https://github.com/lfdevs/mesa-for-android-container)
  with Freedreno/Turnip `kgsl`, EGL/GLES2/GLX/GBM/VA and the
  `freedreno_icd*.json` Vulkan driver;
* Debian 13 glibc, `ld-linux-aarch64.so.1` and the runtime library closure;
* `foot`, `fuzzel`, PipeWire, WirePlumber, D-Bus, fonts, XKB data and the
  Vulkan/EGL loader configuration.

## Layout

```text
labwc-portable/               # $PREFIX (chroot root)
├── bin -> usr/bin
├── lib -> usr/lib
├── etc/  var/  run/  tmp/  dev/  proc/  sys/ ...
└── usr/
    ├── bin/                  # labwc, labwc.bin, anland-env, Xwayland, foot, ...
    ├── lib/                  # flat entry points to every runtime library
    │   ├── aarch64-linux-gnu/  # Debian multiarch libraries + DRI drivers
    │   ├── ld-linux-aarch64.so.1 -> aarch64-linux-gnu/ld-linux-aarch64.so.1
    │   └── dri/ gbm/ pipewire-0.3/ spa-0.2/ ...
    ├── libexec/
    │   └── labwc-portable/    # real wrapped binaries (keep original basename)
    └── share/                # X11/xkb, vulkan/icd.d, glvnd/egl_vendor.d, fonts, ...
```

* `$PREFIX/bin` points at `$PREFIX/usr/bin` and `$PREFIX/lib` at
  `$PREFIX/usr/lib`, matching Debian 13's merged-usr layout.
* Every ELF object carries a `$ORIGIN`-based RUNPATH (executables:
  `$ORIGIN/../lib`, libraries: `$ORIGIN` plus the flat/multiarch library
  directories).  No absolute `/usr/lib` paths are baked into RUNPATHs.
* The dynamic linker is Debian 13's `ld-linux-aarch64.so.1` from the bundle.
  The `labwc`/`startlabwc-anland` launchers and the generated wrappers in
  `usr/bin` invoke it explicitly, so a relocated prefix uses Debian 13's
  glibc instead of the host's.  Wrappers keep the real ELF under
  `usr/libexec/labwc-portable/<name>`, preserving the original basename so
  applications that derive configuration from `argv[0]` (PipeWire,
  WirePlumber, ...) keep loading `pipewire.conf`, `pipewire-pulse.conf`, etc.
  Symlinked tools (`pipewire-pulse -> pipewire`, `pw-play -> pw-cat`,
  `pkill -> pgrep`, `x-terminal-emulator`, `awk`, ...) get their own wrappers
  and absolute `/etc/alternatives` links are rewritten relative, so they keep
  their `argv[0]` identity in relocated mode too.
* Wrappers export bundle-relative XKB, EGL/DRI, Vulkan and PipeWire/
  WirePlumber lookup paths; the launchers additionally set the Anland
  environment through `anland-env`.
* `anland-env` computes `PREFIX` from its own location (`$PREFIX/bin/anland-env`
  or `$PREFIX/usr/bin/anland-env`), sets `XKB_CONFIG_ROOT=$PREFIX/usr/share/X11/xkb`,
  `XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-$PREFIX/Wayland}`, keeps `ANLAND_SOCKET`
  and `ANLAND_DRM_DEVICE` unchanged, and exports the kgsl/Turnip environment.

## Usage

### As a chroot rootfs (recommended)

```bash
tar -xzf labwc-portable-0.8.3+anland5-arm64.tar.gz
sudo mount --bind /dev  labwc-portable/dev
sudo mount -t proc proc labwc-portable/proc
sudo mount --bind /sys  labwc-portable/sys
sudo chroot labwc-portable /bin/startlabwc-anland
```

Inside the chroot `$PREFIX` resolves to `/`; the Anland display daemon socket
is expected at `/run/display.sock` (bind-mount it or set `ANLAND_SOCKET`) and
the kgsl render node at `/dev/dri/renderD128` (bind-mount it or set
`ANLAND_DRM_DEVICE`).

### Relocated (no chroot)

```bash
tar -xzf labwc-portable-0.8.3+anland5-arm64.tar.gz
export ANLAND_SOCKET=/path/to/display_daemon.sock
export ANLAND_DRM_DEVICE=/dev/dri/renderD128
./labwc-portable/bin/startlabwc-anland
```

The launcher computes `PREFIX` from its path, prepends `$PREFIX/bin` to
`PATH`, points XKB, Vulkan, EGL, DRI, PipeWire and fontconfig at the bundle,
and runs the binaries with the bundled Debian 13 loader.  `$PREFIX/Wayland`
is used as the default `XDG_RUNTIME_DIR`; override it if the prefix is
read-only.  `startlabwc-anland` starts a private D-Bus session bus (when none
is present), PipeWire, WirePlumber and `pipewire-pulse` best-effort and writes
their logs to `$XDG_RUNTIME_DIR/anland-*.log` before launching labwc.

## Build

The droidspaces-package workflow `portable.yml` creates the Debian 13 chroot
with `debootstrap`, clones `mesa-for-android-container` at the requested
ref, bind-mounts the sources into the chroot and runs this recipe:

```bash
# inside the Debian 13 arm64 chroot
MESA_SRC=/mesa WORKDIR=/work/build ARTIFACTS_DIR=/work/out JOBS=4 \
  bash /anland/producers/labwc/Portable/build.sh
```

The recipe:

1. installs the runtime packages and build dependencies (including
   `apt-get build-dep mesa` and `xwayland`, with `deb-src` enabled);
2. builds `libdisplay_producer`, wlroots 0.18.2, labwc 0.8.3 and the patched
   Xwayland from Debian source;
3. builds Mesa from `mesa-for-android-container` with the same flags as the
   fork's `debian-trixie` job (`freedreno,zink,virgl,llvmpipe`, Vulkan
   `freedreno` with `kgsl`, EGL/GLES/GLX/GBM/VA);
4. prunes build-only packages while keeping the runtime closure and
   dlopen'd modules;
5. runs `fixups.py` to create flat `usr/lib` entry points, rewrite RUNPATHs,
   make Vulkan/EGL manifests relative and wrap executables for the bundled
   loader;
6. smoke-tests the launchers, Xwayland, foot, fuzzel, PipeWire, WirePlumber,
   D-Bus and `anland-env`, then records the component versions in
   `build-info`.

The workflow packages the prefix and publishes `labwc-portable` with
`labwc-portable-manifest` and `SHA256SUMS`.

## Notes and limitations

* The bundle is large because it includes Debian 13 glibc, Mesa with
  llvmpipe/zink/virgl and LLVM runtime for the full feature set.
* Absolute paths inside bundled config files (for example Debian's
  `/etc/fonts/fonts.conf`) are handled by the launcher; arbitrary third-party
  programs started from outside the bundle still expect a normal rootfs and
  are best run inside the chroot.
* The Anland display daemon (`anland`) and Android consumer are not part of
  this bundle; it is the same deployment contract as the container package.
* Device-level rendering still depends on a working kgsl/Turnip stack
  (`/dev/dri/renderD128` + Mesa kgsl).  The workflow verifies loading,
  linking and the version/help entry points, not a live Android session.
