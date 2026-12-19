#!/usr/bin/env bash
# Termux-native (aarch64, bionic) recipe for labwc with the Anland backend.
#
# Runs inside a Termux worth of packages/aarch64 environment, for example
# `termux/termux-docker:aarch64`.  It builds:
#   * libdisplay_producer from this repository (PipeWire audio/camera)
#   * wlroots 0.18.2 with the Anland external-swapchain patch plus the Termux
#     Android/surfaceless-EGL adaptations in wlroots.patch
#   * labwc 0.8.3 with the Anland backend and Termux defaults from labwc.patch
# and packages the result as labwc-anland_<version>_aarch64.deb.
#
# The two patches named after this recipe are applied on top of the base
# Debian13_v5 patches (wlroots.patch + labwc.patch).  sources.conf pins the
# wlroots/labwc tarballs and checksums.
#
# Usage:
#   [WORKDIR=...] [ARTIFACTS_DIR=...] [JOBS=...] bash build.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TREE="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
PREFIX="${PREFIX:-/data/data/com.termux/files/usr}"
WORKDIR="${WORKDIR:-/tmp/labwc-termux-build}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
ARTIFACTS_DIR="${ARTIFACTS_DIR:-$SCRIPT_DIR/artifacts}"
LABWC_VERSION="0.8.3"
VERSION="${VERSION:-0.8.3+anland5}"

# Use the private prefix for both pkg-config lookup and runtime library paths.
# The header-only libinput shim comes first so labwc's configure step finds
# libinput (its calls are compiled out by labwc.patch).
export PKG_CONFIG_PATH="$SCRIPT_DIR/libinput-shim:$WORKDIR/prefix/lib/pkgconfig:$WORKDIR/prefix/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

log() { printf '\n==> %s\n' "$*"; }
die() { printf 'labwc-termux-build: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }
retry() {
	local attempt
	for attempt in 1 2 3; do
		if "$@"; then
			return 0
		fi
		if [ "$attempt" -eq 3 ]; then
			break
		fi
		log "command failed (attempt $attempt/3), retrying in 15s: $*"
		sleep 15
	done
	return 1
}

assert_termux() {
	case "$PREFIX" in
	/data/data/com.termux/files/usr) ;;
	*) die "This script must run in a Termux environment (PREFIX=$PREFIX)." ;;
	esac
	[ "$(uname -m)" = aarch64 ] || die "requires aarch64 (got $(uname -m))"
}

install_deps() {
	log 'Install Termux build dependencies'
	export DEBIAN_FRONTEND=noninteractive
	# termux-docker picks a random main mirror on first use; pin the official
	# CDN so CI does not fail on a rate-limited third-party mirror.
	run mkdir -p "$PREFIX/etc/apt"
	printf 'deb https://packages-cf.termux.dev/apt/termux-main stable main\n' \
		> "$PREFIX/etc/apt/sources.list"
	retry pkg update -y >/dev/null 2>&1 || true
	# Most Wayland/X11 dependencies live in the Termux x11 repository.
	retry pkg install -y x11-repo || die 'failed: pkg install x11-repo'
	retry pkg update -y >/dev/null 2>&1 || true
	retry pkg install -y \
		build-essential cmake ninja pkg-config python-pip git curl tar xz-utils \
		patch unzip binutils \
		libwayland libwayland-protocols libwayland-cross-scanner \
		libxkbcommon xkeyboard-config \
		libdrm libpixman \
		libxcb xcb-util-wm xcb-util-renderutil \
		libglvnd libglvnd-dev mesa mesa-dev \
		libxml2 pango libcairo glib libpng \
		pipewire xwayland libandroid-shmem || die 'failed: pkg install build dependencies'
	if ! command -v meson >/dev/null 2>&1; then
		run python -m pip install --no-cache-dir --quiet meson
	fi
	run meson --version
}

declare -a tar_names=()
declare -A tar_sha tar_url
load_sources() {
	local kind name pin url rest
	while read -r kind name pin url rest; do
		[ -n "$kind" ] && [ "${kind#\#}" = "$kind" ] || continue
		case "$kind" in
		tar)
			tar_names+=("$name")
			tar_sha[$name]=$pin
			tar_url[$name]=$url
			;;
		*) die "unknown source kind: $kind" ;;
		esac
	done < "$SCRIPT_DIR/sources.conf"
}

