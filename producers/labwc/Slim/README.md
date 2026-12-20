# labwc minimal Debian 13 Slim rootfs (`Slim/`)

Builds a **minimal Debian 13 (trixie) chroot rootfs** for labwc + the Anland
v5 backend using Docker's official `debian:13-slim` image.  This recipe does
**not compile any program or dependency**:

* labwc 0.8.3 and patched Xwayland 24.1.6 come from the prebuilt
  `anland-labwc-packages` Release (`labwc_*.deb`, `xwayland_*.deb`);
* Mesa/Vulkan/EGL/DRI drivers come from the **Latest**
  [`lfdevs/mesa-for-android-container`](https://github.com/lfdevs/mesa-for-android-container/releases)
  release (`*_debian_trixie_arm64.tar.gz`) and are overlaid into the rootfs;
  Debian's Mesa packages only satisfy the package dependencies for labwc, and
  the old `libgallium-25` plus non-freedreno Vulkan ICDs/libraries are pruned
  so the release overlay is the active Mesa stack;
* PipeWire, WirePlumber, libcamera, D-Bus, fonts, XKB data, Xwayland
  dependencies, etc. are installed from Debian 13 with `apt`.

After installation the image is reduced to a busybox userland: `bash`,
`coreutils`, `procps`, `findutils`, `grep`, `sed`, `tar`, `apt`, `dpkg`,
`systemd`/`init-system-helpers`, PAM, `dash`, package databases, docs, manual
pages, locales and headers are removed, then `busybox --install -s /usr/bin`
creates the applet links (`ls`, `mkdir`, `cat`, `ps`, `sh`, `awk`, ...).

The CLI helpers `clear`, `tabs`, `tic`, `toe`, `tput`, `tset`, `tzselect`,
`foot`, `footclient`, `fuzzel`, the D-Bus client tools (`dbus-launch`,
`dbus-run-session`, `dbus-monitor`, `dbus-send`,
`dbus-update-activation-environment`), `pw-*`/`spa-*` CLI tools, xkb helper
tools, `update-mime-database`, `zdump`, and the `fc-*` query tools are also
removed.  The SPA `.so` plugins, `fc-cache`/`fc-match`, `dbus-daemon`, the
PipeWire/WirePlumber daemons and `setxkbmap`/`xkbcomp` stay.  The build runs
`fc-cache -fv` after pruning, so the font cache is pre-generated and the
rootfs intentionally has no terminal emulator or launcher.

## Rootfs layout

```text
labwc-slim/
├── rootfs/                    # chroot root (/)
│   ├── usr/bin/{labwc,anland-env,startlabwc-anland,Xwayland,pipewire,...}
│   ├── usr/bin/{ls,mkdir,ps,cat,sh,...} -> busybox
│   ├── usr/lib/labwc/         # private labwc build (labwc, libwlroots, libdisplay_producer)
│   ├── usr/lib/aarch64-linux-gnu/{dri,gbm,pipewire-0.3,spa-0.2,wireplumber-0.5}
│   ├── usr/share/{X11/xkb,vulkan/icd.d,glvnd/egl_vendor.d,pipewire,wireplumber,fonts}
│   ├── xdg_dir/               # bind mount of host XDG_RUNTIME_DIR
│   ├── run/                   # display.sock bind target
│   └── dev/proc/sys/...       # mountpoints
└── start-labwc-rootfs.sh      # host launcher
```

* `usr/bin/labwc` is a POSIX launcher; it runs
  `/usr/bin/anland-env /usr/lib/labwc/bin/labwc`.
* `usr/bin/anland-env` sets the Anland/kgsl environment and preserves
  `XDG_RUNTIME_DIR`; `ANLAND_SOCKET` defaults to `/run/display.sock` and
  `ANLAND_DRM_DEVICE` to `/dev/dri/renderD128`.
* `usr/bin/startlabwc-anland` pins `XDG_RUNTIME_DIR=/xdg_dir`, starts a private
  D-Bus session bus, PipeWire, WirePlumber and `pipewire-pulse` best-effort
  (logs in `/xdg_dir/anland-*.log`), then executes labwc.
* Mesa's `freedreno_icd.aarch64.json` uses the absolute
  `/usr/lib/aarch64-linux-gnu/libvulkan_freedreno.so` path, which is valid
  inside the chroot.

## Usage

The host needs the Anland display daemon running (default socket
`/run/display.sock`) and a kgsl render node under `/dev/dri`.

```bash
tar -xzf labwc-slim-0.8.3+anland5-arm64.tar.gz
cd labwc-slim
./start-labwc-rootfs.sh
```

`start-labwc-rootfs.sh` performs (and cleans up) the equivalent of:

```bash
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-$HOME/Wayland}"
mkdir -p rootfs/dev/dri "$XDG_RUNTIME_DIR" rootfs/xdg_dir
touch rootfs/run/display.sock
sudo mount --bind /dev/dri/ rootfs/dev/dri
sudo mount -t proc proc rootfs/proc
sudo mount --bind /run/display.sock rootfs/run/display.sock
sudo mount --bind "$XDG_RUNTIME_DIR" rootfs/xdg_dir
sudo chroot rootfs /bin/startlabwc-anland
```

It also bind-mounts `/dev/null`, `/dev/zero`, `/dev/random`, `/dev/urandom`,
`/dev/tty`, `/dev/ptmx`, `/dev/pts`, a `/dev/shm` tmpfs and `/sys`, and
unmounts everything when the session ends.  `rootfs/startlabwc-anland` always
sets `XDG_RUNTIME_DIR=/xdg_dir`; the host directory is visible there via the
`rootfs/xdg_dir` bind mount.  Override `XDG_RUNTIME_DIR` on the host to place
sockets/logs elsewhere.  `ANLAND_SOCKET` and `ANLAND_DRM_DEVICE` can be passed
through the environment.  Because the chroot runs as root, `startlabwc-anland`
aligns the bind-mounted runtime directory's owner with the chroot uid (a no-op
for a root-owned host directory such as `/root/Wayland`); D-Bus and PipeWire
require the runtime directory to be owned by the current uid.

