#!/bin/bash
# Termux-native (aarch64, bionic) recipe for Lws with the Anland backend.
#
# Runs inside a Termux environment, for example
# `termux/termux-docker:aarch64`.  It builds Lws using the vendored Wayland,
# libdrm and libffi trees plus the Anland producer core, then packages
# lws-anland_<version>_aarch64.deb under $PREFIX.
#
# Usage:
#   [ANLAND_WITH_DEPS=1] [WORKDIR=...] [ARTIFACTS_DIR=...] [JOBS=4] bash build.sh
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TREE="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
PREFIX="${PREFIX:-/data/data/com.termux/files/usr}"
WORKDIR="${WORKDIR:-$HOME/lws-termux-build}"
ARTIFACTS_DIR="${ARTIFACTS_DIR:-$SCRIPT_DIR/artifacts}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
LWS_COMMIT="${LWS_COMMIT:-172f33e09a633e5d9bc2838361edad2fa0ec301e}"
VERSION_SUFFIX="+anland1"
DEB=
LWS_VERSION=

log() { printf '\n==> %s\n' "$*" >&2; }
die() { printf 'lws-termux-build: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }
retry() {
	local attempt
	for attempt in 1 2 3; do
		"$@" && return 0
		[ "$attempt" -eq 3 ] || { log "retrying in 15s: $*"; sleep 15; }
	done
	return 1
}

assert_termux() {
	[ "$(uname -m)" = aarch64 ] || die "requires aarch64 (got $(uname -m))"
	[ -d "$PREFIX" ] || die "Termux PREFIX not found: $PREFIX"
	[ -x "$PREFIX/bin/pkg" ] || die "pkg not found under $PREFIX/bin"
}

install_deps() {
	# Termux images do not ship a usable compiler/meson/wayland-scanner pair;
	# install the build dependencies unconditionally (same as the labwc Termux
	# recipe).  ANLAND_WITH_DEPS is accepted for symmetry with Debian.
	log 'Install Termux build dependencies'
	export DEBIAN_FRONTEND=noninteractive
	# termux-docker picks a random mirror on first use; pin the official CDN.
	run mkdir -p "$PREFIX/etc/apt"
	printf 'deb https://packages-cf.termux.dev/apt/termux-main stable main\n' \
		> "$PREFIX/etc/apt/sources.list"
	retry pkg update -y >/dev/null 2>&1 || true
	retry pkg install -y x11-repo || die 'failed: pkg install x11-repo'
	retry pkg update -y >/dev/null 2>&1 || true
	retry pkg install -y \
		build-essential make ninja pkg-config python python-pip \
		git curl tar xz-utils patch unzip binutils file ca-certificates \
		libwayland libwayland-cross-scanner termux-exec \
		|| die 'failed: pkg install build dependencies'
	# Termux does not package meson; install the pure-Python build tool from
	# PyPI into $PREFIX (no system Python is touched).
	retry python -m pip install --no-cache-dir 'meson>=1.3,<2' \
		|| die 'failed: pip install meson'
	run meson --version
	run ninja --version
}

# ---------------------------------------------------------------- sources ----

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
	done < "$TREE/sources.conf"
}

fetch_lws_source() {
	local name=lws archive tree
	if [ -n "${LWS_SOURCE_TARBALL:-}" ]; then
		archive="$LWS_SOURCE_TARBALL"
		[ -f "$archive" ] || die "LWS_SOURCE_TARBALL not found: $archive"
	else
		archive="$WORKDIR/downloads/${tar_url[$name]##*/}"
		run mkdir -p "$WORKDIR/downloads" "$WORKDIR/src"
		if [ ! -f "$archive" ]; then
			run curl -fL --retry 4 --retry-delay 3 -o "$archive.part" "${tar_url[$name]}"
			printf '%s  %s\n' "${tar_sha[$name]}" "$archive.part" |
				sha256sum -c --status - || die "checksum: $name"
			run mv "$archive.part" "$archive"
		fi
		printf '%s  %s\n' "${tar_sha[$name]}" "$archive" |
			sha256sum -c --status - || die "checksum: $name"
	fi
	tree="$WORKDIR/src/lws"
	run rm -rf "$tree"
	run mkdir -p "$tree"
	run tar -xzf "$archive" -C "$tree" --strip-components=1
	LWS_VERSION=$(sed -n 's/^#define LWS_VERSION "\(.*\)"/\1/p' "$tree/src/lws.h") ||
		die 'cannot read LWS_VERSION'
	[ -n "$LWS_VERSION" ] || die 'empty LWS_VERSION'
	printf '%s\n' "$tree"
}

apply_patch() {
	local tree="$1" patch_file="$2"
	log "Apply ${patch_file#"$TREE"/}"
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$tree" -i "$patch_file"
}

prepare_source() {
	local tree="$1"
	apply_patch "$tree" "$TREE/lws.patch"
	log 'Copy Anland backend and producer core into Lws'
	run mkdir -p "$tree/src/anland"
	run cp "$TREE/anland_backend/anland_backend.c" "$tree/src/anland_backend.c"
	run cp "$ROOT/libdisplay_producer/display_producer.c" \
		"$ROOT/libdisplay_producer/display_producer.h" \
		"$ROOT/common/protocol.h" \
		"$ROOT/common/socket_utils.c" \
		"$ROOT/common/socket_utils.h" "$tree/src/anland/"
}

