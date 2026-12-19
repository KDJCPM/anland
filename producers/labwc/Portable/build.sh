#!/bin/bash
# Portable Debian 13 (glibc) prefix bundle for labwc + Anland.
#
# Runs inside a Debian 13 (trixie) arm64 chroot created by the portable
# workflow.  The chroot's root filesystem is the bundle root ($PREFIX = /):
# everything is built and installed in place, then pruned, relocated and
# packaged by the workflow as labwc-portable/.
#
# The bundle preserves the full labwc feature set (kgsl/Turnip GPU, Vulkan,
# Xwayland, PipeWire audio/camera, XKB, GLES2):
#   * labwc 0.8.3 + wlroots 0.18.2 + Anland backend + libdisplay_producer
#   * patched Xwayland built from Debian source (Debian13_v5/xwayland.patch)
#   * Mesa (Freedreno/Turnip kgsl, EGL/GLES/GLX/GBM/VA) compiled from
#     mesa-for-android-container
#   * Debian 13 glibc + the complete runtime dependency chain, with
#     Debian 13's ld-linux-aarch64.so.1 and $ORIGIN RUNPATHs
#
# Usage (inside the chroot):
#   [WORKDIR=/work/build] [MESA_SRC=/mesa] [ARTIFACTS_DIR=/work/out] \
#   [JOBS=4] bash /anland/producers/labwc/Portable/build.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TREE="$(cd "$SCRIPT_DIR/.." && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
PREFIX="${PREFIX:-/}"
ROOTFS="${PREFIX%/}"
WORKDIR="${WORKDIR:-/work/build}"
MESA_SRC="${MESA_SRC:-/mesa}"
ARTIFACTS_DIR="${ARTIFACTS_DIR:-/work/out}"
JOBS="${JOBS:-4}"
VERSION="${VERSION:-0.8.3+anland5}"
LABWC_VERSION="0.8.3"
WLROOTS_VERSION="0.18.2"

export DEBIAN_FRONTEND=noninteractive
export LANG=C.UTF-8 LC_ALL=C.UTF-8
export PKG_CONFIG_PATH="$ROOTFS/usr/lib/pkgconfig:$ROOTFS/usr/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

log() { printf '\n==> %s\n' "$*"; }
die() { printf 'labwc-portable-build: %s\n' "$*" >&2; exit 1; }
run() { "$@" || die "failed: $*"; }

runtime_packages=(
	bash coreutils procps xkb-data hwdata fontconfig fonts-dejavu-core dbus-x11
	foot foot-terminfo fuzzel
	pipewire pipewire-pulse pipewire-alsa wireplumber pipewire-audio
	pipewire-libcamera libcanberra-pulse libcamera0.4
	libpipewire-0.3-0t64 libpipewire-0.3-modules libspa-0.2-modules libspa-0.2-libcamera
	libglvnd0 libegl1 libgles2 libglx0 libopengl0 libgl1 libvulkan1
	libegl-mesa0 libgl1-mesa-dri libglx-mesa0 libgbm1 mesa-libgallium mesa-vulkan-drivers
	libllvm19 libdrm2 libdrm-amdgpu1 libdrm-freedreno1 libdrm-etnaviv1
	libdrm-intel1 libdrm-nouveau2 libdrm-radeon1 libdrm-tegra0 libdrm-common
	libwayland-client0 libwayland-server0 libwayland-egl1 libwayland-cursor0
	libxkbcommon0 libxkbcommon-x11-0 libxkbregistry0
	libpixman-1-0 libcairo2 libpango-1.0-0 libpangocairo-1.0-0 libpangoft2-1.0-0
	libglib2.0-0t64 libxml2 libpng16-16t64 libharfbuzz0b libfontconfig1
	libfreetype6 libfribidi0 libthai0 libdatrie1 libgraphite2-3 libpcre2-8-0
	libffi8 libexpat1 libzstd1 zlib1g libelf1t64 libstdc++6 libgcc-s1
	libinput10 libudev1 libseat1 libdisplay-info2 libsystemd0 libcap2
	libapparmor1 libselinux1 libdbus-1-3
	libva2 libva-drm2 libva-x11-2 libva-wayland2 libvdpau1
	libepoxy0 libgcrypt20 libgpg-error0 libxfont2
	libx11-6 libx11-xcb1 libxext6 libxfixes3 libxdamage1 libxrandr2
	libxxf86vm1 libxshmfence1 libxau6 libxdmcp6 libxrender1 libxi6
	libxtst6 libxcursor1 libxinerama1
	libxcb1 libxcb-dri2-0 libxcb-dri3-0 libxcb-glx0 libxcb-present0
	libxcb-sync1 libxcb-xfixes0 libxcb-shm0 libxcb-render0 libxcb-randr0
	libxcb-shape0 libxcb-icccm4 libxcb-composite0 libxcb-ewmh2 libxcb-res0
	libxcb-util1 libxcb-errors0 libxcb-cursor0 libxcb-xkb1 libxcb-keysyms1
	patchelf xwayland
)