fetch_tar_source() {
	local name="$1" archive="$WORKDIR/downloads/${tar_url[$1]##*/}" tree
	run mkdir -p "$WORKDIR/downloads" "$WORKDIR/src"
	if [ ! -f "$archive" ]; then
		run curl -fL --retry 3 -o "$archive.part" "${tar_url[$name]}"
		printf '%s  %s\n' "${tar_sha[$name]}" "$archive.part" |
			sha256sum -c --status - || die "checksum: $name"
		run mv "$archive.part" "$archive"
	fi
	printf '%s  %s\n' "${tar_sha[$name]}" "$archive" |
		sha256sum -c --status - || die "checksum: $name"
	tree="$WORKDIR/src/$name"
	run rm -rf "$tree"
	run mkdir -p "$tree"
	case "$archive" in
	*.tar.bz2) run tar -xjf "$archive" -C "$tree" --strip-components=1 ;;
	*.tar.gz) run tar -xzf "$archive" -C "$tree" --strip-components=1 ;;
	*.tar.xz) run tar -xJf "$archive" -C "$tree" --strip-components=1 ;;
	*) die "unknown archive type: $archive" ;;
	esac
	printf '%s\n' "$tree"
}

apply_patch() {
	local tree="$1" patch_file="$2"
	log "Apply ${patch_file#"$TREE"/}"
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$tree" -i "$patch_file"
}

build_producer() {
	log 'Build libdisplay_producer (PipeWire audio/camera)'
	run cmake -S "$ROOT" -B "$WORKDIR/build/display_producer" -G Ninja \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$WORKDIR/prefix" \
		-DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_INSTALL_INCLUDEDIR=include \
		-DANLAND_BUILD_PRODUCER=ON \
		-DBUILD_TESTING=OFF
	run cmake --build "$WORKDIR/build/display_producer" --target display_producer \
		--parallel "$JOBS"
	run cmake --install "$WORKDIR/build/display_producer/libdisplay_producer"
}

build_wlroots() {
	local tree="$1" build="$WORKDIR/build/wlroots"
	log 'Build wlroots 0.18.2 (Anland external swapchain + Termux surfaceless EGL)'
	apply_patch "$tree" "$TREE/Debian13_v5/wlroots.patch"
	apply_patch "$tree" "$SCRIPT_DIR/wlroots.patch"
	run rm -rf "$build"
	run meson setup "$build" "$tree" \
		--prefix="$WORKDIR/prefix" --libdir=lib --buildtype=release \
		--default-library=shared --wrap-mode=nodownload \
		-Dbackends=x11 -Drenderers=gles2 -Dallocators=gbm \
		-Dsession=disabled -Dxwayland=enabled \
		-Dcolor-management=disabled -Dlibliftoff=disabled \
		-Dexamples=false -Dwerror=false -Dxcb-errors=disabled \
		-Dicon_directory="$PREFIX/share/icons"
	run meson compile -C "$build" -j "$JOBS"
	run meson install -C "$build" --no-rebuild
}

