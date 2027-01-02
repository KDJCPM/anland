#!/bin/bash
# Hybrid static/GPU labwc for Anland (arm64).
#
# Everything in the Wayland/UI/compositor stack is linked statically (labwc,
# wlroots, wayland, xkbcommon, pixman, glib, cairo, pango, harfbuzz, fontconfig,
# freetype, libxml2, libpng, ...).  Only the graphics runtime that must match
# the device's Mesa/Turnip stack is dynamic:
#
#   * glibc + ld-linux (required by glibc-built EGL/GLES/Vulkan libraries)
#   * libEGL.so.1, libGLESv2.so.2, libgbm.so.1 (EGL/GLES/GBM renderer)
#
# Two binaries are produced:
#   * labwc        - wlroots gles2 renderer only; dynamic closure matches the
#                    dynamic labwc package and does NOT require libvulkan.so.1
#   * labwc-vulkan - wlroots gles2 + vulkan renderers; additionally requires
#                    libvulkan.so.1 (the ICD is the target's
#                    libvulkan_freedreno.so, not linked here)
#
# Both use the GBM allocator; the Anland backend reports the kgsl DRM render
# node, exactly like the dynamic labwc package.  WLR_RENDERER=pixman and the
# auto fallback still work as CPU paths.
#
# Build environment: Ubuntu 24.04 arm64 (glibc 2.39) with network access.
# Run via droidspaces-package's static-gpu workflow; no local build required.
#
# Usage: [WORKDIR=...] [ARTIFACTS_DIR=...] [JOBS=...] [STATIC_VERSION=...] \
#        bash build-static-gpu.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
TREE="$(cd "$SCRIPT_DIR/.." && pwd)"
STATIC_DIR="$TREE/Static"
BACKEND="$TREE/anland_backend"
WORKDIR="${WORKDIR:-/tmp/anland-labwc-static-gpu}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
ARTIFACTS_DIR="${ARTIFACTS_DIR:-$SCRIPT_DIR/artifacts}"
PREFIX="$WORKDIR/prefix"
VERSION="${STATIC_VERSION:-0.8.3+anland6}"

# Pinned sources (same wlroots/labwc/cairo/pango/libdrm as Static/).
WLROOTS_URL="https://gitlab.freedesktop.org/wlroots/wlroots/-/releases/0.18.2/downloads/wlroots-0.18.2.tar.gz"
WLROOTS_SHA="cf776c169169f279808d9eabc6583f484338dcd454c966a285ff178c88c105d4"
LABWC_URL="https://github.com/labwc/labwc/archive/refs/tags/0.8.3.tar.gz"
LABWC_SHA="746be2ff2d0c0c0b795c97fa24c7058f75586685c88a1194c243b6a846f938a5"
CAIRO_URL="https://cairo.freedesktop.org/releases/cairo-1.18.4.tar.xz"
CAIRO_SHA="445ed8208a6e4823de1226a74ca319d3600e83f6369f99b14265006599c32ccb"
PANGO_URL="https://download.gnome.org/sources/pango/1.56/pango-1.56.1.tar.xz"
PANGO_SHA="426be66460c98b8378573e7f6b0b2ab450f6bb6d2ec7cecc33ae81178f246480"
LIBDRM_URL="https://dri.freedesktop.org/libdrm/libdrm-2.4.124.tar.xz"
LIBDRM_SHA="ac36293f61ca4aafaf4b16a2a7afff312aa4f5c37c9fbd797de9e3c0863ca379"
WAYLAND_URL="https://gitlab.freedesktop.org/wayland/wayland/-/releases/1.24.0/downloads/wayland-1.24.0.tar.xz"
WAYLAND_SHA="82892487a01ad67b334eca83b54317a7c86a03a89cfadacfef5211f11a5d0536"
XKBCOMMON_URL="https://github.com/xkbcommon/libxkbcommon/archive/refs/tags/xkbcommon-1.8.1.tar.gz"
XKBCOMMON_SHA="c65c668810db305c4454ba26a10b6d84a96b5469719fe3c729e1c6542b8d0d87"
PIXMAN_URL="https://www.cairographics.org/releases/pixman-0.46.4.tar.gz"
PIXMAN_SHA="d09c44ebc3bd5bee7021c79f922fe8fb2fb57f7320f55e97ff9914d2346a591c"
GLIB_URL="https://download.gnome.org/sources/glib/2.80/glib-2.80.5.tar.xz"
GLIB_SHA="9f23a9de803c695bbfde7e37d6626b18b9a83869689dd79019bf3ae66c3e6771"
HARFBUZZ_URL="https://github.com/harfbuzz/harfbuzz/releases/download/10.4.0/harfbuzz-10.4.0.tar.xz"
HARFBUZZ_SHA="480b6d25014169300669aa1fc39fb356c142d5028324ea52b3a27648b9beaad8"
LIBXML2_URL="https://download.gnome.org/sources/libxml2/2.13/libxml2-2.13.8.tar.xz"
LIBXML2_SHA="277294cb33119ab71b2bc81f2f445e9bc9435b893ad15bb2cd2b0e859a0ee84a"