build_packages=(
	build-essential meson ninja-build cmake pkg-config python3 git curl
	ca-certificates patch xz-utils unzip zip file binutils dpkg-dev fakeroot
	libpipewire-0.3-dev libdrm-dev libgbm-dev libegl-dev libgles-dev
	wayland-protocols libwayland-dev libxkbcommon-dev libxkbcommon-x11-dev
	libinput-dev libudev-dev libseat-dev libdisplay-info-dev libpixman-1-dev
	hwdata libxcb1-dev libxcb-render0-dev libxcb-randr0-dev libxcb-xfixes0-dev
	libxcb-icccm4-dev libxcb-composite0-dev libxcb-ewmh-dev
	libxcb-shape0-dev libxcb-shm0-dev libxcb-sync-dev libxcb-present-dev
	libxcb-res0-dev libpango1.0-dev libcairo2-dev libglib2.0-dev
	libpng-dev librsvg2-dev libxml2-dev gettext xkb-data xwayland
	libxcb-errors-dev libxfixes-dev libarchive-dev libva-dev libvdpau-dev
	libx11-dev libxext-dev libxdamage-dev libxrandr-dev libxxf86vm-dev
	libxshmfence-dev libxcb-glx0-dev libxcb-dri2-0-dev libxcb-dri3-dev
	libxcb-xkb-dev libx11-xcb-dev
)

preflight() {
	local id version_id path
	# shellcheck disable=SC1091
	source /etc/os-release
	[[ ${ID:-} == debian && ${VERSION_ID:-} == 13 ]] ||
		die 'requires Debian 13 (trixie) arm64'
	[ "$(dpkg --print-architecture)" = arm64 ] ||
		die "requires arm64 (got $(dpkg --print-architecture))"
	[ "$(id -u)" -eq 0 ] || die 'must run as root inside the chroot'
	[ "$PREFIX" = / ] || die 'the portable recipe builds the chroot root (PREFIX=/)'
	[ -d "$MESA_SRC" ] && [ -f "$MESA_SRC/meson.build" ] ||
		die "MESA_SRC missing or incomplete: $MESA_SRC"
	for path in \
		"$TREE/Debian13_v5/wlroots.patch" \
		"$TREE/Debian13_v5/labwc.patch" \
		"$TREE/Debian13_v5/xwayland.patch" \
		"$TREE/anland_backend/anland.c" \
		"$ROOT/producers/common/latest-source.sh" \
		"$ROOT/CMakeLists.txt" \
		"$ROOT/libdisplay_producer/display_producer.h" \
		"$SCRIPT_DIR/anland-env.sh" \
		"$SCRIPT_DIR/startup.sh" \
		"$SCRIPT_DIR/startlabwc-anland.sh" \
		"$SCRIPT_DIR/fixups.py" \
		"$SCRIPT_DIR/sources.conf"; do
		[ -f "$path" ] || die "missing recipe input: $path"
	done
	[[ $JOBS =~ ^[1-9][0-9]*$ ]] || die 'JOBS must be a positive integer'
}

