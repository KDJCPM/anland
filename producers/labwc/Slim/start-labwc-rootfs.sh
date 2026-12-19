#!/bin/sh
# Launch the minimal labwc chroot rootfs on the Anland display daemon.
#
# Usage: ./start-labwc-rootfs.sh [rootfs-dir] [args passed to labwc...]
#
# The host XDG runtime directory (default $HOME/Wayland) is bind-mounted at
# rootfs/xdg_dir; startlabwc-anland inside the chroot pins
# XDG_RUNTIME_DIR=/xdg_dir.  /run/display.sock and /dev/dri are bind-mounted so
# the Anland backend finds its socket and kgsl render node.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ $# -gt 0 ] && [ "${1#-}" = "$1" ]; then
	ROOTFS=$1
	shift
else
	ROOTFS="$here/rootfs"
fi
[ -d "$ROOTFS" ] || { echo "labwc-rootfs: rootfs not found: $ROOTFS" >&2; exit 1; }

if [ "$(id -u)" -eq 0 ]; then
	SUDO=
else
	SUDO=sudo
fi

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-$HOME/Wayland}"
mkdir -p "$XDG_RUNTIME_DIR"
mkdir -p "$ROOTFS/dev/dri" "$ROOTFS/dev/pts" "$ROOTFS/dev/shm" \
	"$ROOTFS/proc" "$ROOTFS/sys" "$ROOTFS/run" "$ROOTFS/xdg_dir"
touch "$ROOTFS/run/display.sock"

[ -e /run/display.sock ] || {
	echo "labwc-rootfs: /run/display.sock not found (start the Anland display daemon first)" >&2
	exit 1
}
[ -d /dev/dri ] || { echo "labwc-rootfs: /dev/dri not found" >&2; exit 1; }

# Record mounts in reverse order so cleanup unmounts them deepest-first.
mounted=""
mount_one() {
	target=$1
	shift
	$SUDO mount "$@" "$target"
	mounted="$target
$mounted"
}

cleanup() {
	printf '%s' "$mounted" | while IFS= read -r target; do
		[ -n "$target" ] || continue
		$SUDO umount -R "$target" 2>/dev/null ||
			$SUDO umount -l "$target" 2>/dev/null || true
	done
}
trap cleanup EXIT INT TERM

# /dev/fd and standard streams for the chroot.
[ -e "$ROOTFS/dev/fd" ] || ln -s /proc/self/fd "$ROOTFS/dev/fd"
[ -e "$ROOTFS/dev/stdin" ] || ln -s /proc/self/fd/0 "$ROOTFS/dev/stdin"
[ -e "$ROOTFS/dev/stdout" ] || ln -s /proc/self/fd/1 "$ROOTFS/dev/stdout"
[ -e "$ROOTFS/dev/stderr" ] || ln -s /proc/self/fd/2 "$ROOTFS/dev/stderr"

# Essential device nodes; /dev/dri is mounted explicitly as in the reference
# launch snippet.
for node in null zero full random urandom tty ptmx; do
	[ -e "$ROOTFS/dev/$node" ] || : > "$ROOTFS/dev/$node"
	mount_one "$ROOTFS/dev/$node" --bind "/dev/$node"
done
mount_one "$ROOTFS/dev/pts" --bind /dev/pts
mount_one "$ROOTFS/dev/shm" -t tmpfs -o mode=1777,size=256M tmpfs
mount_one "$ROOTFS/dev/dri" --bind /dev/dri
mount_one "$ROOTFS/proc" -t proc proc
mount_one "$ROOTFS/sys" --rbind /sys
$SUDO mount --make-rslave "$ROOTFS/sys" 2>/dev/null || true
mount_one "$ROOTFS/run/display.sock" --bind /run/display.sock
mount_one "$ROOTFS/xdg_dir" --bind "$XDG_RUNTIME_DIR"

$SUDO chroot "$ROOTFS" /bin/startlabwc-anland "$@"
