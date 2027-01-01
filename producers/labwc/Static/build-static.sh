#!/bin/bash
# Fully static labwc for Anland (musl libc, pixman software renderer).
#
# Runs inside an Alpine Linux (edge) arm64 container.  The result is a single
# ELF executable with no dynamic dependencies (no interpreter, no DT_NEEDED):
# the labwc source, wlroots, the Anland backend, the Anland producer library
# and every UI dependency (wayland, xkbcommon, glib, cairo, pango, pixman,
# libxml2, png, ...) are linked statically against musl.
#
# Rendering is done by wlroots' built-in pixman renderer into CPU-mapped
# consumer dmabufs, so no EGL/GLES/GBM/Mesa stack is needed on the target
# device.  This is what makes the executable usable on any modern Linux kernel
# (including Android-based containers).
#
# Usage: [WORKDIR=...] [ARTIFACTS_DIR=...] [JOBS=...] bash build-static.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
TREE="$(cd "$SCRIPT_DIR/.." && pwd)"
BACKEND="$TREE/anland_backend"
WORKDIR="${WORKDIR:-/tmp/anland-labwc-static}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
ARTIFACTS_DIR="${ARTIFACTS_DIR:-$SCRIPT_DIR/artifacts}"
PREFIX="$WORKDIR/static"
VERSION="0.8.3+anland5"
LABWC_VERSION="0.8.3"

WLROOTS_URL="https://gitlab.freedesktop.org/wlroots/wlroots/-/releases/0.18.2/downloads/wlroots-0.18.2.tar.gz"
WLROOTS_SHA="cf776c169169f279808d9eabc6583f484338dcd454c966a285ff178c88c105d4"
LABWC_URL="https://github.com/labwc/labwc/archive/refs/tags/0.8.3.tar.gz"
LABWC_SHA="746be2ff2d0c0c0b795c97fa24c7058f75586685c88a1194c243b6a846f938a5"
# Use the stable release tarball: GitLab's generated archive URL changed its
# compression/content on 2026-12-31, invalidating the old SHA-256 pin.
CAIRO_URL="https://cairo.freedesktop.org/releases/cairo-1.18.4.tar.xz"
CAIRO_SHA="445ed8208a6e4823de1226a74ca319d3600e83f6369f99b14265006599c32ccb"
PANGO_URL="https://download.gnome.org/sources/pango/1.56/pango-1.56.1.tar.xz"
PANGO_SHA="426be66460c98b8378573e7f6b0b2ab450f6bb6d2ec7cecc33ae81178f246480"
LIBDRM_URL="https://dri.freedesktop.org/libdrm/libdrm-2.4.124.tar.xz"
LIBDRM_SHA="ac36293f61ca4aafaf4b16a2a7afff312aa4f5c37c9fbd797de9e3c0863ca379"