log() { printf '\n==> %s\n' "$*" >&2; }
die() { printf 'labwc-static-gpu-build: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }
retry() {
	local n=0
	until "$@"; do
		n=$((n + 1))
		[ "$n" -lt 4 ] || return 1
		sleep $((n * 3))
	done
}

apt_deps=(
	build-essential meson ninja-build pkg-config python3 git curl
	ca-certificates tar xz-utils patch file binutils gettext bison flex
	wayland-protocols libinput-dev xkb-data
	libegl-dev libgles-dev libgbm-dev libvulkan-dev glslang-tools
	libdrm-dev libfreetype-dev libfontconfig-dev libfribidi-dev
	libpng-dev zlib1g-dev liblzma-dev libbz2-dev libbrotli-dev
	libpcre2-dev libffi-dev libexpat1-dev libzstd-dev
)

install_deps() {
	log 'Install Ubuntu 24.04 build dependencies'
	export DEBIAN_FRONTEND=noninteractive
	retry apt-get update -qq || die 'failed: apt-get update'
	retry apt-get install -y --no-install-recommends "${apt_deps[@]}" ||
		die 'failed: apt-get install'
}

hide_shared_dev_symlinks() {
	# The final labwc must statically link every non-GPU dependency.  Remove
	# the shared development symlinks (the .so.N runtime libraries stay so
	# build tools and the GPU linker can still run), while keeping the GPU
	# runtime libraries dynamic.
	log 'Force static linking for non-GPU libraries'
	local dir so base removed=0
	for dir in /usr/lib/aarch64-linux-gnu /usr/lib; do
		for so in "$dir"/lib*.so; do
			[ -e "$so" ] || continue
			base="${so##*/}"
			case "$base" in
			libEGL.so|libGLESv2.so|libgbm.so|libvulkan.so)
				continue
				;;
			esac
			case "$base" in
			libglib*.so|libgobject*.so|libgio*.so|libgmodule*.so|libgthread*.so|\
			libwayland*.so|libxkbcommon*.so|libpixman*.so|libharfbuzz*.so|\
			libcairo*.so|libpango*.so|libdrm.so|libxml2.so|libfreetype.so|\
			libfontconfig.so|libfribidi.so|libpng*.so|libz.so|libpcre2*.so|\
			libffi.so|libexpat.so|libbrotli*.so|libbz2.so|liblzma.so|\
			libzstd.so|libinput.so)
				rm -f "$so"
				removed=$((removed + 1))
				continue
				;;
			esac
			if [ -L "$so" ] && [ -f "$dir/${base%.so}.a" ]; then
				rm -f "$so"
				removed=$((removed + 1))
			fi
		done
	done
	echo "removed $removed shared development symlinks"
}

fetch_extract() {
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
	case "$archive" in
	*.tar.xz) run tar -xJf "$archive" -C "$dest" --strip-components=1 ;;
	*.tar.gz|*.tar.bz2) run tar -xf "$archive" -C "$dest" --strip-components=1 ;;
	*) die "unknown archive type: $archive" ;;
	esac
}

setup_toolchain_wrappers() {
	run mkdir -p "$WORKDIR/bin" "$WORKDIR/pc-override"
	local real_pc
	real_pc="$(command -v pkg-config || command -v pkgconf)" ||
		die 'pkg-config not found'
	cat > "$WORKDIR/bin/pkg-config" <<EOF
#!/bin/sh
# Force static link metadata for every library lookup.  GPU libraries have no
# static archives (their .so symlinks are kept), so they still resolve dynamic.
need_static=0
has_libs=0
for a in "\$@"; do
	case "\$a" in
	--libs|--libs-only-l|--libs-only-L|--libs-only-other) has_libs=1 ;;
	--static) need_static=1 ;;
	esac
