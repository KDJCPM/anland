#!/bin/bash
# Foreground labwc session on an Anland Android surface.
#
# Installed as /usr/bin/labwc by the Anland labwc package.  It never stops
# another compositor or changes system services; it only prepares the
# environment contract (see anland-env) and starts the private labwc build.
# The command name stays "labwc" so existing sessions and scripts keep working.
set -uo pipefail

self="${BASH_SOURCE[0]}"
case "$self" in
*/*) ;;
*) self="$(command -v -- "$self" 2>/dev/null || printf '%s' "$self")" ;;
esac
dir="${self%/*}"
[ "$dir" = "$self" ] && dir=.
real_dir="$(CDPATH= cd -P -- "$dir" 2>/dev/null && pwd -P)" || real_dir="$dir"
case "$real_dir" in
*/usr/bin|*/usr/sbin|*/usr/libexec)
	PREFIX="$(cd "$real_dir/../.." && pwd)"
	;;
*/bin)
	PREFIX="$(cd "$real_dir/.." && pwd)"
	;;
*)
	PREFIX="$(cd "$real_dir/../.." && pwd)"
	;;
esac

ROOTFS="${PREFIX%/}"
PRIVATE="${LABWC_ANLAND_PREFIX:-$ROOTFS/usr/lib/labwc}"
ENV_SCRIPT="${LABWC_ANLAND_ENV:-$ROOTFS/bin/anland-env}"
PRIVATE_LIB="$PRIVATE/lib"

die() { printf 'labwc: %s\n' "$*" >&2; exit 1; }

case "${1:-start}" in
	--help|-h)
		sed -n '2,8p' "$0"
		exit 0
		;;
	--check)
		[ -x "$PRIVATE/bin/labwc" ] || die "build output unavailable: $PRIVATE"
		[ -x "$ENV_SCRIPT" ] || die "environment wrapper unavailable: $ENV_SCRIPT"
		[ -S "${ANLAND_SOCKET:-/run/display.sock}" ] ||
			die 'Anland socket unavailable (ANLAND_SOCKET)'
		[ -r "${ANLAND_DRM_DEVICE:-/dev/dri/renderD128}" ] ||
			die 'DRM render node unavailable (ANLAND_DRM_DEVICE)'
		printf 'LABWC_ANLAND_PREFLIGHT_OK (filesystem checks only, not a handshake)\n'
		exit 0
		;;
esac

[ -x "$PRIVATE/bin/labwc" ] || die "build output unavailable: $PRIVATE"
[ -x "$ENV_SCRIPT" ] || die "environment wrapper unavailable: $ENV_SCRIPT"

# The private runtime stays out of the inherited environment; the binary carries
# its own RUNPATH.  Keep the fallback for unusual loader configurations.
export LD_LIBRARY_PATH="$PRIVATE_LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# The consumer may come up slightly after the session launcher; the backend
# itself reconnects, so a missing socket is not fatal, only reported.
for ((attempt = 0; attempt < 20; attempt++)); do
	[ -S "${ANLAND_SOCKET:-/run/display.sock}" ] && break
	sleep 0.25
done
[ -S "${ANLAND_SOCKET:-/run/display.sock}" ] ||
	printf 'labwc: warning: %s not present yet, the backend will retry\n' \
		"${ANLAND_SOCKET:-/run/display.sock}" >&2

unset DISPLAY WAYLAND_DISPLAY
# anland-env applies the container/Anland environment (including the default
# XDG_RUNTIME_DIR=$PREFIX/Wayland and XKB_CONFIG_ROOT=$PREFIX/usr/share/X11/xkb)
# and execs the command.
exec "$ENV_SCRIPT" "$PRIVATE/bin/labwc" "$@"