log() { printf '\n==> %s\n' "$*"; }
die() { printf 'labwc-static-build: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }

apk_deps=(
	build-base meson ninja pkgconf bash coreutils curl ca-certificates tar xz file
	linux-headers bsd-compat-headers
	wayland wayland-dev wayland-static wayland-protocols
	libxkbcommon-dev libxkbcommon-static xkeyboard-config
	pixman-dev pixman-static
	glib-dev glib-static
	harfbuzz-dev harfbuzz-static
	fontconfig-dev fontconfig-static
	freetype-dev freetype-static
	fribidi-dev fribidi-static
	libxml2-dev libxml2-static
	libpng-dev libpng-static
	pcre2-dev pcre2-static
	libffi-dev expat-dev expat-static zlib-dev zlib-static xz-dev xz-static
	graphite2-dev graphite2-static brotli-dev brotli-static
	bzip2-dev bzip2-static
	gettext-dev gettext-static
	util-linux-dev util-linux-static
	libinput-dev
)

install_deps() {
	log 'Install Alpine build dependencies'
	export LANG=C.UTF-8 LC_ALL=C.UTF-8
	run apk add --no-cache "${apk_deps[@]}"
}

hide_shared_dev_symlinks() {
	# Alpine ships both shared and static archives.  Meson resolves pkg-config
	# "-lfoo" to an absolute path and prefers libfoo.so, which then makes the
	# final "-static" link fail ("attempted static link of dynamic object").
	# Remove the unversioned development symlinks for every library that also
	# has a static archive; versioned runtime libraries (.so.N) stay in place
	# so build tools such as wayland-scanner keep working.
	log 'Prefer static archives over shared development symlinks'
	local so a removed=0
	for so in /usr/lib/lib*.so; do
		[ -e "$so" ] || continue
		a="${so%.so}.a"
		if [ -f "$a" ]; then
			rm -f "$so"
			removed=$((removed + 1))
		fi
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
# Force static link metadata (Libs.private/Requires.private) for static builds.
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
	cat > "$WORKDIR/pc-override/libinput.pc" <<'EOF'
prefix=/usr
includedir=${prefix}/include
Name: libinput
Description: libinput headers only (static Anland build compiles out libinput)
Version: 1.32.0
Libs:
Cflags: -I${includedir}
EOF
	# Link final executables as plain static (non-PIE) binaries and pass the
	# static-build feature macros to the labwc compile.
	cat > "$WORKDIR/bin/cc-static" <<'EOF'
#!/bin/sh
exec /usr/bin/cc "$@" -static -no-pie -DLABWC_STATIC_ANLAND \
	-DLABWC_STATIC_NO_LIBINPUT -DANLAND_STATIC_PIXMAN
EOF
	run chmod 755 "$WORKDIR/bin/cc-static"
	export PATH="$WORKDIR/bin:$PATH"
	export PKG_CONFIG_PATH="$WORKDIR/pc-override:$PREFIX/lib/pkgconfig:/usr/lib/pkgconfig:/usr/share/pkgconfig"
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

build_cairo() {
	# X11/XCB backends are disabled: the static build must not require any
	# X11 libraries (labwc's Xwayland support is disabled in this build).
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

build_wlroots() {
	# Pixman renderer only: with auto_features disabled the gles2/vulkan
	# renderers, all backends, the gbm allocator and Xwayland support are
	# compiled out; wlroots always builds the pixman renderer.
	meson_build "$WORKDIR/src/wlroots" "$WORKDIR/build/wlroots" \
		-Dauto_features=disabled -Drenderers=auto -Dbackends=auto \
		-Dallocators=auto -Dsession=disabled -Dxwayland=disabled \
		-Dlibliftoff=disabled -Dcolor-management=disabled \
		-Dexamples=false -Dwerror=false
}

install_wlroots_compat() {
	log 'Install the headers/helpers wlroots omits without DRM/session backends'
	# wlroots does not install headers for disabled features and does not
	# compile the DRM lease manager; labwc includes them unconditionally.
	run cp -a "$WORKDIR/src/wlroots/include/wlr/." "$PREFIX/include/wlroots-0.18/wlr/"
	local obj="$WORKDIR/build/wlroots-static-compat.o"
	local cflags
	cflags="$(pkg-config --cflags wlroots-0.18 pixman-1)"
	# shellcheck disable=SC2086
	run cc -O2 -g0 -fPIC -DWLR_USE_UNSTABLE $cflags \
		-c "$SCRIPT_DIR/wlroots-static-compat.c" -o "$obj"
	# wlroots installs its archive as libwlroots-0.18.a; append the compat
	# objects to that archive (the pkg-config -lwlroots-0.18 resolves to it).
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
/* Static build: audio (PipeWire) is not linked into the portable executable. */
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
Libs.private: -lpthread
Cflags: -I\${includedir}
EOF
}

build_labwc() {
	local src="$WORKDIR/src/labwc" build="$WORKDIR/build/labwc"
	log 'Apply patches and assemble labwc sources'
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$src" -i "$TREE/Debian13_v5/labwc.patch"
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$src" -i "$SCRIPT_DIR/labwc-static.patch"
	run mkdir -p "$src/src/anland_backend"
	run cp "$BACKEND"/*.[ch] "$src/src/anland_backend/"

	log 'Build labwc (static, pixman, no libinput/Xwayland)'
	run rm -rf "$build"
	local old_cc="${CC:-}"
	export CC="$WORKDIR/bin/cc-static"
	run meson setup "$build" "$src" \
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
	[ -x "$build/labwc" ] || die 'labwc binary not produced'
}

build_wlroots_patch() {
	run patch --batch --forward --fuzz=2 --no-backup-if-mismatch -p1 \
		-d "$WORKDIR/src/wlroots" -i "$TREE/Debian13_v5/wlroots.patch"
}

stage_tar() {
	local stage="$WORKDIR/stage/labwc-static" bin="$WORKDIR/build/labwc/labwc"
	log 'Stage static executable tar'
	run rm -rf "$WORKDIR/stage"
	run mkdir -p "$stage"
	run install -m755 "$bin" "$stage/labwc"
	run strip --strip-all "$stage/labwc"
	run install -m755 "$SCRIPT_DIR/anland-env-static.sh" "$stage/anland-env"
	# Bundle xkeyboard-config so the keymap works on devices without xkb-data.
	if [ -d /usr/share/X11/xkb ]; then
		run cp -a /usr/share/X11/xkb "$stage/xkb"
	fi
	cat > "$stage/README.md" <<'EOF'
# labwc static (Anland)

`labwc` is a fully static ARM64 Linux executable (musl libc, pixman software
renderer) with the Anland v5 backend built in.  It has no dynamic library
dependencies and needs no EGL/GLES/Mesa stack: it renders into the Android
consumer's dmabufs through the CPU.

Usage on an Anland container (Android app consumer running):

    ./labwc

Defaults (no launcher required):
  * ANLAND_SOCKET      -> /run/display.sock
  * XDG_RUNTIME_DIR    -> $HOME/Wayland (created with mode 0700; if $HOME is
                           not usable, /tmp/labwc-<uid>)
  * XKB_CONFIG_ROOT    -> ./xkb next to this binary, else /usr/share/X11/xkb

Useful environment overrides:
  ANLAND_SOCKET=/path/to/socket   display daemon socket
  XDG_RUNTIME_DIR=/run/user/1000  Wayland runtime directory
  XKB_DEFAULT_LAYOUT=us,cn        keyboard layout
  WLR_RENDERER=pixman             (only pixman is compiled in)
  LABWC_CONFIG_DIR, -c, -S ...    normal labwc options still apply

`anland-env <command>` is included for parity with the .deb package; it sets
the container/Anland environment before exec'ing a command.  It prefers the
bundled `xkb/` tree and does not override an explicit `XKB_CONFIG_ROOT`.

Rendering is software (wlroots pixman): no EGL/GLES/GBM/Mesa or libinput is
required on the target device.  The executable uses only standard Linux
syscalls and mmap-able consumer dmabufs; Xwayland and physical libinput
devices are not part of this static build.

Android containers often have no /dev/shm.  This build therefore stores POSIX
shm objects (XKB keymap, linux-dmabuf feedback table) under $TMPDIR, or
$XDG_RUNTIME_DIR if TMPDIR is unset/unwritable, falling back to /tmp or
/data/local/tmp.  No /dev/shm mount is required.
EOF
	run mkdir -p "$ARTIFACTS_DIR"
	run tar -C "$WORKDIR/stage" -czf "$ARTIFACTS_DIR/labwc-static-$VERSION-arm64.tar.gz" labwc-static
	(
		cd "$ARTIFACTS_DIR"
		sha256sum "labwc-static-$VERSION-arm64.tar.gz"
	) | tee "$ARTIFACTS_DIR/SHA256SUMS.static"
	run rm -rf "$WORKDIR/stage"
}

main() {
	run mkdir -p "$WORKDIR/src" "$WORKDIR/build" "$PREFIX" "$ARTIFACTS_DIR"
	install_deps
	hide_shared_dev_symlinks
	setup_toolchain_wrappers

	log 'Fetch pinned sources'
	fetch_extract libdrm "$LIBDRM_URL" "$LIBDRM_SHA" libdrm-2.4.124.tar.xz
	fetch_extract cairo "$CAIRO_URL" "$CAIRO_SHA" cairo-1.18.4.tar.xz
	fetch_extract pango "$PANGO_URL" "$PANGO_SHA" pango-1.56.1.tar.xz
	fetch_extract wlroots "$WLROOTS_URL" "$WLROOTS_SHA" wlroots-0.18.2.tar.gz
	fetch_extract labwc "$LABWC_URL" "$LABWC_SHA" labwc-0.8.3.tar.gz

	build_libdrm
	build_cairo
	build_pango
	build_wlroots_patch
	build_wlroots
	install_wlroots_compat
	build_producer
	build_labwc
	stage_tar
	log "Done. Static package: $ARTIFACTS_DIR/labwc-static-$VERSION-arm64.tar.gz"
}

main "$@"
