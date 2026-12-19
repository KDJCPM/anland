#!/bin/bash
# Start PipeWire/WirePlumber helpers (when available) and launch labwc from the
# portable Anland prefix.  Mirrors the container images' startlabwc-anland
# helper; audio/camera services are best-effort and never block the session.
set -uo pipefail

case "${1:-start}" in
--help|-h)
	sed -n '2,8p' "$0"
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
export PATH="$PREFIX_DIR/bin:$PREFIX_DIR/usr/bin:${PATH:-/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin}"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-$PREFIX_DIR/Wayland}"
export XDG_DATA_DIRS="${XDG_DATA_DIRS:-$PREFIX_DIR/usr/share:/usr/local/share:/usr/share}"
export XDG_CONFIG_DIRS="${XDG_CONFIG_DIRS:-$PREFIX_DIR/etc/xdg:/etc/xdg}"
export PIPEWIRE_CONFIG_DIR="${PIPEWIRE_CONFIG_DIR:-$PREFIX_DIR/usr/share/pipewire}"
export PIPEWIRE_MODULE_DIR="${PIPEWIRE_MODULE_DIR:-$PREFIX_DIR/usr/lib/pipewire-0.3}"
export SPA_PLUGIN_DIR="${SPA_PLUGIN_DIR:-$PREFIX_DIR/usr/lib/spa-0.2}"
export WIREPLUMBER_CONFIG_DIR="${WIREPLUMBER_CONFIG_DIR:-$PREFIX_DIR/usr/share/wireplumber}"
export WIREPLUMBER_MODULE_DIR="${WIREPLUMBER_MODULE_DIR:-$PREFIX_DIR/usr/lib/wireplumber-0.5}"
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR" 2>/dev/null || true

start_dbus() {
	local conf info address
	command -v dbus-daemon >/dev/null 2>&1 || return 0
	[ -n "${DBUS_SESSION_BUS_ADDRESS:-}" ] && return 0
	conf="$PREFIX_DIR/usr/share/dbus-1/session.conf"
	[ -r "$conf" ] || return 0
	info="$(dbus-daemon --config-file="$conf" --fork --print-address=1 --print-pid=1 \
		2>"$XDG_RUNTIME_DIR/anland-dbus.log")" || return 0
	address="$(printf '%s\n' "$info" | sed -n '1p')"
	[ -n "$address" ] || return 0
	export DBUS_SESSION_BUS_ADDRESS="$address"
}

start_service() {
	local name="$1"
	command -v "$name" >/dev/null 2>&1 || return 0
	pgrep -x "$name" >/dev/null 2>&1 && return 0
	"$name" >"$XDG_RUNTIME_DIR/anland-$name.log" 2>&1 &
	sleep 0.3
}

wait_socket() {
	local socket="$1" attempt
	for ((attempt = 0; attempt < 40; attempt++)); do
		[ -S "$socket" ] && return 0
		sleep 0.25
	done
	return 1
}

# A private session bus lets WirePlumber and desktop services start when the
# surrounding environment did not provide one.
start_dbus
# PipeWire first, then WirePlumber and the PulseAudio compatibility daemon.
# Wait for the PipeWire socket so pipewire-pulse does not race the core daemon
# and try to create a second (conflicting) pipewire-0 instance.
start_service pipewire
wait_socket "$XDG_RUNTIME_DIR/pipewire-0" || true
start_service wireplumber
start_service pipewire-pulse

exec "$PREFIX_DIR/bin/labwc" "$@"
