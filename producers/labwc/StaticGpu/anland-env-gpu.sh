#!/bin/bash
# Anland GPU environment helper for the hybrid static-gpu labwc build.
#
# The hybrid executables default ANLAND_SOCKET to /run/display.sock,
# XDG_RUNTIME_DIR to $HOME/Wayland and XKB_CONFIG_ROOT to the bundled ./xkb
# directory, and wlroots auto-selects the GLES2 renderer from the kgsl render
# node.  This script exports the same kgsl/Turnip Mesa environment as the
# dynamic Anland labwc package so EGL/GLES/Vulkan drivers find the device.
# Values already set by the caller (for example a container "wayland" wrapper
# that points at an external mesa-for-android-container) are preserved.
self_dir="$(dirname "$(readlink -f "$0" 2>/dev/null || echo "$0")")"

export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-wayland}"
export ANLAND_SOCKET="${ANLAND_SOCKET:-/run/display.sock}"
export ANLAND=1
export ANLAND_NO_DRM_DEVICE=1
export EGL_PLATFORM="${EGL_PLATFORM:-surfaceless}"
export ANLAND_DRM_DEVICE="${ANLAND_DRM_DEVICE:-/dev/dri/renderD128}"
export ANLAND_SKIP_IMPLICIT_SYNC_WAIT="${ANLAND_SKIP_IMPLICIT_SYNC_WAIT:-1}"
export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-kgsl}"
export TURNIP_KMD="${TURNIP_KMD:-kgsl}"
export GALLIUM_DRIVER="${GALLIUM_DRIVER:-freedreno}"
export FD_FORCE_KGSL="${FD_FORCE_KGSL:-1}"
export XWAYLAND_FORCE_KGSL_SURFACELESS="${XWAYLAND_FORCE_KGSL_SURFACELESS:-1}"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-${HOME:-/tmp}/Wayland}"

# Prefer the xkb tree bundled next to the executable, then the container's
# xkeyboard-config.  Do not override an explicit XKB_CONFIG_ROOT.
if [ "${ANLAND_KEEP_XKB_ENV:-0}" != 1 ] && [ -z "${XKB_CONFIG_ROOT:-}" ]; then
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

# Convenience: if the caller requests WLR_RENDERER=vulkan with the default
# ./labwc, use the Vulkan-enabled binary when it ships next to this script.
if [ "${WLR_RENDERER:-}" = "vulkan" ] && [ "${1:-}" = "./labwc" ]; then
    if [ -x "$self_dir/labwc-vulkan" ]; then
        shift
        set -- "$self_dir/labwc-vulkan" "$@"
    else
        echo "anland-env: WLR_RENDERER=vulkan requested but labwc-vulkan is missing; using auto" >&2
        unset WLR_RENDERER
    fi
fi

exec "$@"