configure_apt() {
	log 'Configure Debian 13 apt sources (deb + deb-src)'
	rm -f /etc/apt/sources.list.d/debian.sources
	cat > /etc/apt/sources.list <<'SOURCES'
deb https://deb.debian.org/debian trixie main
deb-src https://deb.debian.org/debian trixie main
deb https://deb.debian.org/debian trixie-updates main
deb-src https://deb.debian.org/debian trixie-updates main
deb https://deb.debian.org/debian-security trixie-security main
deb-src https://deb.debian.org/debian-security trixie-security main
SOURCES
	run apt-get update
}

install_packages() {
	log 'Install runtime packages'
	run apt-get install -y --no-install-recommends "${runtime_packages[@]}"
	log 'Install build dependencies'
	run apt-get install -y --no-install-recommends "${build_packages[@]}"
	log 'Install Mesa and Xwayland source build dependencies'
	run apt-get build-dep -y mesa
	run apt-get build-dep -y xwayland
	run apt-get clean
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
	local name="$1" archive tree
	archive="$WORKDIR/downloads/${tar_url[$name]##*/}"
	tree="$WORKDIR/src/$name"
	run mkdir -p "$WORKDIR/downloads" "$WORKDIR/src"
	if [ ! -f "$archive" ]; then
		run curl -fL --retry 3 -o "$archive.part" "${tar_url[$name]}"
		printf '%s  %s\n' "${tar_sha[$name]}" "$archive.part" |
			sha256sum -c --status - || die "checksum mismatch: $name"
		run mv "$archive.part" "$archive"
	fi
	printf '%s  %s\n' "${tar_sha[$name]}" "$archive" |
		sha256sum -c --status - || die "checksum mismatch: $name"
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
	run rm -rf "$WORKDIR/build/display_producer"
	run cmake -S "$ROOT" -B "$WORKDIR/build/display_producer" -G Ninja \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX="$ROOTFS/usr" \
		-DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_INSTALL_INCLUDEDIR=include \
		-DBUILD_TESTING=OFF
	run cmake --build "$WORKDIR/build/display_producer" \
		--target display_producer --parallel "$JOBS"
	run cmake --install "$WORKDIR/build/display_producer/libdisplay_producer"
	run ldconfig
}

build_wlroots() {
	local tree="$1" build="$WORKDIR/build/wlroots"
	log 'Build wlroots 0.18.2 (Anland external swapchain)'
	apply_patch "$tree" "$TREE/Debian13_v5/wlroots.patch"
	run rm -rf "$build"
	run meson setup "$build" "$tree" \
		--prefix="$ROOTFS/usr" --libdir=lib --buildtype=release \
		--wrap-mode=nodownload \
		-Dexamples=false -Dbackends=drm,libinput -Drenderers=gles2 \
		-Dallocators=gbm -Dsession=enabled -Dxwayland=enabled \
		-Dlibliftoff=disabled -Dcolor-management=disabled -Dwerror=false
	run meson compile -C "$build" -j "$JOBS"
	run meson install -C "$build" --no-rebuild
	run ldconfig
}

