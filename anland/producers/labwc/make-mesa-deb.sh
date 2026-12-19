#!/bin/bash
# Package a mesa-for-android-container release tarball as a Debian arm64 .deb.
#
# The tarball published by lfdevs/mesa-for-android-container is a full Mesa
# install tree (kgsl display driver + Freedreno/Turnip Vulkan + GBM/EGL vendor
# libraries).  Only runtime files are packaged; headers, pkg-config and
# wayland-protocols stay out of the runtime package so the distribution's own
# Mesa development files are unaffected.
#
# Usage: bash make-mesa-deb.sh <tarball> <output-dir>
set -uo pipefail

TARBALL=${1:-${MESA_TARBALL:-}}
OUT=${2:-${MESA_OUT:-$PWD}}
die() { printf 'make-mesa-deb: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }

[ -n "$TARBALL" ] || die 'usage: make-mesa-deb.sh <tarball> <output-dir>'
[ -f "$TARBALL" ] || die "tarball not found: $TARBALL"
run mkdir -p "$OUT"

version=$(basename "$TARBALL" |
	sed -E 's/^mesa-for-android-container_([^_]+)_.*/\1/')
[ -n "$version" ] || die 'cannot parse Mesa version from tarball name'
stage=$(mktemp -d "${TMPDIR:-/tmp}/mesa-deb.XXXXXX") || die 'mktemp failed'
trap 'rm -rf "$stage"' EXIT
run tar -xf "$TARBALL" -C "$stage"
rm -rf "$stage/usr/include" "$stage/usr/share/wayland-protocols" \
	"$stage/usr/share/pkgconfig" "$stage/usr/lib/pkgconfig" \
	"$stage/usr/lib/aarch64-linux-gnu/pkgconfig"
# Development symlinks (<name>.so -> <name>.so.N) belong to the -dev packages.
find "$stage/usr/lib" -type l -name '*.so' -delete
run mkdir -p "$stage/DEBIAN"
cat > "$stage/DEBIAN/control" <<EOF
Package: mesa-anland-kgsl
Version: $version
Architecture: arm64
Section: libs
Priority: optional
Maintainer: Anland <build@localhost>
Depends: libc6, libdrm2, libwayland-server0, libxcb1, libxcb-dri3-0,
 libxcb-present0, libxcb-sync1, libxshmfence1, libzstd1, zlib1g,
 libexpat1, libsensors5, libudev1
Replaces: libgl1-mesa-dri, libegl-mesa0, libgbm1, libglx-mesa0,
 mesa-vulkan-drivers
Description: Mesa for Android containers (kgsl/Turnip) for Anland
 Mesa 27 devel build exposing the Android kgsl display driver and the
 Freedreno/Turnip Vulkan stack to a container.  Overlays the distribution
 Mesa runtime; install it together with labwc-anland.
EOF
cat > "$stage/DEBIAN/postinst" <<'POSTINST'
#!/bin/sh
set -e
if [ "$1" = configure ]; then
	command -v ldconfig >/dev/null 2>&1 && ldconfig || true
fi
exit 0
POSTINST
chmod 755 "$stage/DEBIAN/postinst"
find "$stage" -type d -exec chmod 755 {} +
find "$stage" -type f -exec chmod 644 {} +
chmod 755 "$stage/DEBIAN/postinst"
DEB="$OUT/mesa-anland-kgsl_${version}_arm64.deb"
run dpkg-deb --root-owner-group -Zxz --build "$stage" "$DEB"
printf '%s\n' "$DEB"