done
if [ "\$has_libs" = 1 ] && [ "\$need_static" = 0 ]; then
	exec "$real_pc" --static "\$@"
fi
exec "$real_pc" "\$@"
EOF
	run chmod 755 "$WORKDIR/bin/pkg-config"
	run ln -sf pkg-config "$WORKDIR/bin/pkgconf"
	# labwc compiles out libinput but still runs its configure-time dependency
	# check; provide a header-only pkg-config entry so no libinput shared
	# library is pulled into the hybrid executable.
	cat > "$WORKDIR/pc-override/libinput.pc" <<'EOF'
prefix=/usr
includedir=${prefix}/include
Name: libinput
Description: libinput headers only (hybrid static Anland build compiles out libinput)
Version: 1.25.0
Libs:
Cflags: -I${includedir}
EOF
	# Final labwc compiler driver: static feature flags, static libgcc, but
	# NO -static: glibc and the EGL/GLES/GBM/Vulkan stack stay dynamic.
	cat > "$WORKDIR/bin/cc-hybrid" <<'EOF'
#!/bin/sh
# Link a non-PIE executable (many distro static archives are not built with
# -fPIC), with static libgcc/libstdc++ (HarfBuzz is C++ internally and is
# linked with the C driver, so add -lstdc++ explicitly), and hide
# static-archive symbols from the dynamic symbol table so the target's
# libdrm/EGL/Mesa stack resolves its own dependencies instead of interposing on
# our bundled static libraries.
compile_only=0
for arg in "$@"; do
	case "$arg" in
	-c|-E|-S)
		compile_only=1
		break
		;;
	esac
done
if [ "$compile_only" = 1 ]; then
	exec /usr/bin/cc "$@" -DLABWC_STATIC_ANLAND -DLABWC_STATIC_NO_LIBINPUT
fi
# shellcheck disable=SC2086
exec /usr/bin/cc -no-pie -static-libgcc -static-libstdc++ \
	-Wl,--exclude-libs,ALL "$@" -lstdc++ \
	-DLABWC_STATIC_ANLAND -DLABWC_STATIC_NO_LIBINPUT
EOF
	run chmod 755 "$WORKDIR/bin/cc-hybrid"
	# $PREFIX/bin holds build tools produced by the static dependencies
	# (wayland-scanner, glib-mkenums, glib-genmarshal, ...).  labwc's
	# protocols/meson.build looks up wayland-scanner through PATH.
	export PATH="$WORKDIR/bin:$PREFIX/bin:$PATH"
	export PKG_CONFIG_PATH="$WORKDIR/pc-override:$PREFIX/lib/pkgconfig:/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/lib/pkgconfig:/usr/share/pkgconfig"
}

meson_build() {
	local source="$1" build="$2"
	shift 2
	log "Build $(basename "$build")"
	run rm -rf "$build"
	run meson setup "$build" "$source" --prefix="$PREFIX" --libdir=lib \
		--buildtype=release --default-library=static --wrap-mode=nodownload "$@"
	run meson compile -C "$build" -j "$JOBS"
	run meson install -C "$build" --no-rebuild
}

build_libdrm() {
	meson_build "$WORKDIR/src/libdrm" "$WORKDIR/build/libdrm" \
		-Dauto_features=disabled -Dtests=false -Dman-pages=disabled \
		-Dvalgrind=disabled -Dinstall-test-programs=false \
		-Dfreedreno-kgsl=false -Dcairo-tests=disabled
}

build_wayland() {
	# Scanner is built statically against the system static expat; no DTD
	# validation (avoids a libxml2 dependency in the scanner).
	meson_build "$WORKDIR/src/wayland" "$WORKDIR/build/wayland" \
		-Dlibraries=true -Dscanner=true -Ddtd_validation=false \
		-Dtests=false -Ddocumentation=false
}

build_xkbcommon() {
	meson_build "$WORKDIR/src/xkbcommon" "$WORKDIR/build/xkbcommon" \
		-Denable-tools=false -Denable-x11=false -Denable-wayland=false \
		-Denable-xkbregistry=false -Denable-docs=false \
		-Denable-bash-completion=false
}

