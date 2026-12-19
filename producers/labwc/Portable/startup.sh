#!/bin/bash
# Foreground labwc session for the portable Anland prefix.
#
# Installed as $PREFIX/usr/bin/labwc (reachable through $PREFIX/bin/labwc).
# It resolves the bundle root from its own path, keeps every runtime lookup
# under $PREFIX and runs the private labwc build with the bundled Debian 13
# dynamic loader, so the prefix can be relocated without relying on the host
# glibc.  The command name stays "labwc".
set -uo pipefail

case "${1:-start}" in
--help|-h)
	sed -n '2,9p' "$0"
	exit 0
	;;
esac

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

PREFIX_DIR="${PREFIX%/}"
ENV_SCRIPT="${LABWC_ANLAND_ENV:-$PREFIX_DIR/bin/anland-env}"
BIN="${LABWC_ANLAND_BIN:-$PREFIX_DIR/usr/bin/labwc.bin}"
LOADER="$PREFIX_DIR/lib/ld-linux-aarch64.so.1"

die() { printf 'labwc: %s\n' "$*" >&2; exit 1; }

case "${1:-start}" in
--check)
	[ -x "$BIN" ] || die "private build unavailable: $BIN"
	[ -x "$ENV_SCRIPT" ] || die "environment wrapper unavailable: $ENV_SCRIPT"
	[ -x "$LOADER" ] || die "bundled Debian 13 loader unavailable: $LOADER"
	[ -S "${ANLAND_SOCKET:-/run/display.sock}" ] ||
		die 'Anland socket unavailable (ANLAND_SOCKET)'
	[ -r "${ANLAND_DRM_DEVICE:-/dev/dri/renderD128}" ] ||
		die 'DRM render node unavailable (ANLAND_DRM_DEVICE)'
	printf 'LABWC_ANLAND_PREFLIGHT_OK (filesystem checks only, not a handshake)\n'
	exit 0
	;;
esac

[ -x "$BIN" ] || die "private build unavailable: $BIN"
[ -x "$ENV_SCRIPT" ] || die "environment wrapper unavailable: $ENV_SCRIPT"
[ -x "$LOADER" ] || die "bundled Debian 13 loader unavailable: $LOADER"

# Keep executables, libraries, data, XKB and Vulkan/EGL drivers inside the
# prefix even when the prefix is not the chroot root.
export PATH="$PREFIX_DIR/bin:$PREFIX_DIR/usr/bin:${PATH:-/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin}"
export XDG_DATA_DIRS="$PREFIX_DIR/usr/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
export XDG_CONFIG_DIRS="$PREFIX_DIR/etc/xdg:${XDG_CONFIG_DIRS:-/etc/xdg}"
export XKB_CONFIG_ROOT="${XKB_CONFIG_ROOT:-$PREFIX_DIR/usr/share/X11/xkb}"
if [ -z "${VK_DRIVER_FILES:-}" ]; then
	for candidate in \
		"$PREFIX_DIR/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json" \
		"$PREFIX_DIR/usr/share/vulkan/icd.d/freedreno_icd.json"; do
		if [ -f "$candidate" ]; then
			VK_DRIVER_FILES="$candidate"
			break
		fi
	done
	export VK_DRIVER_FILES="${VK_DRIVER_FILES:-$PREFIX_DIR/usr/share/vulkan/icd.d/freedreno_icd.aarch64.json}"
fi
export __EGL_VENDOR_LIBRARY_DIRS="${__EGL_VENDOR_LIBRARY_DIRS:-$PREFIX_DIR/usr/share/glvnd/egl_vendor.d}"
export LIBGL_DRIVERS_PATH="${LIBGL_DRIVERS_PATH:-$PREFIX_DIR/usr/lib/dri}"
export GBM_BACKENDS_PATH="${GBM_BACKENDS_PATH:-$PREFIX_DIR/usr/lib/gbm}"
export PIPEWIRE_MODULE_DIR="${PIPEWIRE_MODULE_DIR:-$PREFIX_DIR/usr/lib/pipewire-0.3}"
export SPA_PLUGIN_DIR="${SPA_PLUGIN_DIR:-$PREFIX_DIR/usr/lib/spa-0.2}"
export PIPEWIRE_CONFIG_DIR="${PIPEWIRE_CONFIG_DIR:-$PREFIX_DIR/usr/share/pipewire}"
export WIREPLUMBER_CONFIG_DIR="${WIREPLUMBER_CONFIG_DIR:-$PREFIX_DIR/usr/share/wireplumber}"
export WIREPLUMBER_MODULE_DIR="${WIREPLUMBER_MODULE_DIR:-$PREFIX_DIR/usr/lib/wireplumber-0.5}"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-$PREFIX_DIR/Wayland}"
mkdir -p "$XDG_RUNTIME_DIR"

# Fontconfig configs contain absolute /usr/share/fonts paths.  When running
# from a relocated prefix, generate a small config that points at the bundle.
if [ -n "$PREFIX_DIR" ] && [ -d "$PREFIX_DIR/etc/fonts/conf.d" ] && [ -z "${FONTCONFIG_FILE:-}" ]; then
	fc_conf="$XDG_RUNTIME_DIR/anland-fonts.conf"
	if [ ! -f "$fc_conf" ]; then
		cat > "$fc_conf" <<FC
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <dir>$PREFIX_DIR/usr/share/fonts</dir>
  <dir prefix="xdg">fonts</dir>
  <cachedir>$PREFIX_DIR/var/cache/fontconfig</cachedir>
  <cachedir prefix="xdg">fontconfig</cachedir>
  <include ignore_missing="yes">$PREFIX_DIR/etc/fonts/conf.d</include>
</fontconfig>
FC
	fi
	export FONTCONFIG_FILE="$fc_conf"
fi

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
# anland-env applies the Anland environment and execs the command.  Invoking
# the bundled loader explicitly guarantees Debian 13's dynamic linker even
# when the prefix is relocated; all libraries are found via $ORIGIN RUNPATHs.
# Pass the bundle library path to the loader only (not via exported
# LD_LIBRARY_PATH): host shells/interpreter scripts used by the launchers must
# never load the bundle's glibc.  This also lets unpatched GResource modules
# resolve their DT_NEEDED libraries in relocated mode.
exec "$ENV_SCRIPT" "$LOADER" --library-path \
	"$PREFIX_DIR/usr/lib:$PREFIX_DIR/usr/lib/aarch64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	"$BIN" "$@"
