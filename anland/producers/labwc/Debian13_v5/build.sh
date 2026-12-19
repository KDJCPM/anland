#!/bin/bash
# Debian 13 (trixie) arm64: build patched wlroots + labwc with the Anland backend into
# the native "labwc" package, plus the kgsl-patched Xwayland source build.
#
# The program/package name is deliberately "labwc": the Anland fork replaces
# the distribution compositor package, keeps the upstream command name, and
# carries its matched private wlroots/libdisplay_producer in /usr/lib/labwc.
#
# Usage:
#   [ANLAND_WITH_DEPS=1] [ANLAND_WITH_XWAYLAND=1] [ANLAND_INSTALL=1] \
#   [WORKDIR=...] [ARTIFACTS_DIR=...] [JOBS=2] bash build.sh
#
# Optional environment:
#   MESA_TARBALL=/path/mesa-for-android-container_..._arm64.tar.gz
#       Also package the driver overlay as mesa-anland-kgsl (not used by CI).
#   WLROOTS_PATCH / LABWC_PATCH / XWAYLAND_PATCH
#       Override the patches shipped next to this script.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
TREE="$(cd "$SCRIPT_DIR/.." && pwd)"
BACKEND="$TREE/anland_backend"
WORKDIR="${WORKDIR:-${ANLAND_LABWC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/anland-labwc-debian13}}"
PREFIX="$WORKDIR/prefix"
ARTIFACTS_DIR="${ARTIFACTS_DIR:-$SCRIPT_DIR/artifacts}"
PACKAGES="$ARTIFACTS_DIR"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
STATUS=0
DEB=
declare -a PACKAGE_FILES=()

preflight() {
	local ID VERSION_ID
	source /etc/os-release || die 'cannot identify distribution'
	[[ $ID == debian && $VERSION_ID == 13 ]] || die 'requires Debian 13 (trixie) arm64'
	[ "$(dpkg --print-architecture)" = arm64 ] || \
		die "requires arm64 (got $(dpkg --print-architecture))"
	[[ $JOBS =~ ^[1-9][0-9]*$ ]] || die 'JOBS must be a positive integer'
}

build_deps=(
	build-essential meson ninja-build cmake pkg-config python3
	patch curl ca-certificates
	libpipewire-0.3-dev libdrm-dev libgbm-dev libegl-dev libgles-dev
	wayland-protocols libwayland-dev libxkbcommon-dev libinput-dev
	libudev-dev libseat-dev libdisplay-info-dev libpixman-1-dev hwdata
	libxcb1-dev libxcb-render0-dev libxcb-randr0-dev libxcb-xfixes0-dev
	libxcb-icccm4-dev libxcb-composite0-dev libxcb-ewmh-dev
	libxcb-shape0-dev libxcb-shm0-dev libxcb-sync-dev libxcb-present-dev
	libxcb-res0-dev libpango1.0-dev libcairo2-dev libglib2.0-dev
	libpng-dev librsvg2-dev libxml2-dev gettext xkb-data xwayland
	dpkg-dev fakeroot
	libxcb-errors-dev
)

export LANG=C.UTF-8 LC_ALL=C.UTF-8 GIT_TERMINAL_PROMPT=0 GIT_PAGER=cat
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

log() { printf '\n==> %s\n' "$*"; }
die() { printf 'labwc-build: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }

find_patch() {
	local name="$1" file="${2:-}"
	if [ -n "$file" ]; then
		[ -f "$file" ] || die "patch not found: $file"
		realpath "$file"
		return
	fi
	for file in "$SCRIPT_DIR/$name.patch" "$PWD/$name.patch"; do
		if [ -f "$file" ]; then
			realpath "$file"
			return
		fi
	done
	die "$name.patch not found"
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
		apt) : ;;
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
	log "Apply $(basename "$patch_file")"
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$tree" -i "$patch_file"
}

# ---------------------------------------------------------------- builds -----

