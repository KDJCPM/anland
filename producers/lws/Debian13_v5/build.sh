#!/bin/bash
# Debian 13 (trixie) arm64: build the Anland-enabled Lws compositor and package
# it as the native "lws" package (private build under /usr/lib/lws).
#
# Nothing is patched in place in the Anland repository: the Lws source tarball
# is pinned in ../sources.conf, lws.patch is applied to it, and the Anland
# producer core (display_producer.c + socket_utils.c) plus anland_backend.c are
# copied into the Lws tree.
#
# Usage:
#   [ANLAND_WITH_DEPS=1] [ANLAND_SMOKE=1] [WORKDIR=...] [ARTIFACTS_DIR=...] \
#   [JOBS=4] bash build.sh
#
# Environment:
#   LWS_SOURCE_TARBALL   use a local Lws source tarball instead of downloading
#   ANLAND_SMOKE=1       build/run the Anland fake-daemon/consumer smoke test
#   LWS_COMMIT           source commit recorded in build info (default pinned)
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TREE="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
WORKDIR="${WORKDIR:-${XDG_CACHE_HOME:-$HOME/.cache}/anland-lws-debian13}"
ARTIFACTS_DIR="${ARTIFACTS_DIR:-$SCRIPT_DIR/artifacts}"
PACKAGES="$ARTIFACTS_DIR"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
LWS_COMMIT="${LWS_COMMIT:-172f33e09a633e5d9bc2838361edad2fa0ec301e}"
VERSION_SUFFIX="+anland1"
DEB=
LWS_VERSION=
declare -a PACKAGE_FILES=()

