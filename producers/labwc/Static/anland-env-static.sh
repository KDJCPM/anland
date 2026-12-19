#!/bin/bash
# Anland environment helper for the fully static labwc build.
#
# The static executable does not need this script: it defaults ANLAND_SOCKET to
# /run/display.sock, XDG_RUNTIME_DIR to $HOME/Wayland and XKB_CONFIG_ROOT to the
# bundled ./xkb directory.  It is included for parity with the .deb package and
# for deployments that prefer an explicit environment.
export QT_QPA_PLATFORM=wayland
export ANLAND_SOCKET="${ANLAND_SOCKET:-/run/display.sock}"
export ANLAND=1
export ANLAND_NO_DRM_DEVICE=1
export EGL_PLATFORM=surfaceless
export ANLAND_DRM_DEVICE="${ANLAND_DRM_DEVICE:-/dev/dri/renderD128}"
export ANLAND_SKIP_IMPLICIT_SYNC_WAIT=1
export MESA_LOADER_DRIVER_OVERRIDE=kgsl
export TURNIP_KMD=kgsl
export GALLIUM_DRIVER=freedreno
export FD_FORCE_KGSL=1
export XWAYLAND_FORCE_KGSL_SURFACELESS=1
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-$HOME/Wayland}"

# Prefer the xkb tree bundled next to the executable, then the container's
# xkeyboard-config.  Do not override an explicit XKB_CONFIG_ROOT.
if [ "${ANLAND_KEEP_XKB_ENV:-0}" != 1 ] && [ -z "${XKB_CONFIG_ROOT:-}" ]; then
    self_dir="$(dirname "$(readlink -f "$0" 2>/dev/null || echo "$0")")"
    if [ -f "$self_dir/xkb/rules/evdev.xml" ]; then
        export XKB_CONFIG_ROOT="$self_dir/xkb"
        unset XKB_CONFIG_EXTRA_PATH
    elif [ -f /usr/share/X11/xkb/rules/evdev.xml ]; then
        export XKB_CONFIG_ROOT=/usr/share/X11/xkb
        unset XKB_CONFIG_EXTRA_PATH
    fi
fi
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR" 2>/dev/null || true
exec "$@"