meson_build() {
	local source=$1 build=$2 name
	shift 2
	name=${build##*/}
	if [ -f "$source/.anland-source-identity" ]; then
		name="$name-$(head -c16 "$source/.anland-source-identity")"
	fi
	rm -rf "$build"
	run meson setup "$build" "$source" --prefix="$PREFIX" --libdir=lib \
		--buildtype=release --wrap-mode=nodownload "$@"
	run meson compile -C "$build" -j "$JOBS"
	run meson install -C "$build" --no-rebuild
}

build_producer() {
	log 'Build libdisplay_producer'
	run cmake -S "$ROOT" -B "$WORKDIR/build/display_producer" -G Ninja \
		-DCMAKE_BUILD_TYPE=RelWithDebInfo \
		-DCMAKE_INSTALL_PREFIX="$PREFIX" \
		-DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_INSTALL_INCLUDEDIR=include \
		-DBUILD_TESTING=OFF
	run cmake --build "$WORKDIR/build/display_producer" --target display_producer \
		--parallel "$JOBS"
	run cmake --install "$WORKDIR/build/display_producer/libdisplay_producer"
}

prepare_labwc() {
	local tree=$1
	run mkdir -p "$tree/src/anland_backend"
	run cp "$BACKEND"/*.[ch] "$tree/src/anland_backend/"
	local startup="$SCRIPT_DIR/startup.sh"
	[ -f "$startup" ] || die "missing startup.sh"
	run install -m755 "$startup" "$tree/data/labwc"
}

# ------------------------------------------------------------- packaging -----

package_labwc() {
	local stage private version package_version marker depends file name arch
	version=$(meson introspect --projectinfo "$WORKDIR/build/labwc" |
		python3 -c 'import json,sys; print(json.load(sys.stdin)["version"])') ||
		die 'cannot read labwc version'
	package_version="${version}+anland5"
	name="labwc_${package_version}_arm64.deb"
	DEB="$PACKAGES/$name"
	stage=$(mktemp -d "$WORKDIR/package.XXXXXX") || die 'cannot create stage'
	private="$stage/usr/lib/labwc"
	log "Package labwc $package_version"
	run mkdir -p "$private/bin" "$private/lib" "$stage/usr/bin" \
		"$stage/usr/share/wayland-sessions" "$stage/DEBIAN" \
		"$stage/usr/share/doc/labwc" "$PACKAGES"
	run cp "$PREFIX/bin/labwc" "$private/bin/labwc"
	run cp -a "$PREFIX/lib/"*.so* "$private/lib/"
	[ -d "$PREFIX/share" ] && run cp -a "$PREFIX/share/." "$private/share/"
	run install -m755 "$SCRIPT_DIR/anland-env.sh" "$stage/usr/bin/anland-env"
	run install -m755 "$SCRIPT_DIR/startup.sh" "$stage/usr/bin/labwc"
	cat > "$stage/usr/share/wayland-sessions/labwc.desktop" <<'EOF'
[Desktop Entry]
Name=labwc (Anland)
Comment=labwc on an Anland Android surface
Exec=labwc
Type=Application
DesktopNames=labwc
EOF
	# License texts: every bundled component keeps its own license.
	local -a roots=("$WORKDIR/src/labwc" "$WORKDIR/src/wlroots" "$ROOT/producers/labwc")
	find "${roots[@]}" -maxdepth 2 -type f \
		\( -iname 'COPYING*' -o -iname 'LICENSE*' -o -iname 'COPYRIGHT*' \) \
		-exec cat {} + > "$stage/usr/share/doc/labwc/copyright" ||
		die 'license collection failed'
	printf '\n===== Anland display protocol (MIT) =====\n\n' \
		>> "$stage/usr/share/doc/labwc/copyright"
	cat "$ROOT/LICENSE" >> "$stage/usr/share/doc/labwc/copyright"
	local -a shlibargs=()
	while IFS= read -r -d '' file; do
		[[ $(head -c4 "$file" 2>/dev/null) == $'\x7fELF' ]] || continue
		strip --strip-unneeded "$file" 2>/dev/null || true
		shlibargs+=("-e$file")
	done < <(find "$private" -type f -print0)
	run mkdir -p "$stage/metadata/debian"
	printf 'Source: labwc\nSection: x11\nPriority: optional\nMaintainer: Anland <build@localhost>\n\nPackage: labwc\nArchitecture: arm64\nDescription: labwc with Anland backend\n' \
		> "$stage/metadata/debian/control" || die 'cannot write metadata'
	depends=$(cd "$stage/metadata" && dpkg-shlibdeps --ignore-missing-info -O \
		"-l$private/lib" "${shlibargs[@]}") || die 'dependency inference failed'
	depends=${depends#shlibs:Depends=}
	[ -n "$depends" ] || die 'empty runtime dependencies'
	depends="$depends, bash, xwayland, xkb-data, hwdata, libegl1, libgl1-mesa-dri, libgles2"
	cat > "$stage/DEBIAN/control" <<EOF
Package: labwc
Version: $package_version
Architecture: arm64
Section: x11
Priority: optional
Maintainer: Anland <build@localhost>
Depends: $depends
Conflicts: labwc-data
Replaces: labwc-data
Description: labwc compositor with the Anland v5 display backend
 labwc patched with a wlroots Anland backend: the desktop is rendered into
 consumer-owned dmabufs over /run/display.sock and presented by the Anland
 Android app. Replaces the distribution labwc package and bundles its matched
 private wlroots and libdisplay_producer. The command remains "labwc".
EOF
	[ $? -eq 0 ] || die 'cannot write package control'
	run rm -r "$stage/metadata"
	run find "$stage" -type d -exec chmod 755 {} +
	run find "$stage" -type f -exec chmod 644 {} +
	run chmod 755 "$private/bin/labwc" "$stage/usr/bin/labwc" \
		"$stage/usr/bin/anland-env"
	marker=$(mktemp "$WORKDIR/.package-start.XXXXXX") || die 'cannot create marker'
	run dpkg-deb --root-owner-group -Zxz --build "$stage" "$DEB"
	[[ -s $DEB && $DEB -nt $marker ]] || die 'package not produced'
	[[ $(dpkg-deb -f "$DEB" Package) == labwc ]] ||
		die 'wrong package name'
	[[ $(dpkg-deb -f "$DEB" Version) == "$package_version" ]] ||
		die 'wrong package version'
	run rm -f -- "$marker"
	run rm -r "$stage"
	PACKAGE_FILES+=("$DEB")
}

build_xwayland() {
	local patch out tree version arch changes marker listing name file package_arch found=0
	if dpkg -s mesa-anland-kgsl >/dev/null 2>&1; then
		die 'mesa-anland-kgsl is installed in this environment; it takes over libgbm.so.1 and dpkg-shlibdeps can no longer resolve its provider. Build Xwayland first (ANLAND_WITH_XWAYLAND=1), install the Mesa driver package only afterwards.'
	fi
	patch="$(find_patch xwayland "${XWAYLAND_PATCH:-}")" || die 'cannot select Xwayland patch'
	log 'Prepare Debian Xwayland source'
	# shellcheck source=../../common/latest-source.sh
	source "$ROOT/producers/common/latest-source.sh"
	local result
	result=$(anland_prepare_latest_apt_source xwayland "$WORKDIR/xwayland" \
		"$patch" "${ANLAND_OFFLINE:-0}") ||
		die 'cannot prepare Debian Xwayland source (deb-src enabled?)'
	IFS=$'\t' read -r tree version <<< "$result"
	out=$(dirname -- "$tree") || die 'cannot resolve Xwayland output directory'
	log "Build Xwayland $version"
	arch=$(dpkg --print-architecture) || die 'cannot read architecture'
	changes="$out/xwayland_${version#*:}_${arch}.changes"
	marker=$(mktemp "$out/.build-start.XXXXXX") || die 'cannot create marker'
	(cd "$tree" && env -u PKG_CONFIG_PATH -u PKG_CONFIG_LIBDIR \
		-u CMAKE_PREFIX_PATH -u LD_LIBRARY_PATH -u DESTDIR \
		PATH="/usr/lib/ccache:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" \
		DEB_BUILD_OPTIONS="nocheck nodwz parallel=$JOBS" \
		dpkg-buildpackage -b -uc -us) || die 'package: xwayland'
	[[ -s $changes && $changes -nt $marker ]] ||
		die "missing or stale changes: $changes"
	listing=$(awk '/^Files:/ {in_files=1; next} in_files && /^[^ ]/ {exit}
		in_files && $5 ~ /\.deb$/ {print $5}' "$changes") ||
		die 'cannot read Xwayland package list'
	while IFS= read -r file; do
		[[ $file == *.deb && $file != */* ]] ||
			die "invalid package filename: $file"
		file="$out/$file"
		[[ -s $file && $file -nt $marker ]] ||
			die "missing or stale package: $file"
		name=$(dpkg-deb -f "$file" Package) || die "bad package: $file"
		case $name in *-debug|*-dbg|*-dbgsym) continue ;; esac
		package_arch=$(dpkg-deb -f "$file" Architecture) ||
			die "cannot read architecture: $file"
		[[ $package_arch == "$arch" || $package_arch == all ]] ||
			die "wrong architecture: $file"
		[[ $(dpkg-deb -f "$file" Version) == "$version" ]] ||
			die "wrong version: $file"
		run dpkg-deb --contents "$file" >/dev/null
		# Give the locally patched build a version that sorts above the
		# archive package, so an upgrade does not silently restore the
		# unpatched Xwayland.
		local repack="$PACKAGES/${file##*/}"
		if ! dpkg-deb -f "$file" Version | grep -q '+anland'; then
			local tmp
			tmp=$(mktemp -d "$WORKDIR/xwayland-repack.XXXXXX") ||
				die 'cannot create repack dir'
			run dpkg-deb -R "$file" "$tmp"
			run sed -i "s/^Version: .*/Version: $version+anland/" \
				"$tmp/DEBIAN/control"
			repack="$PACKAGES/${name}_${version#*:}+anland_${package_arch}.deb"
			run dpkg-deb --root-owner-group -Zxz --build "$tmp" "$repack"
			run rm -r "$tmp"
		else
			run cp -p "$file" "$repack"
		fi
		PACKAGE_FILES+=("$repack")
		[[ $name != xwayland ]] || found=1
	done <<< "$listing"
	[[ $found == 1 ]] || die 'no Xwayland runtime package produced'
	run rm -f -- "$marker"
}

