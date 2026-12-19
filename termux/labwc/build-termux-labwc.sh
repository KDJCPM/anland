#!/usr/bin/env bash
# Build the Termux-native labwc Anland package (aarch64, bionic).
#
# Runs inside a Termux aarch64 environment (for example
# `termux/termux-docker:aarch64`).  It builds:
#   * libdisplay_producer from anland/libdisplay_producer (PipeWire audio/camera)
#   * wlroots 0.18.2 with the Anland external-swapchain patch plus Termux
#     Android/surfaceless-EGL adaptations
#   * labwc 0.8.3 with the Anland backend and Termux defaults
# and packages the result as labwc-anland_<version>_aarch64.deb.
#
# Usage: [WORKDIR=...] [ARTIFACTS_DIR=...] [JOBS=...] bash build-termux-labwc.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
ANLAND="$ROOT/anland"
PREFIX="${PREFIX:-/data/data/com.termux/files/usr}"
WORKDIR="${WORKDIR:-/tmp/labwc-termux-build}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
ARTIFACTS_DIR="${ARTIFACTS_DIR:-$ROOT/out}"
VERSION="0.8.3+anland5"
LABWC_VERSION="0.8.3"

WLROOTS_VERSION="0.18.2"
WLROOTS_URL="https://gitlab.freedesktop.org/wlroots/wlroots/-/releases/0.18.2/downloads/wlroots-0.18.2.tar.gz"
WLROOTS_SHA="cf776c169169f279808d9eabc6583f484338dcd454c966a285ff178c88c105d4"
LABWC_URL="https://github.com/labwc/labwc/archive/refs/tags/0.8.3.tar.gz"
LABWC_SHA="746be2ff2d0c0c0b795c97fa24c7058f75586685c88a1194c243b6a846f938a5"

# Use the private prefix for both pkg-config lookup and runtime library paths.
# The header-only libinput shim comes first so labwc's configure step finds
# libinput (its calls are compiled out by labwc-termux.patch).
export PKG_CONFIG_PATH="$SCRIPT_DIR/libinput-shim:$WORKDIR/prefix/lib/pkgconfig:$WORKDIR/prefix/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

log() { printf '\n==> %s\n' "$*"; }
die() { printf 'labwc-termux-build: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }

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
	pkg update -y >/dev/null 2>&1 || true
	# Most Wayland/X11 dependencies live in the Termux x11 repository.
	run pkg install -y x11-repo
	pkg update -y >/dev/null 2>&1 || true
	run pkg install -y \
		build-essential cmake ninja pkg-config python-pip git curl tar xz-utils \
		patch unzip binutils \
		libwayland libwayland-protocols libwayland-cross-scanner \
		libxkbcommon xkeyboard-config \
		libdrm libpixman \
		libxcb xcb-util-wm xcb-util-renderutil \
		libglvnd libglvnd-dev mesa mesa-dev \
		libxml2 pango libcairo glib libpng \
		pipewire xwayland libandroid-shmem
	if ! command -v meson >/dev/null 2>&1; then
		run python -m pip install --no-cache-dir --quiet meson
	fi
	run meson --version
}

fetch_source() {
	local name="$1" url="$2" sha="$3" archive="$WORKDIR/downloads/$4"
	local dest="$WORKDIR/src/$name"
	run mkdir -p "$WORKDIR/downloads" "$WORKDIR/src"
	if [ ! -f "$archive" ]; then
		run curl -fL --retry 3 -o "$archive.part" "$url"
		printf '%s  %s\n' "$sha" "$archive.part" | sha256sum -c --status - ||
			die "checksum mismatch for $name"
		run mv "$archive.part" "$archive"
	fi
	printf '%s  %s\n' "$sha" "$archive" | sha256sum -c --status - ||
		die "checksum mismatch for $name"
	run rm -rf "$dest"
	run mkdir -p "$dest"
	run tar -xf "$archive" -C "$dest" --strip-components=1
}

apply_patch() {
	local tree="$1" patch_file="$2"
	log "Apply $(basename "$patch_file")"
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$tree" -i "$patch_file"
}

build_producer() {
	log 'Build libdisplay_producer (PipeWire audio/camera)'
	run cmake -S "$ANLAND" -B "$WORKDIR/build/display_producer" -G Ninja \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$WORKDIR/prefix" \
		-DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_INSTALL_INCLUDEDIR=include \
		-DBUILD_TESTING=OFF
	run cmake --build "$WORKDIR/build/display_producer" --target display_producer \
		--parallel "$JOBS"
	run cmake --install "$WORKDIR/build/display_producer/libdisplay_producer"
}

