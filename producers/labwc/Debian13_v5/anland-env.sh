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
mkdir -p "$XDG_RUNTIME_DIR"
exec "$@"