The launcher accepts an optional rootfs directory and passes remaining
arguments to labwc, e.g.:

```bash
./start-labwc-rootfs.sh --version
./start-labwc-rootfs.sh /path/to/rootfs --version
```

## Build workflow

[`slim.yml`](https://github.com/KDJCPM/droidspaces-package/blob/main/.github/workflows/slim.yml)
in `droidspaces-package`:

1. downloads the `anland-labwc-packages` Debian 13 `.deb` asset and the latest
   `mesa-for-android-container` `debian_trixie_arm64` asset;
2. builds the Docker image from `debian:13-slim` using `Dockerfile` (the build
   context also contains `debs/`, `mesa/` and `scripts/`);
3. exports the container filesystem (`docker export`), packs
   `labwc-slim/rootfs` + `start-labwc-rootfs.sh`, and validates it (layout,
   busybox applets, no bash/apt/dpkg/systemd/PAM, removed CLI helpers, SPA
   `.so` plugins, pre-generated fontconfig cache, chroot version/loader checks,
   external launcher mounts and service startup);
4. publishes the `labwc-slim` Release with the rootfs tar, standalone launcher,
   `labwc-slim-manifest` and `SHA256SUMS`.

Workflow inputs: `anland_repo`/`anland_ref`, `labwc_release`/`labwc_repo`,
`mesa_repo`/`mesa_release` (`latest` by default), `debian_image`
(`debian:13-slim`), `publish_release`.

## Limitations

* Device-level rendering/input/audio/camera is not exercised in CI; only
  linking, versions, config loading, service startup and mount cleanup are
  verified.
* `pipewire-pulse`/`wireplumber` need the D-Bus session bus started by
  `startlabwc-anland`; without a system bus, BlueZ/logind warnings are normal.
* `python3`/`patchelf` are not included; this rootfs is intended for running
  labwc, not for building or debugging packages.