build_lws() {
	local tree="$1"
	log "Build Lws $LWS_VERSION (Termux bionic arm64, Anland backend)"
	# Autoconf scripts (libffi's configure/config.status) carry a /bin/sh
	# shebang that does not exist on Android/Termux.  Termux's termux-exec
	# LD_PRELOAD rewrites those execs to $PREFIX/bin/sh; enable it explicitly
	# for the build because termux-docker does not preload it.
	if [ -f "$PREFIX/lib/libtermux-exec.so" ]; then
		export LD_PRELOAD="$PREFIX/lib/libtermux-exec.so${LD_PRELOAD:+:$LD_PRELOAD}"
	fi
	run rm -rf "$tree/build" "$tree/dist" "$tree/output"
	# Termux clang already targets aarch64-linux-android; GNU binutils is enough
	# for ar/ranlib/strip.  This overrides the NDK paths baked into the Makefile.
	# Make output goes to stderr so `lws_tar=$(build_lws ...)` captures only the
	# resulting archive path.
	run make -C "$tree" -j"$JOBS" android \
		ANDROID_CC=clang ANDROID_AR=ar ANDROID_RANLIB=ranlib \
		ANDROID_STRIP=strip WAYLAND_SCANNER=wayland-scanner >&2
	local tar="$tree/dist/lws-v${LWS_VERSION}-android10-arm64.tar.gz"
	[ -s "$tar" ] || die "Lws package not produced: $tar"
	printf '%s\n' "$tar"
}

# ------------------------------------------------------------- packaging -----

package_deb() {
	local lws_tar="$1" stage extract deb version termux_root
	local private file marker
	version="${LWS_VERSION}${VERSION_SUFFIX}"
	deb="$ARTIFACTS_DIR/lws-anland_${version}_aarch64.deb"
	DEB="$deb"
	stage=$(mktemp -d "$WORKDIR/package.XXXXXX") || die 'cannot create stage'
	extract=$(mktemp -d "$WORKDIR/extract.XXXXXX") || die 'cannot create extract dir'
	termux_root="$stage$PREFIX"
	private="$termux_root/lib/lws-anland"
	log "Package lws-anland $version"
	run mkdir -p "$ARTIFACTS_DIR" "$private/bin" "$private/lib" \
		"$termux_root/bin" "$termux_root/share/wayland-sessions" \
		"$termux_root/share/doc/lws-anland" "$stage/DEBIAN"
	run tar -xzf "$lws_tar" -C "$extract"
	local pkgdir
	pkgdir=$(find "$extract" -maxdepth 3 -type f -name lws -path '*/bin/lws' -printf '%h\n' | head -n 1)
	[ -n "$pkgdir" ] || die 'cannot find lws/bin/lws in the Lws package'
	run install -m755 "$pkgdir/lws" "$private/bin/lws"
	run cp -a "$pkgdir/../lib/." "$private/lib/"
	run install -m755 "$SCRIPT_DIR/lws-anland" "$termux_root/bin/lws-anland"
	run install -m755 "$SCRIPT_DIR/startlws-anland" "$termux_root/bin/startlws-anland"
	run install -m644 "$SCRIPT_DIR/lws-anland.desktop" \
		"$termux_root/share/wayland-sessions/lws-anland.desktop"

	{
		echo 'lws-anland bundles the following upstream components:'
		echo
		for f in "$WORKDIR/src/lws/LICENSE" "$ROOT/LICENSE"; do
			[ -f "$f" ] || continue
			printf '\n===== %s =====\n\n' "$f"
			cat "$f"
		done
	} > "$termux_root/share/doc/lws-anland/copyright"

	while IFS= read -r -d '' file; do
		[[ $(head -c4 "$file" 2>/dev/null) == $'\x7fELF' ]] || continue
		strip --strip-unneeded "$file" 2>/dev/null || true
	done < <(find "$private" -type f -print0)

	cat > "$stage/DEBIAN/control" <<CONTROL
Package: lws-anland
Version: $version
Architecture: aarch64
Section: x11
Priority: optional
Maintainer: Anland <build@localhost>
Depends: bash, xkeyboard-config
Description: Lws Wayland compositor with the Anland display backend (Termux native)
 Lws is a small pure-C Wayland compositor with an Anland display producer
 backend.  The desktop is composed on a CPU canvas, copied into the
 consumer-owned dmabufs over the Anland daemon socket and presented by the
 Anland Android app; consumer keyboard, pointer, touch and clipboard events are
 forwarded to Wayland clients.  This package installs "lws-anland" and
 "startlws-anland" with private bionic runtime libraries under
 \$PREFIX/lib/lws-anland.
CONTROL
	run find "$stage" -type d -exec chmod 755 {} +
	run find "$stage" -type f -exec chmod 644 {} +
	run chmod 755 "$private/bin/lws" "$termux_root/bin/lws-anland" \
		"$termux_root/bin/startlws-anland"
	marker=$(mktemp "$WORKDIR/.package-start.XXXXXX") || die 'cannot create marker'
	run dpkg-deb --root-owner-group -Zxz --build "$stage" "$deb"
	[[ -s $deb && $deb -nt $marker ]] || die 'package not produced'
	[[ $(dpkg-deb -f "$deb" Package) == lws-anland ]] || die 'wrong package name'
	[[ $(dpkg-deb -f "$deb" Version) == "$version" ]] || die 'wrong package version'
	run rm -f -- "$marker"
	run rm -rf "$stage" "$extract"
}