package_mesa() {
	local tarball="${MESA_TARBALL:-}"
	[ -n "$tarball" ] || return 0
	[ -f "$tarball" ] || die "MESA_TARBALL not found: $tarball"
	log "Package mesa-anland-kgsl from $(basename "$tarball")"
	local deb
	deb=$(bash "$TREE/make-mesa-deb.sh" "$tarball" "$PACKAGES") ||
		die 'Mesa driver packaging failed'
	PACKAGE_FILES+=("$deb")
}

# ------------------------------------------------------------------ main -----

main() {
	[ $# -eq 0 ] || die 'use environment variables, not arguments'
	preflight
	run mkdir -p "$WORKDIR/src" "$WORKDIR/build" "$PREFIX" "$PACKAGES"
	load_sources
	if [ "${ANLAND_WITH_DEPS:-0}" = 1 ]; then
		log 'Install build dependencies'
		local sudo=()
		[ "$(id -u)" -eq 0 ] || sudo=(sudo)
		run "${sudo[@]}" apt-get update
		run "${sudo[@]}" apt-get install -y --no-install-recommends \
			"${build_deps[@]}"
		if [ "${ANLAND_WITH_XWAYLAND:-1}" = 1 ]; then
			run "${sudo[@]}" apt-get build-dep -y xwayland
		fi
	fi
	build_producer
	local wlroots_tree labwc_tree
	wlroots_tree=$(fetch_tar_source wlroots) || die 'fetch wlroots'
	labwc_tree=$(fetch_tar_source labwc) || die 'fetch labwc'
	apply_patch "$wlroots_tree" "$(find_patch wlroots "${WLROOTS_PATCH:-}")"
	apply_patch "$labwc_tree" "$(find_patch labwc "${LABWC_PATCH:-}")"
	prepare_labwc "$labwc_tree"
	log 'Build wlroots 0.18 with external swapchain support'
	meson_build "$wlroots_tree" "$WORKDIR/build/wlroots" \
		-Dexamples=false -Dbackends=drm,libinput -Drenderers=gles2 \
		-Dallocators=gbm -Dsession=enabled -Dxwayland=enabled \
		-Dlibliftoff=disabled -Dcolor-management=disabled \
		-Dwerror=false
	log 'Build labwc with the Anland backend'
	meson_build "$labwc_tree" "$WORKDIR/build/labwc" \
		-Danland=enabled -Dxwayland=enabled -Dman-pages=disabled \
		-Dicon=disabled \
		-Dc_link_args='-Wl,-rpath,/usr/lib/labwc/lib -Wl,--enable-new-dtags'
	package_labwc
	if [ "${ANLAND_WITH_XWAYLAND:-1}" = 1 ]; then
		build_xwayland
	fi
	package_mesa
	(
		cd "$PACKAGES" || exit 1
		sha256sum "${PACKAGE_FILES[@]##*/}" | tee SHA256SUMS
	) || die 'cannot write package checksums'
	if [ "${ANLAND_INSTALL:-0}" = 1 ]; then
		local sudo=()
		[ "$(id -u)" -eq 0 ] || sudo=(sudo)
		run "${sudo[@]}" dpkg -i "${PACKAGE_FILES[@]}"
	fi
	log "Done. Packages: $PACKAGES"
}

main "$@"