build_labwc() {
	local tree="$1" build="$WORKDIR/build/labwc"
	log 'Build labwc 0.8.3 with the Anland backend'
	apply_patch "$tree" "$TREE/Debian13_v5/labwc.patch"
	run mkdir -p "$tree/src/anland_backend"
	run cp "$TREE/anland_backend"/*.[ch] "$tree/src/anland_backend/"
	run rm -rf "$build"
	run meson setup "$build" "$tree" \
		--prefix="$ROOTFS/usr" --libdir=lib --buildtype=release \
		--wrap-mode=nodownload \
		-Danland=enabled -Dxwayland=enabled -Dman-pages=disabled \
		-Dicon=disabled -Dsvg=disabled -Dnls=disabled -Dtest=disabled \
		-Dc_link_args="-Wl,-rpath,\$ORIGIN/../lib -Wl,--enable-new-dtags"
	run meson compile -C "$build" -j "$JOBS"
	run meson install -C "$build" --no-rebuild
	run ldconfig
}

install_scripts() {
	log 'Install portable launchers and documentation'
	run mv "$ROOTFS/usr/bin/labwc" "$ROOTFS/usr/bin/labwc.bin"
	run install -m755 "$SCRIPT_DIR/startup.sh" "$ROOTFS/usr/bin/labwc"
	run install -m755 "$SCRIPT_DIR/startlabwc-anland.sh" "$ROOTFS/usr/bin/startlabwc-anland"
	run install -m755 "$SCRIPT_DIR/anland-env.sh" "$ROOTFS/usr/bin/anland-env"
	run mkdir -p "$ROOTFS/usr/share/wayland-sessions" "$ROOTFS/usr/share/doc/labwc-portable"
	cat > "$ROOTFS/usr/share/wayland-sessions/labwc.desktop" <<'DESKTOP'
[Desktop Entry]
Name=labwc (Anland)
Comment=labwc on an Anland Android surface (portable Debian 13 prefix)
Exec=startlabwc-anland
Type=Application
DesktopNames=labwc
DESKTOP
	run install -m644 "$SCRIPT_DIR/README.md" "$ROOTFS/usr/share/doc/labwc-portable/README"
	{
		echo 'labwc-portable bundles the following upstream components:'
		for f in "$ROOT/LICENSE" "$WORKDIR/src/wlroots/LICENSE" "$WORKDIR/src/labwc/COPYING"; do
			[ -f "$f" ] || continue
			printf '\n===== %s =====\n\n' "$f"
			cat "$f"
		done
		for f in "$MESA_SRC/LICENSE" "$MESA_SRC/COPYING" "$MESA_SRC/docs/license.rst"; do
			[ -f "$f" ] || continue
			printf '\n===== %s =====\n\n' "$f"
			cat "$f"
		done
	} > "$ROOTFS/usr/share/doc/labwc-portable/copyright"
}

build_xwayland() {
	local patch="$TREE/Debian13_v5/xwayland.patch" result tree version out changes listing file
	log 'Build patched Xwayland from Debian source'
	# shellcheck source=../../common/latest-source.sh
	source "$ROOT/producers/common/latest-source.sh"
	result=$(anland_prepare_latest_apt_source xwayland "$WORKDIR/xwayland" "$patch" 0) ||
		die 'cannot prepare Xwayland source'
	IFS=$'\t' read -r tree version <<< "$result"
	out=$(dirname -- "$tree") || die 'cannot resolve Xwayland output directory'
	log "Build Xwayland $version"
	(
		cd "$tree" || exit 1
		env -u PKG_CONFIG_PATH -u PKG_CONFIG_LIBDIR -u CMAKE_PREFIX_PATH \
			-u LD_LIBRARY_PATH -u DESTDIR \
			DEB_BUILD_OPTIONS="nocheck nodwz parallel=$JOBS" \
			dpkg-buildpackage -b -uc -us
	) || die 'dpkg-buildpackage xwayland failed'
	changes="$out/xwayland_${version#*:}_arm64.changes"
	[ -s "$changes" ] || die "missing Xwayland changes file: $changes"
	listing=$(awk '/^Files:/ {in_files=1; next} in_files && /^[^ ]/ {exit}
		in_files && $5 ~ /\.deb$/ {print $5}' "$changes") ||
		die 'cannot read Xwayland package list'
	while IFS= read -r file; do
		[ -n "$file" ] || continue
		case "$file" in *-dbgsym*|*-dbg*) continue ;; esac
		run dpkg-deb -x "$out/$file" "$PREFIX"
	done <<< "$listing"
	[ -x "$ROOTFS/usr/bin/Xwayland" ] || die 'patched Xwayland binary missing'
	printf '%s\n' "$version" > "$WORKDIR/xwayland.version"
	run ldconfig
}

build_mesa() {
	local src="$WORKDIR/src/mesa" build="$WORKDIR/build/mesa"
	log 'Build Mesa (Freedreno/Turnip kgsl, EGL/GLES/GLX/GBM/VA) from mesa-for-android-container'
	run rm -rf "$src" "$build"
	run mkdir -p "$src"
	run cp -a "$MESA_SRC/." "$src/"
	run meson setup "$build" "$src" \
		--prefix="$ROOTFS/usr" --buildtype=release \
		-Dplatforms=x11,wayland \
		-Dgallium-drivers=freedreno,zink,virgl,llvmpipe \
		-Dgallium-va=enabled \
		-Dtermux-va-bridge=enabled \
		-Dtermux-va-wayland-shim=enabled \
		-Dvideo-codecs=all \
		-Dgallium-mediafoundation=disabled \
		-Dvulkan-drivers=freedreno \
		-Dvulkan-layers= \
		-Degl=enabled -Dgles2=enabled -Dglvnd=enabled -Dglx=dri \
		-Dlibunwind=disabled -Dintel-rt=disabled -Dmicrosoft-clc=disabled \
		-Dvalgrind=disabled -Dgles1=disabled -Dfreedreno-kmds=kgsl
	run ninja -C "$build" -j "$JOBS"
	run meson install -C "$build" --no-rebuild
	printf '%s\n' "$(tr -d '[:space:]' < "$src/VERSION")" > "$WORKDIR/mesa.version"
	run rm -rf "$build"
	run ldconfig
}

# Mark everything auto, then keep only the runtime closure: the explicit
# runtime packages, the packages behind every DT_NEEDED library and the
# packages owning dlopen'd DRI/GBM/PipeWire/XKB/Vulkan/EGL assets.
prune_packages() {
	log 'Prune build-only packages'
	python3 - "$PREFIX" "${runtime_packages[@]}" > "$WORKDIR/keep-packages" <<'KEEP_PY'
import glob
import os
import subprocess
import sys

prefix = sys.argv[1]
runtime = sys.argv[2:]
usr = os.path.join(prefix, "usr")


def query(args):
    return subprocess.run(args, text=True, capture_output=True)


def package_of(path):
    for candidate in (path, os.path.realpath(path)):
        result = query(["dpkg-query", "-S", candidate])
        if result.returncode == 0:
            for line in result.stdout.splitlines():
                if line.startswith(("diversion by ", "local diversion ")):
                    continue
                if ":" in line:
                    return line.split(":", 1)[0].split(",")[0].strip()
    return None


ldconfig = query(["ldconfig", "-p"]).stdout
soname_to_path = {}
for line in ldconfig.splitlines():
    if "=>" not in line:
        continue
    left, path = line.split("=>", 1)
    soname = left.strip().split(" ")[0]
    soname_to_path.setdefault(soname, path.strip())

keep = set(runtime)
keep.update({"apt", "dpkg", "bash", "coreutils", "procps", "patchelf", "python3", "libc-bin", "usr-is-merged"})

# Walk the DT_NEEDED closure of the runtime entry points and of the custom
# binaries/libraries built by this recipe.  Build-only tools (gcc, meson,
# python, rust, llvm tools) are deliberately not seeded, so their packages can
# be pruned by apt-get autoremove.
seeds = [
    usr + "/bin/labwc.bin",
    usr + "/bin/Xwayland",
    usr + "/bin/foot",
    usr + "/bin/fuzzel",
    usr + "/bin/pipewire",
    usr + "/bin/wireplumber",
    usr + "/bin/pipewire-pulse",
    usr + "/bin/dbus-daemon",
    usr + "/bin/dbus-launch",
    usr + "/bin/dbus-run-session",
    usr + "/lib/libwlroots-0.18.so",
    usr + "/lib/libdisplay_producer.so",
]
for pattern in (
    "lib/aarch64-linux-gnu/libEGL_mesa.so*",
    "lib/aarch64-linux-gnu/libGLX_mesa.so*",
    "lib/aarch64-linux-gnu/libgbm.so*",
    "lib/aarch64-linux-gnu/libgallium-*.so",
    "lib/aarch64-linux-gnu/libvulkan_freedreno.so",
    "lib/aarch64-linux-gnu/libvulkan.so*",
    "lib/aarch64-linux-gnu/libEGL.so*",
    "lib/aarch64-linux-gnu/libGLESv2.so*",
    "lib/aarch64-linux-gnu/libGLX.so*",
    "lib/aarch64-linux-gnu/libGL.so*",
    "lib/aarch64-linux-gnu/libOpenGL.so*",
    "lib/aarch64-linux-gnu/libvulkan_lvp.so*",
    "lib/aarch64-linux-gnu/libtva_drm_shim*.so",
    "lib/aarch64-linux-gnu/dri/*",
    "lib/aarch64-linux-gnu/gbm/*",
    "lib/aarch64-linux-gnu/pipewire-0.3/*",
    "lib/aarch64-linux-gnu/spa-0.2/*",
    "lib/aarch64-linux-gnu/alsa-lib/*",
):
    seeds.extend(glob.glob(os.path.join(usr, pattern)))

visited = set()


def visit(path):
    path = os.path.normpath(path)
    if path in visited or not os.path.isfile(path):
        return
    visited.add(path)
    package = package_of(path)
    if package:
        keep.add(package)
    for name in query(["patchelf", "--print-needed", path]).stdout.split():
        target = soname_to_path.get(name)
        if target:
            visit(os.path.realpath(target))


for seed in seeds:
    visit(seed)

# dlopen'd modules and data trees are not always reachable through DT_NEEDED;
# keep the packages owning these runtime directories.
for relative in (
    "usr/lib/aarch64-linux-gnu/dri",
    "usr/lib/aarch64-linux-gnu/gbm",
    "usr/lib/aarch64-linux-gnu/pipewire-0.3",
    "usr/lib/aarch64-linux-gnu/spa-0.2",
    "usr/lib/aarch64-linux-gnu/alsa-lib",
    "usr/lib/aarch64-linux-gnu/wireplumber-0.5",
    "usr/lib/wireplumber-0.5",
    "usr/lib/aarch64-linux-gnu/gstreamer-1.0",
    "usr/share/vulkan",
    "usr/share/glvnd",
    "usr/share/X11/xkb",
    "usr/share/fonts",
    "usr/share/pipewire",
    "usr/share/wireplumber",
    "usr/share/drirc.d",
    "etc/fonts",
    "etc/xdg",
    "usr/share/dbus-1",
    "usr/libexec",
):
    base = os.path.join(prefix, relative)
    if not os.path.isdir(base):
        continue
    for dirpath, _dirnames, filenames in os.walk(base):
        for name in filenames:
            package = package_of(os.path.join(dirpath, name))
            if package:
                keep.add(package)

print("\n".join(sorted(keep)))
KEEP_PY
	dpkg-query -W -f='${Package}\n' | xargs -r apt-mark auto >/dev/null 2>&1 || true
	while IFS= read -r package; do
		[ -n "$package" ] || continue
		if dpkg-query -W -f='${Status}' "$package" 2>/dev/null |
			grep -q 'install ok installed'; then
			apt-mark manual "$package" >/dev/null 2>&1 || true
		fi
	done < "$WORKDIR/keep-packages"
	run apt-get autoremove --purge -y
	run apt-get clean
}

clean_files() {
	log 'Prune build-only files, docs and caches'
	rm -rf \
		"$ROOTFS/usr/include" \
		"$ROOTFS/usr/lib/gcc" \
		"$ROOTFS"/usr/lib/llvm-* \
		"$ROOTFS/usr/lib/rustlib" \
		"$ROOTFS/usr/share/rust" \
		"$ROOTFS/usr/share/cargo" \
		"$ROOTFS/usr/share/wayland-protocols" \
		"$ROOTFS/usr/share/gir-1.0" \
		"$ROOTFS/usr/share/vala" \
		"$ROOTFS/usr/share/gtk-doc" \
		"$ROOTFS/usr/share/help" \
		"$ROOTFS/usr/share/man" \
		"$ROOTFS/usr/share/info" \
		"$ROOTFS/usr/share/cmake-"* \
		"$ROOTFS/usr/share/meson" \
		"$ROOTFS/usr/lib/pkgconfig" \
		"$ROOTFS/usr/lib/aarch64-linux-gnu/pkgconfig" \
		"$ROOTFS/usr/share/pkgconfig" \
		"$ROOTFS"/usr/lib/git-core \
		"$ROOTFS/usr/share/git-core" \
		"$ROOTFS"/var/lib/apt/lists/* \
		"$ROOTFS"/var/cache/apt/* \
		"$ROOTFS"/var/cache/debconf/* \
		"$ROOTFS"/var/log/* \
		"$ROOTFS"/tmp/* \
		"$ROOTFS"/root/* \
		"$ROOTFS"/home/* \
		"$ROOTFS/var/lib/apt/lists" \
		"$ROOTFS/var/cache/apt"
	find "$ROOTFS/usr/lib" -maxdepth 1 -name '*.a' -delete 2>/dev/null || true
	find "$ROOTFS/usr/lib" -maxdepth 1 -xtype l -delete 2>/dev/null || true
	find "$ROOTFS/usr/bin" "$ROOTFS/usr/sbin" "$ROOTFS/etc/alternatives" \
		-maxdepth 1 -xtype l -delete 2>/dev/null || true
	find "$ROOTFS/usr/share/doc" -path "$ROOTFS/usr/share/doc/labwc-portable" -prune -o \
		-type f ! -name 'copyright' -delete 2>/dev/null || true
	find "$ROOTFS/usr/share/doc" -path "$ROOTFS/usr/share/doc/labwc-portable" -prune -o \
		-type l -delete 2>/dev/null || true
	rm -f "$ROOTFS/etc/resolv.conf" "$ROOTFS/etc/hostname" "$ROOTFS/etc/machine-id"
	rm -rf "$ROOTFS/boot"/* "$ROOTFS/media"/* "$ROOTFS/mnt"/* "$ROOTFS/opt"/* "$ROOTFS/srv"/* 2>/dev/null || true
}

smoke_test() {
	local loader="$ROOTFS/lib/ld-linux-aarch64.so.1" name bin
	log 'Smoke test the portable prefix'
	[ -x "$loader" ] || die "bundled loader missing: $loader"
	"$loader" --version | head -n 1 || true
	export XDG_RUNTIME_DIR="$WORKDIR/smoke-xdg"
	export PATH="$ROOTFS/bin:$ROOTFS/usr/bin:$PATH"
	run "$ROOTFS/usr/bin/labwc" --version
	run "$ROOTFS/usr/bin/labwc" --help >/dev/null
	run "$ROOTFS/usr/bin/Xwayland" -version >/dev/null
	run "$ROOTFS/usr/bin/foot" --version
	run "$ROOTFS/usr/bin/fuzzel" --version
	run "$ROOTFS/usr/bin/pipewire" --version
	run "$ROOTFS/usr/bin/wireplumber" --version
	run "$ROOTFS/usr/bin/dbus-daemon" --version
	"$ROOTFS/usr/bin/anland-env" /usr/bin/env > "$WORKDIR/anland-env.out"
	for key in PREFIX XDG_RUNTIME_DIR XKB_CONFIG_ROOT ANLAND_SOCKET ANLAND_DRM_DEVICE; do
		grep -q "^$key=" "$WORKDIR/anland-env.out" ||
			die "anland-env did not export $key"
	done
	grep -q "^PREFIX=$PREFIX\$" "$WORKDIR/anland-env.out" ||
		die 'anland-env computed an unexpected PREFIX'
	grep -q "^XKB_CONFIG_ROOT=$ROOTFS/usr/share/X11/xkb\$" "$WORKDIR/anland-env.out" ||
		die 'anland-env set an unexpected XKB_CONFIG_ROOT'
	for target in "$ROOTFS/usr/bin/labwc.bin" \
		"$ROOTFS/usr/libexec/labwc-portable/Xwayland" \
		"$ROOTFS/usr/libexec/labwc-portable/foot" \
		"$ROOTFS/usr/libexec/labwc-portable/pipewire" \
		"$ROOTFS/usr/libexec/labwc-portable/wireplumber"; do
		[ -e "$target" ] || continue
		listing=$("$loader" --inhibit-cache --list "$target" 2>&1 || true)
		if printf '%s\n' "$listing" | grep -q 'not found'; then
			printf '%s\n' "$listing" >&2
			die "unresolved library in $target"
		fi
	done
	for name in libwlroots-0.18.so libdisplay_producer.so libvulkan_freedreno.so; do
		[ -e "$ROOTFS/usr/lib/$name" ] || die "missing flat library: $name"
	done
	run python3 "$SCRIPT_DIR/fixups.py" verify --prefix "$PREFIX"
}

write_info() {
	local glibc_version
	glibc_version=$(dpkg-query -W -f='${Version}' libc6 2>/dev/null || echo unknown)
	run mkdir -p "$ARTIFACTS_DIR"
	{
		echo "version=$VERSION"
		echo "labwc_version=$LABWC_VERSION"
		echo "wlroots_version=$WLROOTS_VERSION"
		echo "mesa_version=$(cat "$WORKDIR/mesa.version")"
		echo "xwayland_version=$(cat "$WORKDIR/xwayland.version")"
		echo "glibc_version=$glibc_version"
		echo "loader=ld-linux-aarch64.so.1"
	} > "$ARTIFACTS_DIR/build-info"
	cat "$ARTIFACTS_DIR/build-info"
}

main() {
	[ $# -eq 0 ] || die 'use environment variables, not arguments'
	preflight
	run mkdir -p "$WORKDIR" "$ARTIFACTS_DIR"
	configure_apt
	install_packages
	load_sources
	log 'Fetch pinned wlroots/labwc sources'
	local wlroots_tree labwc_tree
	wlroots_tree=$(fetch_tar_source wlroots) || die 'fetch wlroots'
	labwc_tree=$(fetch_tar_source labwc) || die 'fetch labwc'
	build_producer
	build_wlroots "$wlroots_tree"
	build_labwc "$labwc_tree"
	install_scripts
	build_xwayland
	build_mesa
	prune_packages
	clean_files
	log 'Apply portable prefix fixups'
	run python3 "$SCRIPT_DIR/fixups.py" flatten --prefix "$PREFIX"
	run ldconfig
	run python3 "$SCRIPT_DIR/fixups.py" wrappers --prefix "$PREFIX"
	run python3 "$SCRIPT_DIR/fixups.py" rpath --prefix "$PREFIX"
	run python3 "$SCRIPT_DIR/fixups.py" icd --prefix "$PREFIX"
	run python3 "$SCRIPT_DIR/fixups.py" symlinks --prefix "$PREFIX"
	smoke_test
	write_info
	log "Done. Portable prefix ready: $PREFIX"
}

main "$@"