log() { printf '\n==> %s\n' "$*" >&2; }
die() { printf 'lws-build: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }

preflight() {
	local ID VERSION_ID
	# shellcheck disable=SC1091
	source /etc/os-release || die 'cannot identify distribution'
	[[ $ID == debian && $VERSION_ID == 13 ]] || die 'requires Debian 13 (trixie) arm64'
	[ "$(dpkg --print-architecture)" = arm64 ] || \
		die "requires arm64 (got $(dpkg --print-architecture))"
	[[ $JOBS =~ ^[1-9][0-9]*$ ]] || die 'JOBS must be a positive integer'
}

build_deps=(
	build-essential gcc-aarch64-linux-gnu libc6-dev-arm64-cross
	libwayland-bin meson ninja-build pkg-config python3
	curl ca-certificates patch file binutils xz-utils dpkg-dev fakeroot
)

install_deps() {
	if [ "${ANLAND_WITH_DEPS:-0}" != 1 ]; then
		return 0
	fi
	log 'Install Debian build dependencies'
	export DEBIAN_FRONTEND=noninteractive
	run apt-get update
	run apt-get install -y --no-install-recommends "${build_deps[@]}"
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
	log "Build Lws $LWS_VERSION (linux arm64, Anland backend)"
	run rm -rf "$tree/build" "$tree/dist" "$tree/output"
	# Make output goes to stderr so `lws_tar=$(build_lws ...)` captures only the
	# resulting archive path.
	run make -C "$tree" -j"$JOBS" linux >&2
	local tar="$tree/dist/lws-v${LWS_VERSION}-linux-arm64.tar.gz"
	[ -s "$tar" ] || die "Lws package not produced: $tar"
	printf '%s\n' "$tar"
}

# ------------------------------------------------------------- packaging -----

package_deb() {
	local tree="$1" lws_tar="$2" stage extract deb package_version
	local private file marker depends
	package_version="${LWS_VERSION}${VERSION_SUFFIX}"
	deb="$PACKAGES/lws_${package_version}_arm64.deb"
	DEB="$deb"
	stage=$(mktemp -d "$WORKDIR/package.XXXXXX") || die 'cannot create stage'
	extract=$(mktemp -d "$WORKDIR/extract.XXXXXX") || die 'cannot create extract dir'
	private="$stage/usr/lib/lws"
	log "Package lws $package_version"
	run mkdir -p "$PACKAGES" "$private/bin" "$private/lib" \
		"$stage/usr/bin" "$stage/usr/share/wayland-sessions" \
		"$stage/usr/share/doc/lws-anland" "$stage/DEBIAN"
	run tar -xzf "$lws_tar" -C "$extract"
	local pkgdir
	pkgdir=$(find "$extract" -maxdepth 3 -type f -name lws -path '*/bin/lws' -printf '%h\n' | head -n 1)
	[ -n "$pkgdir" ] || die 'cannot find lws/bin/lws in the Lws package'
	run install -m755 "$pkgdir/lws" "$private/bin/lws"
	run cp -a "$pkgdir/../lib/." "$private/lib/"
	run install -m755 "$SCRIPT_DIR/lws" "$stage/usr/bin/lws"
	run ln -s lws "$stage/usr/bin/startlws-anland"
	run install -m644 "$SCRIPT_DIR/lws-anland.desktop" \
		"$stage/usr/share/wayland-sessions/lws-anland.desktop"

	{
		echo 'lws-anland bundles the following upstream components:'
		echo
		for f in "$tree/LICENSE" "$ROOT/LICENSE"; do
			[ -f "$f" ] || continue
			printf '\n===== %s =====\n\n' "$f"
			cat "$f"
		done
	} > "$stage/usr/share/doc/lws-anland/copyright"

	local -a elf_files=()
	while IFS= read -r -d '' file; do
		[[ $(head -c4 "$file" 2>/dev/null) == $'\x7fELF' ]] || continue
		strip --strip-unneeded "$file" 2>/dev/null || true
		elf_files+=("$file")
	done < <(find "$private" -type f -print0)
	[ "${#elf_files[@]}" -gt 0 ] || die 'no ELF files in package'

	# Lws links only libc/libm/libdl/libpthread plus its bundled libraries;
	# xkb-data is needed by Wayland clients inheriting XKB_CONFIG_ROOT.
	depends="libc6 (>= 2.36), libgcc-s1, xkb-data"
	cat > "$stage/DEBIAN/control" <<CONTROL
Package: lws
Version: $package_version
Architecture: arm64
Section: x11
Priority: optional
Maintainer: Anland <build@localhost>
Depends: $depends
Description: Lws Wayland compositor with the Anland display backend
 Lws is a small pure-C Wayland compositor with an Anland display producer
 backend.  The desktop is composed on a CPU canvas, copied into the
 consumer-owned dmabufs over the Anland daemon socket and presented by the
 Anland Android app; consumer keyboard, pointer, touch and clipboard events are
 forwarded to Wayland clients.  This package installs the Anland-flavoured
 "lws" command and its private runtime libraries under /usr/lib/lws.
CONTROL
	run find "$stage" -type d -exec chmod 755 {} +
	run find "$stage" -type f -exec chmod 644 {} +
	run chmod 755 "$private/bin/lws" "$stage/usr/bin/lws"
	marker=$(mktemp "$WORKDIR/.package-start.XXXXXX") || die 'cannot create marker'
	run dpkg-deb --root-owner-group -Zxz --build "$stage" "$deb"
	[[ -s $deb && $deb -nt $marker ]] || die 'package not produced'
	[[ $(dpkg-deb -f "$deb" Package) == lws ]] || die 'wrong package name'
	[[ $(dpkg-deb -f "$deb" Version) == "$package_version" ]] ||
		die 'wrong package version'
	run rm -f -- "$marker"
	run rm -r "$stage" "$extract"
	PACKAGE_FILES+=("$deb")
}

write_build_info() {
	local info="$ARTIFACTS_DIR/.anland-lws-build-info"
	cat > "$info" <<INFO
target=debian13
package=${DEB##*/}
package_name=lws
version=${LWS_VERSION}${VERSION_SUFFIX}
lws_version=$LWS_VERSION
lws_commit=$LWS_COMMIT
lws_asset=lws-v${LWS_VERSION}-linux-arm64.tar.gz
architecture=arm64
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
	log 'Validate Debian package'
	run dpkg-deb --contents "$deb" >/dev/null
	run dpkg-deb -x "$deb" "$root"
	for path in usr/bin/lws usr/bin/startlws-anland usr/lib/lws/bin/lws \
		usr/lib/lws/lib/liblws.so usr/lib/lws/lib/libwayland-server.so \
		usr/lib/lws/lib/libwayland-client.so \
		usr/share/wayland-sessions/lws-anland.desktop \
		usr/share/doc/lws-anland/copyright; do
		[ -e "$root/$path" ] || [ -L "$root/$path" ] ||
			die "package lacks $path"
	done
	run chmod 700 "$tmp"
	run env -i PATH=/usr/bin:/bin HOME="$tmp" XDG_RUNTIME_DIR="$tmp" \
		"$root/usr/bin/lws" --version > "$tmp/version.log" 2>&1 ||
		{ cat "$tmp/version.log" >&2; die 'lws --version failed'; }
	grep -q '^Lws ' "$tmp/version.log" || die 'unexpected --version output'
	run env -i PATH=/usr/bin:/bin HOME="$tmp" XDG_RUNTIME_DIR="$tmp" \
		"$root/usr/bin/lws" --help > "$tmp/help.log" 2>&1 ||
		{ cat "$tmp/help.log" >&2; die 'lws --help failed'; }
	grep -q -- '--backend NAME' "$tmp/help.log" || die '--help output incomplete'
	# Headless smoke: start the compositor, let it create its Wayland socket,
	# then exit through the built-in timer.
	log_file="$tmp/headless.log"
	if ! env -i PATH=/usr/bin:/bin HOME="$tmp" XDG_RUNTIME_DIR="$tmp" \
		"$root/usr/bin/lws" --no-output --exit-after 1 --socket lws-check \
		> "$log_file" 2>&1; then
		cat "$log_file" >&2
		die 'headless smoke failed'
	fi
	grep -q '^Lws .* headless ' "$log_file" ||
		{ cat "$log_file" >&2; die 'headless startup banner missing'; }
	run rm -rf "$root" "$tmp"
}

# ---------------------------------------------------------------- runtime ----

run_anland_smoke() {
	local smoke="$TREE/tests/anland_smoke.c" binary root rc
	[ "${ANLAND_SMOKE:-0}" = 1 ] || return 0
	[ -f "$smoke" ] || die "ANLAND_SMOKE=1 but $smoke is missing"
	log 'Build and run Anland fake consumer smoke test'
	binary="$WORKDIR/anland_smoke"
	root=$(mktemp -d "$WORKDIR/smoke-root.XXXXXX") || die 'cannot create smoke root'
	run dpkg-deb -x "${DEB:?}" "$root"
	run cc -O2 -g -D_GNU_SOURCE \
		-I"$ROOT/libdisplay_consumer" -I"$ROOT/libdisplay_daemon" \
		-I"$ROOT/common" \
		"$smoke" "$ROOT/libdisplay_consumer/display_consumer.c" \
		"$ROOT/libdisplay_daemon/display_daemon.c" \
		"$ROOT/common/socket_utils.c" -lpthread -o "$binary"
	"$binary" "$root/usr/lib/lws/bin/lws"
	rc=$?
	run rm -rf "$root"
	[ "$rc" -eq 0 ] || die 'Anland smoke test failed'
}

main() {
	preflight
	install_deps
	load_sources
	run mkdir -p "$WORKDIR" "$PACKAGES"
	local tree lws_tar
	tree=$(fetch_lws_source) || die 'cannot prepare Lws source'
	LWS_VERSION=$(sed -n 's/^#define LWS_VERSION "\(.*\)"/\1/p' "$tree/src/lws.h") ||
		die 'cannot read LWS_VERSION'
	[ -n "$LWS_VERSION" ] || die 'empty LWS_VERSION'
	prepare_source "$tree"
	lws_tar=$(build_lws "$tree") || die 'cannot build Lws'
	package_deb "$tree" "$lws_tar"
	write_build_info
	validate_package "$DEB"
	run_anland_smoke
	log "Artifacts written to $PACKAGES"
	ls -lh "$DEB" "$ARTIFACTS_DIR/.anland-lws-build-info"
}

main "$@"
