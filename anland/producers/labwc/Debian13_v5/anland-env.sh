#!/bin/bash
# Anland session environment for labwc.
#
# Installed as /usr/bin/anland-env by the Anland labwc package.  This is the
# deployment contract of the Anland container: the Android consumer owns the
# display socket, the GPU is exposed through the kgsl/Turnip Mesa stack, and
# the compositor renders through EGL without a DRM master.
export QT_QPA_PLATFORM=wayland
export ANLAND_SOCKET=/run/display.sock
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
export XDG_RUNTIME_DIR="$HOME/Wayland"

# Android containers may inherit an XKB_CONFIG_ROOT pointing at Android's
# read-only xkb tree, which makes xkbcommon fail to build the keymap
# ("failed to create xkb keymap for layout ''").  Pin the container's own
# xkeyboard-config unless the deployment explicitly wants the inherited value.
if [ "${ANLAND_KEEP_XKB_ENV:-0}" != 1 ]; then
    export XKB_CONFIG_ROOT=/usr/share/X11/xkb
    unset XKB_CONFIG_EXTRA_PATH
fi
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR" 2>/dev/null || true
exec "$@"