write_build_info() {
	local info="$ARTIFACTS_DIR/.anland-lws-build-info"
	cat > "$info" <<INFO
target=termux
package=${DEB##*/}
package_name=lws-anland
version=${LWS_VERSION}${VERSION_SUFFIX}
lws_version=$LWS_VERSION
lws_commit=$LWS_COMMIT
lws_asset=lws-v${LWS_VERSION}-android10-arm64.tar.gz
architecture=aarch64
backend=anland
display=consumer-dmabuf-cpu-copy
anland_commit=${ANLAND_COMMIT:-$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || printf 'unknown')}
built_at=$(date -u +'%Y-%m-%dT%H:%M:%SZ')
INFO
}

validate_package() {
	local deb="$1" root tmp log_file
	root=$(mktemp -d "$WORKDIR/validate.XXXXXX") || die 'cannot create validation dir'
	tmp=$(mktemp -d "$WORKDIR/runtime.XXXXXX") || die 'cannot create runtime dir'
	log 'Validate Termux package'
	run dpkg-deb --contents "$deb" >/dev/null
	run dpkg-deb -x "$deb" "$root"
	for path in "data/data/com.termux/files/usr/bin/lws-anland" \
		"data/data/com.termux/files/usr/bin/startlws-anland" \
		"data/data/com.termux/files/usr/lib/lws-anland/bin/lws" \
		"data/data/com.termux/files/usr/lib/lws-anland/lib/liblws.so" \
		"data/data/com.termux/files/usr/share/wayland-sessions/lws-anland.desktop" \
		"data/data/com.termux/files/usr/share/doc/lws-anland/copyright"; do
		[ -e "$root/$path" ] || die "package lacks /$path"
	done
	if command -v dpkg >/dev/null 2>&1; then
		dpkg -i --force-depends "$deb" >/dev/null 2>&1 || true
		run env -u LD_LIBRARY_PATH lws-anland --version > "$tmp/version.log" 2>&1 ||
			{ cat "$tmp/version.log" >&2; die 'lws-anland --version failed'; }
		run env -u LD_LIBRARY_PATH lws-anland --help > "$tmp/help.log" 2>&1 ||
			{ cat "$tmp/help.log" >&2; die 'lws-anland --help failed'; }
		run env -u LD_LIBRARY_PATH startlws-anland --help > "$tmp/start.log" 2>&1 ||
			{ cat "$tmp/start.log" >&2; die 'startlws-anland --help failed'; }
		run chmod 700 "$tmp"
		env -u LD_LIBRARY_PATH XDG_RUNTIME_DIR="$tmp" \
			lws-anland --no-output --exit-after 1 --socket lws-check \
			> "$tmp/headless.log" 2>&1 ||
			{ cat "$tmp/headless.log" >&2; die 'installed headless smoke failed'; }
	else
		run env -u LD_LIBRARY_PATH LD_LIBRARY_PATH="$root$PREFIX/lib/lws-anland/lib" \
			"$root$PREFIX/lib/lws-anland/bin/lws" --version > "$tmp/version.log" 2>&1 ||
			{ cat "$tmp/version.log" >&2; die 'private binary --version failed'; }
	fi
	grep -q '^Lws ' "$tmp/version.log" || die 'unexpected --version output'
	grep -q -- '--backend NAME' "$tmp/help.log" || die '--help output incomplete'
	grep -q '^Lws .* headless ' "$tmp/headless.log" ||
		{ cat "$tmp/headless.log" >&2; die 'headless startup banner missing'; }
	run rm -rf "$root" "$tmp"
}

main() {
	assert_termux
	run mkdir -p "$WORKDIR" "$ARTIFACTS_DIR"
	load_sources
	install_deps
	local tree lws_tar
	tree=$(fetch_lws_source) || die 'cannot prepare Lws source'
	LWS_VERSION=$(sed -n 's/^#define LWS_VERSION "\(.*\)"/\1/p' "$tree/src/lws.h") ||
		die 'cannot read LWS_VERSION'
	[ -n "$LWS_VERSION" ] || die 'empty LWS_VERSION'
	prepare_source "$tree"
	lws_tar=$(build_lws "$tree") || die 'cannot build Lws'
	package_deb "$lws_tar"
	write_build_info
	validate_package "$DEB"
	log "Done. Termux package: $DEB"
	(cd "$ARTIFACTS_DIR" && sha256sum "${DEB##*/}")
}

main "$@"