build_wlroots() {
	local tree="$WORKDIR/src/wlroots" build="$WORKDIR/build/wlroots"
	log 'Build wlroots 0.18.2 (Anland external swapchain + Termux surfaceless EGL)'
	apply_patch "$tree" "$ANLAND/producers/labwc/Debian13_v5/wlroots.patch"
	apply_patch "$tree" "$SCRIPT_DIR/wlroots-termux.patch"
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
	local tree="$WORKDIR/src/labwc" build="$WORKDIR/build/labwc"
	log 'Build labwc 0.8.3 (Anland backend, Termux defaults)'
	apply_patch "$tree" "$ANLAND/producers/labwc/Debian13_v5/labwc.patch"
	apply_patch "$tree" "$SCRIPT_DIR/labwc-termux.patch"
	run mkdir -p "$tree/src/anland_backend"
	run cp "$ANLAND/producers/labwc/anland_backend"/*.[ch] "$tree/src/anland_backend/"
	run rm -rf "$build"
	run meson setup "$build" "$tree" \
		--prefix="$WORKDIR/prefix" --libdir=lib --buildtype=release \
		--wrap-mode=nodownload \
		-Danland=enabled -Dxwayland=enabled -Dicon=disabled -Dsvg=disabled \
		-Dnls=disabled -Dman-pages=disabled -Dtest=disabled \
		-Dstatic_analyzer=disabled \
		-Dc_args='-DLABWC_TERMUX_ANLAND -DLABWC_TERMUX_NO_LIBINPUT -DLABWC_TERMUX_NO_DRM' \
		-Dc_link_args="-Wl,-rpath,$PREFIX/lib/labwc-anland/lib -Wl,--enable-new-dtags"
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
export LD_LIBRARY_PATH="$PREFIX/lib/labwc-anland/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$PREFIX/lib/labwc-anland/bin/labwc" "$@"
LAUNCHER
	run chmod 755 "$termux_root/bin/labwc-anland"

	cat > "$termux_root/share/wayland-sessions/labwc-anland.desktop" <<'DESKTOP'
[Desktop Entry]
Name=labwc (Anland)
Comment=labwc on an Anland Android surface
Exec=labwc-anland
Type=Application
DesktopNames=labwc
DESKTOP

	{
		echo 'labwc-anland bundles the following upstream components:'
		echo
		for f in "$ANLAND/LICENSE" "$WORKDIR/src/wlroots/LICENSE" "$WORKDIR/src/labwc/COPYING"; do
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
Depends: libwayland, libxkbcommon, libpixman, libdrm, libglvnd, mesa, libxml2, pango, libcairo, glib, libpng, libxcb, xcb-util-wm, xcb-util-renderutil, xwayland, pipewire, libandroid-support, xkeyboard-config
Description: labwc compositor with the Anland display backend (Termux native)
 labwc patched with the Anland v5 backend for Termux native sessions.  It
 renders into consumer-owned dmabufs through the Anland display daemon and
 bundles its matched private wlroots and libdisplay_producer libraries.
CONTROL
	run install -m644 "$termux_root/share/doc/labwc-anland/copyright" \
		"$termux_root/share/doc/labwc-anland/copyright"
	run find "$stage" -type d -exec chmod 755 {} +
	run find "$stage" -type f -exec chmod 644 {} +
	run chmod 755 "$termux_root/bin/labwc-anland" \
		"$termux_root/lib/labwc-anland/bin/labwc"
	run dpkg-deb --root-owner-group -Zxz --build "$stage" "$deb"
	[ -s "$deb" ] || die 'package not produced'

	# Validate inside Termux: install the package and run --version.
	if command -v dpkg >/dev/null 2>&1; then
		dpkg -i --force-depends "$deb" >/dev/null 2>&1 || true
		log 'Smoke test installed labwc-anland'
		run env -u LD_LIBRARY_PATH labwc-anland --version
		run env -u LD_LIBRARY_PATH labwc-anland --help
	fi
	(
		cd "$ARTIFACTS_DIR"
		sha256sum "$(basename "$deb")"
	) | tee "$ARTIFACTS_DIR/SHA256SUMS.termux-labwc"
}

main() {
	assert_termux
	run mkdir -p "$WORKDIR/src" "$WORKDIR/build" "$ARTIFACTS_DIR"
	install_deps
	log 'Fetch pinned sources'
	fetch_source wlroots "$WLROOTS_URL" "$WLROOTS_SHA" wlroots-0.18.2.tar.gz
	fetch_source labwc "$LABWC_URL" "$LABWC_SHA" labwc-0.8.3.tar.gz
	build_producer
	build_wlroots
	build_labwc
	package_termux_deb
	log "Done. Termux package: $ARTIFACTS_DIR/labwc-anland_${VERSION}_aarch64.deb"
}

main "$@"
