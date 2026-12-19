#!/bin/bash
# Anland session environment for labwc.
#
# This is the deployment contract of the Anland container/prefix: the Android
# consumer owns the display socket, the GPU is exposed through the kgsl/Turnip
# Mesa stack, and the compositor renders through EGL without a DRM master.
# The bundle root is $PREFIX; every runtime path is resolved relative to it.
export PREFIX="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# The package installs this script as $PREFIX/usr/bin/anland-env and exposes
# $PREFIX/bin -> usr/bin.  Invoked through the merged-usr path, the parent of
# usr/bin is $PREFIX/usr; walk up once more to the bundle root.
if [ ! -d "$PREFIX/usr" ] && [ -d "$PREFIX/../usr" ]; then
	PREFIX="$(cd "$PREFIX/.." && pwd)"
fi
PREFIX_DIR="${PREFIX%/}"
export QT_QPA_PLATFORM=wayland
export ANLAND_SOCKET="${ANLAND_SOCKET:-/run/display.sock}"
export ANLAND=1
export ANLAND_NO_DRM_DEVICE=1
export EGL_PLATFORM=surfaceless
export ANLAND_DRM_DEVICE=/dev/dri/renderD128
export ANLAND_SKIP_IMPLICIT_SYNC_WAIT=1
export MESA_LOADER_DRIVER_OVERRIDE=kgsl
export TURNIP_KMD=kgsl
export GALLIUM_DRIVER=freedreno
export FD_FORCE_KGSL=1
export XWAYLAND_FORCE_KGSL_SURFACELESS=1
# Pin xkeyboard-config to the tree shipped inside $PREFIX unless a deployment
# explicitly wants to keep an inherited Android XKB path.
if [ "${ANLAND_KEEP_XKB_ENV:-0}" != 1 ]; then
	export XKB_CONFIG_ROOT="$PREFIX_DIR/usr/share/X11/xkb"
	unset XKB_CONFIG_EXTRA_PATH
fi
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-$PREFIX_DIR/Wayland}"
mkdir -p "$XDG_RUNTIME_DIR"
exec "$@"