build_labwc() {
	local tree="$1" build="$WORKDIR/build/labwc"
	log 'Build labwc 0.8.3 (Anland backend, Termux defaults)'
	apply_patch "$tree" "$TREE/Debian13_v5/labwc.patch"
	apply_patch "$tree" "$SCRIPT_DIR/labwc.patch"
	run mkdir -p "$tree/src/anland_backend"
	run cp "$TREE/anland_backend"/*.[ch] "$tree/src/anland_backend/"
	run rm -rf "$build"
	run meson setup "$build" "$tree" \
		--prefix="$WORKDIR/prefix" --libdir=lib --buildtype=release \
		--wrap-mode=nodownload \
		-Danland=enabled -Dxwayland=enabled -Dicon=disabled -Dsvg=disabled \
		-Dnls=disabled -Dman-pages=disabled -Dtest=disabled \
		-Dstatic_analyzer=disabled \
		-Dc_args='-DLABWC_TERMUX_ANLAND -DLABWC_TERMUX_NO_LIBINPUT -DLABWC_TERMUX_NO_DRM' \
		-Dc_link_args="-Wl,-rpath,$PREFIX/lib/labwc-anland/lib -Wl,-rpath,$PREFIX/lib -Wl,--enable-new-dtags"
	run meson compile -C "$build" -j "$JOBS"
	run meson install -C "$build" --no-rebuild
}

package_termux_deb() {
	local stage="$WORKDIR/stage" termux_root deb file
	local vprefix="/data/data/com.termux/files/usr"
	log 'Package labwc-anland Termux package'
	deb="$ARTIFACTS_DIR/labwc-anland_${VERSION}_aarch64.deb"
	run mkdir -p "$ARTIFACTS_DIR"
	run rm -rf "$stage"
	termux_root="$stage$vprefix"
	run mkdir -p "$termux_root/bin" "$termux_root/lib/labwc-anland/bin" \
		"$termux_root/lib/labwc-anland/lib" "$termux_root/share/doc/labwc-anland" \
		"$termux_root/share/wayland-sessions" "$stage/DEBIAN"

	run install -m755 "$WORKDIR/prefix/bin/labwc" \
		"$termux_root/lib/labwc-anland/bin/labwc"
	run cp -a "$WORKDIR/prefix/lib/"*.so* "$termux_root/lib/labwc-anland/lib/"
	for file in "$termux_root/lib/labwc-anland/bin/labwc" \
		"$termux_root/lib/labwc-anland/lib/"*.so*; do
		[ -f "$file" ] || continue
		if command -v strip >/dev/null 2>&1; then
			strip --strip-unneeded "$file" 2>/dev/null || true
		fi
	done

	cat > "$termux_root/bin/labwc-anland" <<'LAUNCHER'
#!/data/data/com.termux/files/usr/bin/bash
# Termux-native labwc with the Anland display backend.
# Private runtime libraries live under $PREFIX/lib/labwc-anland/lib.
PREFIX=/data/data/com.termux/files/usr
export LD_LIBRARY_PATH="$PREFIX/lib/labwc-anland/lib:$PREFIX/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$PREFIX/lib/labwc-anland/bin/labwc" "$@"
LAUNCHER
	run chmod 755 "$termux_root/bin/labwc-anland"
	# Termux has no /usr/bin/env unless termux-exec is preloaded, so the
	# packaged helper uses the absolute Termux bash path.
	{
		printf '#!%s\n' "$PREFIX/bin/bash"
		tail -n +2 "$SCRIPT_DIR/startlabwc-anland.sh"
	} > "$termux_root/bin/startlabwc-anland"
	run chmod 755 "$termux_root/bin/startlabwc-anland"

	cat > "$termux_root/share/wayland-sessions/labwc-anland.desktop" <<'DESKTOP'
[Desktop Entry]
Name=labwc (Anland)
Comment=labwc on an Anland Android surface
Exec=startlabwc-anland
Type=Application
DesktopNames=labwc
DESKTOP

	{
		echo 'labwc-anland bundles the following upstream components:'
		echo
		for f in "$ROOT/LICENSE" "$WORKDIR/src/wlroots/LICENSE" "$WORKDIR/src/labwc/COPYING"; do
			[ -f "$f" ] || continue
			printf '\n===== %s =====\n\n' "$f"
			cat "$f"
		done
	} > "$termux_root/share/doc/labwc-anland/copyright"

	local size
	size=$(du -sk "$stage" | awk '{print $1}')
	cat > "$stage/DEBIAN/control" <<CONTROL
Package: labwc-anland
Version: $VERSION
Architecture: aarch64
Section: x11
Priority: optional
Maintainer: KDJCPM <KDJCPM@users.noreply.github.com>
Installed-Size: $size
Depends: bash, coreutils, procps, libwayland, libxkbcommon, libpixman, libdrm, libglvnd, mesa, libxml2, pango, libcairo, glib, libpng, libxcb, xcb-util-wm, xcb-util-renderutil, xwayland, pipewire, libandroid-support, xkeyboard-config
Description: labwc compositor with the Anland display backend (Termux native)
 labwc patched with the Anland v5 backend for Termux native sessions.  It
 renders into consumer-owned dmabufs through the Anland display daemon and
 bundles its matched private wlroots and libdisplay_producer libraries.
CONTROL
	run find "$stage" -type d -exec chmod 755 {} +
	run find "$stage" -type f -exec chmod 644 {} +
	run chmod 755 "$termux_root/bin/labwc-anland" \
		"$termux_root/bin/startlabwc-anland" \
		"$termux_root/lib/labwc-anland/bin/labwc"
	run dpkg-deb --root-owner-group -Zxz --build "$stage" "$deb"
	[ -s "$deb" ] || die 'package not produced'

	# Validate inside Termux: install the package and run the launchers.
	if command -v dpkg >/dev/null 2>&1; then
		dpkg -i --force-depends "$deb" >/dev/null 2>&1 || true
		log 'Smoke test installed labwc-anland'
		run env -u LD_LIBRARY_PATH labwc-anland --version
		run env -u LD_LIBRARY_PATH labwc-anland --help
		run env -u LD_LIBRARY_PATH startlabwc-anland --help
		run bash -n "$termux_root/bin/startlabwc-anland"
	fi
	(
		cd "$ARTIFACTS_DIR"
		sha256sum "$(basename "$deb")"
	) | tee "$ARTIFACTS_DIR/SHA256SUMS"
}

main() {
	[ $# -eq 0 ] || die 'use environment variables, not arguments'
	assert_termux
	run mkdir -p "$WORKDIR/src" "$WORKDIR/build" "$ARTIFACTS_DIR"
	load_sources
	install_deps
	log 'Fetch pinned sources'
	local wlroots_tree labwc_tree
	wlroots_tree=$(fetch_tar_source wlroots) || die 'fetch wlroots'
	labwc_tree=$(fetch_tar_source labwc) || die 'fetch labwc'
	build_producer
	build_wlroots "$wlroots_tree"
	build_labwc "$labwc_tree"
	package_termux_deb
	log "Done. Termux package: $ARTIFACTS_DIR/labwc-anland_${VERSION}_aarch64.deb"
}

main "$@"