build_pixman() {
	# Disable OpenMP: with auto-detection GCC would enable it for tests and
	# add -fopenmp/libgomp, which must stay static-only.
	meson_build "$WORKDIR/src/pixman" "$WORKDIR/build/pixman" \
		-Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled \
		-Dopenmp=disabled
}

build_glib() {
	meson_build "$WORKDIR/src/glib" "$WORKDIR/build/glib" \
		-Dtests=false -Dinstalled_tests=false -Dintrospection=disabled \
		-Ddocumentation=false -Dgtk_doc=false -Dman-pages=disabled \
		-Dnls=disabled -Dselinux=disabled -Dlibmount=disabled \
		-Dlibelf=disabled -Dsysprof=disabled -Dmultiarch=false
}

build_libxml2() {
	meson_build "$WORKDIR/src/libxml2" "$WORKDIR/build/libxml2" \
		-Dicu=disabled -Dlzma=disabled -Dzlib=enabled -Dpython=false \
		-Dmodules=disabled -Dhttp=false -Dftp=false -Dthreads=enabled
	# libxml2 2.13.8 installs headers under ${includedir}/libxml2 but its
	# generated libxml-2.0.pc only has "-I${includedir}", so consumers that
	# include <libxml/parser.h> would not find the headers.  Add the suffix.
	local pc="$PREFIX/lib/pkgconfig/libxml-2.0.pc"
	run sed -i 's|^Cflags: -I${includedir}|Cflags: -I${includedir}/libxml2|' "$pc"
	grep -Fq 'Cflags: -I${includedir}/libxml2' "$pc" ||
		die 'failed to fix libxml-2.0.pc Cflags'
}

build_harfbuzz() {
	meson_build "$WORKDIR/src/harfbuzz" "$WORKDIR/build/harfbuzz" \
		-Dglib=enabled -Dgobject=enabled -Dfreetype=enabled \
		-Dicu=disabled -Dgraphite=disabled -Dgraphite2=disabled \
		-Dcairo=disabled -Dtests=disabled -Ddocs=disabled \
		-Dutilities=disabled -Dintrospection=disabled -Dbenchmark=disabled
}

build_cairo() {
	meson_build "$WORKDIR/src/cairo" "$WORKDIR/build/cairo" \
		-Dxlib=disabled -Dxcb=disabled -Dgtk_doc=false -Dtests=disabled \
		-Dspectre=disabled -Dsymbol-lookup=disabled -Dglib=disabled \
		-Dpng=enabled -Dzlib=enabled -Dfreetype=enabled \
		-Dfontconfig=enabled -Dtee=disabled -Dquartz=disabled \
		-Ddwrite=disabled -Dlzo=disabled
}

build_pango() {
	meson_build "$WORKDIR/src/pango" "$WORKDIR/build/pango" \
		-Ddocumentation=false -Dgtk_doc=false -Dman-pages=false \
		-Dintrospection=disabled -Dbuild-testsuite=false \
		-Dbuild-examples=false -Dfontconfig=enabled -Dsysprof=disabled \
		-Dlibthai=disabled -Dcairo=enabled -Dxft=disabled -Dfreetype=enabled
}

build_wlroots_patch() {
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$WORKDIR/src/wlroots" -i "$TREE/Debian13_v5/wlroots.patch"
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$WORKDIR/src/wlroots" -i "$SCRIPT_DIR/wlroots-hybrid.patch"
}

build_wlroots_variant() {
	local renderers="$1" build="$2"
	# GBM allocator, no DRM/libinput/session backends (the Anland backend
	# replaces them).  The pixman renderer is always built by wlroots and
	# remains available via WLR_RENDERER=pixman or the auto fallback.
	# Ubuntu 24.04 ships GCC 13 and Meson 1.3: wlroots 0.18.2 defaults to
	# c_std=c23 on Meson >= 1.3, which GCC 13 rejects; use c2x (the same C23
	# draft supported by GCC 13) instead.
	meson_build "$WORKDIR/src/wlroots" "$build" \
		-Dc_std=c2x -Dauto_features=disabled -Drenderers="$renderers" \
		-Dbackends=auto -Dallocators=gbm -Dsession=disabled \
		-Dxwayland=disabled -Dlibliftoff=disabled \
		-Dcolor-management=disabled -Dexamples=false -Dwerror=false
	install_wlroots_compat
}

install_wlroots_compat() {
	log 'Install the headers/helpers wlroots omits without DRM/session backends'
	run cp -a "$WORKDIR/src/wlroots/include/wlr/." "$PREFIX/include/wlroots-0.18/wlr/"
	local obj="$WORKDIR/build/wlroots-static-compat.o"
	local cflags
	cflags="$(pkg-config --cflags wlroots-0.18 pixman-1)"
	# shellcheck disable=SC2086
	run cc -O2 -g0 -fPIC -DWLR_USE_UNSTABLE $cflags \
		-c "$SCRIPT_DIR/wlroots-static-compat.c" -o "$obj"
	local wlr_archive
	wlr_archive="$(ls "$PREFIX"/lib/libwlroots*.a | head -n1)"
	[ -f "$wlr_archive" ] || die 'libwlroots archive not found'
	run ar rcs "$wlr_archive" "$obj"
}

build_producer() {
	log 'Build static libdisplay_producer (without PipeWire audio/camera)'
	local b="$WORKDIR/build/producer"
	run rm -rf "$b"
	run mkdir -p "$b" "$PREFIX/lib" "$PREFIX/include/display-producer"
	local src="$ROOT/libdisplay_producer"
	local common="$ROOT/common"
	local -a sources=(
		"$src/display_producer.c"
		"$src/anland_device.c"
		"$src/anland_buffer_registry.c"
		"$src/anland_scene.c"
		"$src/anland_scene_legacy.c"
		"$src/anland_pacing.c"
		"$src/anland_present.c"
		"$src/anland_de_backend.c"
		"$src/anland_window_map.c"
		"$common/socket_utils.c"
	)
	cat > "$b/audio_stubs.c" <<'EOF'
/* Hybrid static build: audio (PipeWire) is not linked into the executable. */
#include <stdbool.h>
int anland_audio_start(void) { return -1; }
void anland_audio_stop(void) {}
void anland_audio_set_fd(int fd) { (void)fd; }
EOF
	local -a objs=() f obj
	for f in "${sources[@]}" "$b/audio_stubs.c"; do
		obj="$b/$(basename "${f%.c}").o"
		run cc -O2 -g0 -fPIC -pthread -D_GNU_SOURCE -I"$src" -I"$common" \
			-c "$f" -o "$obj"
		objs+=("$obj")
	done
	run ar rcs "$b/libdisplay_producer.a" "${objs[@]}"
	run install -m644 "$b/libdisplay_producer.a" "$PREFIX/lib/libdisplay_producer.a"
	local h
	for h in "$src"/*.h; do
		run install -m644 "$h" "$PREFIX/include/display-producer/"
	done
	run install -m644 "$common/protocol.h" "$PREFIX/include/display-producer/"
	cat > "$PREFIX/lib/pkgconfig/display-producer.pc" <<EOF
prefix=$PREFIX
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include/display-producer

Name: display-producer
Description: Anland static producer transport/device/presentation API
Version: 5.0.0
Libs: -L\${libdir} -ldisplay_producer
Libs.private: -lpthread -lm
Cflags: -I\${includedir}
EOF
}

prepare_labwc() {
	local src="$WORKDIR/src/labwc"
	log 'Apply patches and assemble labwc sources'
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$src" -i "$TREE/Debian13_v5/labwc.patch"
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$src" -i "$STATIC_DIR/labwc-static.patch"
	run mkdir -p "$src/src/anland_backend"
	run cp "$BACKEND"/*.[ch] "$src/src/anland_backend/"
}

build_labwc_variant() {
	local build="$1" output="$2"
	log "Build labwc ($output, hybrid static, no libinput/Xwayland)"
	run rm -rf "$build"
	local old_cc="${CC:-}"
	export CC="$WORKDIR/bin/cc-hybrid"
	run meson setup "$build" "$WORKDIR/src/labwc" \
		--prefix="$PREFIX" --libdir=lib --buildtype=release \
		--default-library=static --wrap-mode=nodownload \
		-Danland=enabled -Dxwayland=disabled -Dicon=disabled \
		-Dsvg=disabled -Dnls=disabled -Dman-pages=disabled \
		-Dtest=disabled -Dstatic_analyzer=disabled
	run meson compile -C "$build" -j "$JOBS"
	if [ -n "$old_cc" ]; then
		export CC="$old_cc"
	else
		unset CC
	fi
	[ -x "$build/labwc" ] || die "labwc binary not produced for $output"
	run install -m755 "$build/labwc" "$WORKDIR/bin/$output"
}

stage_tar() {
	local stage="$WORKDIR/stage/labwc-static"
	local bin="$WORKDIR/bin/labwc" vkbin="$WORKDIR/bin/labwc-vulkan"
	log 'Stage hybrid GPU executable tar'
	run rm -rf "$WORKDIR/stage"
	run mkdir -p "$stage"
	run install -m755 "$bin" "$stage/labwc"
	run install -m755 "$vkbin" "$stage/labwc-vulkan"
	run strip --strip-all "$stage/labwc"
	run strip --strip-all "$stage/labwc-vulkan"
	run install -m755 "$SCRIPT_DIR/anland-env-gpu.sh" "$stage/anland-env"
	if [ -d /usr/share/X11/xkb ]; then
		run cp -a /usr/share/X11/xkb "$stage/xkb"
	fi
	cat > "$stage/README.md" <<'EOF'
# labwc static-gpu (Anland, hybrid)

Two **hybrid** ARM64 executables for Anland: the compositor and all Wayland/UI
libraries (labwc, wlroots, wayland, xkbcommon, pixman, glib, cairo, pango,
harfbuzz, fontconfig, freetype, libxml2, libpng, ...) are linked statically,
while the device's graphics runtime stays dynamic so GPU rendering matches the
dynamic Anland labwc package.

## Binaries

* `labwc` — default.  wlroots is built with the `gles2` renderer and the GBM
  allocator, so its dynamic dependencies are exactly the same GPU closure as
  the dynamic labwc package: `libEGL.so.1`, `libGLESv2.so.2`, `libgbm.so.1`
  (plus glibc).  It starts even when no Vulkan loader is installed.
* `labwc-vulkan` — same, but wlroots is built with the `gles2` + `vulkan`
  renderers, so it additionally requires `libvulkan.so.1` at startup and can
  use the target's `libvulkan_freedreno.so` ICD for `WLR_RENDERER=vulkan`.
  Vulkan clients work with either binary as long as the system has the Vulkan
  loader and ICD.

Both binaries statically contain the compositor, the Anland backend and all
non-GPU libraries; only glibc/ld-linux and the GPU libraries listed above are
shared.  The Anland backend reports `/dev/dri/renderD128` (or
`$ANLAND_DRM_DEVICE`/`$WLR_RENDER_DRM_DEVICE`) so wlroots picks the GPU renderer
just like the dynamic package.  In the default `auto` mode, if the GPU renderer
cannot be created, wlroots falls back to pixman even when a DRM node exists
(`wlroots-hybrid.patch`); `WLR_RENDERER=pixman` forces CPU composition, and
explicit `gles2`/`vulkan` never falls back.  Xwayland, physical libinput devices
and PipeWire audio/camera are not part of this build.

## Requirements on the target

* glibc >= 2.39 (Ubuntu 24.04+, Debian 13, Ubuntu 26.04, Fedora/Arch current)
* Mesa for Android Container / kgsl Turnip runtime providing `libEGL.so.1`,
  `libGLESv2.so.2`, `libgbm.so.1` and (for Vulkan) `libvulkan.so.1` +
  `libvulkan_freedreno.so` (e.g. the `mesa-for-android-container` bundle)
* kgsl render node `/dev/dri/renderD128` exposed to the container (or set
  `ANLAND_DRM_DEVICE` / `WLR_RENDER_DRM_DEVICE`)
* Anland display daemon and Android consumer running

## Usage

```sh
# in the directory containing labwc, labwc-vulkan and anland-env
bash ../wayland ./anland-env ./labwc
# optional Vulkan renderer variant (needs libvulkan.so.1):
bash ../wayland ./anland-env ./labwc-vulkan
```

`anland-env` sets the kgsl/Turnip Mesa environment
(`EGL_PLATFORM=surfaceless`, `MESA_LOADER_DRIVER_OVERRIDE=kgsl`,
`TURNIP_KMD=kgsl`, `GALLIUM_DRIVER=freedreno`, `FD_FORCE_KGSL=1`,
`ANLAND_DRM_DEVICE=/dev/dri/renderD128`, ...), `XDG_RUNTIME_DIR`, the bundled
`xkb/` tree and `ANLAND_SOCKET=/run/display.sock` (override as needed).  Values
already set by the caller (e.g. a container `wayland` wrapper) are preserved.
If `WLR_RENDERER=vulkan` is set and the first argument is `./labwc`,
`anland-env` automatically selects `./labwc-vulkan` when present.

Useful overrides:

  * `WLR_RENDERER=gles2` (default GPU path; EGL/GLES2)
  * `WLR_RENDERER=vulkan` (Vulkan renderer; use `labwc-vulkan` or `anland-env`
    auto-selection)
  * `WLR_RENDERER=pixman` (CPU fallback; also automatic in `auto` mode)
  * `ANLAND_SOCKET=/path/to/display_daemon.sock`
  * `ANLAND_DRM_DEVICE=/dev/dri/renderD128`
  * `XKB_DEFAULT_LAYOUT=us,cn`

For a fully static CPU-only build (no glibc/GPU libs), use the `labwc-static`
Release (the reverted tag-era recipe; it has no `/dev/shm` override).  Unlike
that CPU build, neither binary here needs `/dev/shm`: `StaticGpu` carries its
own file-backed shm override placing shm objects under `$TMPDIR` /
`$XDG_RUNTIME_DIR` / `/tmp` / `/data/local/tmp`.
EOF
	run mkdir -p "$ARTIFACTS_DIR"
	run tar -C "$WORKDIR/stage" -czf \
		"$ARTIFACTS_DIR/labwc-static-gpu-$VERSION-arm64.tar.gz" labwc-static
	(
		cd "$ARTIFACTS_DIR"
		sha256sum "labwc-static-gpu-$VERSION-arm64.tar.gz"
	) | tee "$ARTIFACTS_DIR/SHA256SUMS.static-gpu"
	run rm -rf "$WORKDIR/stage"
}

main() {
	run mkdir -p "$WORKDIR/src" "$WORKDIR/build" "$PREFIX" "$ARTIFACTS_DIR"
	install_deps
	hide_shared_dev_symlinks
	setup_toolchain_wrappers

	log 'Fetch pinned sources'
	fetch_extract libdrm "$LIBDRM_URL" "$LIBDRM_SHA" libdrm-2.4.124.tar.xz
	fetch_extract wayland "$WAYLAND_URL" "$WAYLAND_SHA" wayland-1.24.0.tar.xz
	fetch_extract xkbcommon "$XKBCOMMON_URL" "$XKBCOMMON_SHA" xkbcommon-1.8.1.tar.gz
	fetch_extract pixman "$PIXMAN_URL" "$PIXMAN_SHA" pixman-0.46.4.tar.gz
	fetch_extract glib "$GLIB_URL" "$GLIB_SHA" glib-2.80.5.tar.xz
	fetch_extract libxml2 "$LIBXML2_URL" "$LIBXML2_SHA" libxml2-2.13.8.tar.xz
	fetch_extract harfbuzz "$HARFBUZZ_URL" "$HARFBUZZ_SHA" harfbuzz-10.4.0.tar.xz
	fetch_extract cairo "$CAIRO_URL" "$CAIRO_SHA" cairo-1.18.4.tar.xz
	fetch_extract pango "$PANGO_URL" "$PANGO_SHA" pango-1.56.1.tar.xz
	fetch_extract wlroots "$WLROOTS_URL" "$WLROOTS_SHA" wlroots-0.18.2.tar.gz
	fetch_extract labwc "$LABWC_URL" "$LABWC_SHA" labwc-0.8.3.tar.gz

	build_libdrm
	build_wayland
	build_xkbcommon
	build_pixman
	build_glib
	build_libxml2
	build_harfbuzz
	build_cairo
	build_pango
	build_wlroots_patch
	build_producer
	prepare_labwc
	# Default binary: GLES2/EGL + GBM only (same GPU closure as the dynamic
	# labwc package, so it starts without a Vulkan loader).
	build_wlroots_variant gles2 "$WORKDIR/build/wlroots-gles2"
	build_labwc_variant "$WORKDIR/build/labwc-gles2" labwc
	# Optional Vulkan variant: adds the wlroots Vulkan renderer and therefore a
	# dynamic libvulkan.so.1 dependency; the ICD is the target's
	# libvulkan_freedreno.so.
	build_wlroots_variant gles2,vulkan "$WORKDIR/build/wlroots-vulkan"
	build_labwc_variant "$WORKDIR/build/labwc-vulkan" labwc-vulkan
	stage_tar
	log "Done. Hybrid static GPU package: $ARTIFACTS_DIR/labwc-static-gpu-$VERSION-arm64.tar.gz"
}

main "$@"
