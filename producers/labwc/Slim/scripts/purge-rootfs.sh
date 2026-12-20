#!/bin/sh
# Strip the Debian 13 slim image down to a busybox-based labwc rootfs.
#
# Runs inside the Docker build after apt packages, the prebuilt Anland labwc /
# Xwayland debs, the Mesa release overlay and the POSIX launcher scripts are in
# place.  Package managers, bash/coreutils, docs and build-only data are
# removed; busybox supplies ls/mkdir/ps/... via `busybox --install -s /usr/bin`.
set -eu

BB=/usr/bin/busybox
[ -x "$BB" ] || { echo "purge-rootfs: $BB missing" >&2; exit 1; }

echo '==> remove non-runtime packages'
# Protect the audio/desktop runtime metapackages from apt's automatic removal:
# pipewire-pulse/pipewire-audio/libcanberra-pulse/dconf-gsettings-backend were
# installed as a dependency chain and some apt versions mark them auto.
apt-mark manual 	pipewire pipewire-bin pipewire-pulse pipewire-alsa pipewire-audio \
	pipewire-libcamera wireplumber libcanberra-pulse libspa-0.2-libcamera \
	libcamera0.4 dconf-gsettings-backend dbus-x11 \
	xserver-common libdecor-0-0 libxcvt0 libtirpc3t64 >/dev/null 2>&1 || true

# These are not needed at runtime and are not Essential; apt resolves and
# autoremoves their dependency chains.
# debconf/perl are left installed during the apt phase (libpam-modules
# PreDepends debconf) and stripped file-by-file below.
unwanted="
	apt-transport-https ca-certificates openssl gpgv
	python3 python3-minimal python3.13 python3.13-minimal
	systemd systemd-sysv systemd-timesyncd systemd-resolved udev
	psmisc pciutils usbutils
	xz-utils bzip2 unzip zip patch less nano vim vim-tiny vim-common vim-runtime
	file binutils gcc g++ make git curl wget
	iproute2 iputils-ping isc-dhcp-client openssh-client
	libcamera-tools
"
list=""
for pkg in $unwanted; do
	if dpkg-query -W -f='${Status}' "$pkg" 2>/dev/null | grep -q 'install ok installed'; then
		list="$list $pkg"
	fi
done
echo "purge list:$list"
if [ -n "$list" ]; then
	apt-get purge -y $list
fi
apt-get autoremove --purge -y
apt-get clean
rm -rf /var/lib/apt/lists/*

# Remove the files of packages that are Essential/Required (so apt cannot
# purge them) but are replaced by busybox or not needed at runtime.
strip_pkg() {
	pkg=$1
	if ! dpkg-query -W -f='${Status}' "$pkg" 2>/dev/null | $BB grep -q 'install ok installed'; then
		return 0
	fi
	echo "  strip $pkg"
	dpkg -L "$pkg" 2>/dev/null | while IFS= read -r f; do
		case "$f" in
		""|/.|/..|/|/bin|/sbin|/usr|/usr/bin|/usr/sbin|/usr/lib|/usr/lib/aarch64-linux-gnu|/usr/libexec|/usr/share|/etc|/etc/alternatives|/var) ;;
		*) $BB rm -rf "$f" ;;
		esac
	done
}

echo '==> strip bash/coreutils/apt/dpkg and other base utilities'
for pkg in \
	bash coreutils findutils grep sed mawk gawk tar gzip diffutils \
	debianutils hostname util-linux util-linux-extra bsdutils mount \
	login passwd adduser perl-base perl \
	procps psmisc systemd systemd-sysv udev \
	debconf debconf-i18n ca-certificates openssl gpgv \
	python3 python3-minimal python3.13 python3.13-minimal \
	xz-utils bzip2 unzip zip patch less nano vim vim-tiny vim-common vim-runtime \
	file binutils git curl wget iproute2 iputils-ping isc-dhcp-client \
	openssh-client pciutils usbutils; do
	strip_pkg "$pkg"
done

# Remaining debconf/perl/python packages were kept during apt and are stripped
# here; libpam-modules may still list debconf as a PreDepends, but no package
# manager runs after this point.
for pkg in $(dpkg-query -W -f='${Package}\n' 2>/dev/null | $BB grep -E '^(perl|libperl|debconf|python3)'); do
	strip_pkg "$pkg"
done

# dash is Essential for /bin/sh while apt/dpkg still run; strip it near the end
# and let busybox provide /bin/sh via its sh applet.
strip_pkg dash
$BB rm -f /usr/bin/dash /usr/bin/sh

# Remove dpkg first while dpkg-query is still available, then delete the
# apt/libapt files explicitly (apt is only needed by this build, never at
# runtime).
strip_pkg dpkg
$BB rm -rf /usr/bin/dpkg* /usr/sbin/dpkg* /usr/bin/apt* /usr/sbin/apt*
$BB rm -rf \
	/usr/bin/apt /usr/bin/apt-* /usr/sbin/apt* \
	/usr/lib/apt /usr/lib/dpkg /usr/lib/aarch64-linux-gnu/libapt* \
	/usr/share/apt /usr/share/dpkg /etc/apt /etc/dpkg \
	/var/lib/apt /var/lib/dpkg /etc/cron.daily/dpkg /etc/cron.daily/apt-compat \
	/etc/logrotate.d/dpkg /etc/logrotate.d/apt

# These are now removed explicitly (no dpkg-query needed): init-system-helpers,
# PAM stack/helpers, sqv, and remaining dpkg/update-rc.d leftovers.  The
# session is started directly by startlabwc-anland and uses neither PAM nor a
# system/sysv init stack.
$BB rm -rf \
	/usr/bin/deb-systemd-helper /usr/bin/deb-systemd-invoke /usr/bin/sqv \
	/usr/sbin/invoke-rc.d /usr/sbin/service /usr/sbin/update-rc.d \
	/usr/sbin/policy-rc.d /usr/sbin/faillock /usr/sbin/unix_chkpwd \
	/usr/sbin/unix_update /usr/sbin/pam_* /usr/sbin/mkhomedir_helper \
	/usr/sbin/pwhistory_helper /usr/sbin/pam-auth-update \
	/usr/sbin/update-passwd /usr/sbin/fstab-decode /usr/sbin/killall5 \
	/usr/sbin/start-stop-daemon \
	/usr/lib/aarch64-linux-gnu/security /usr/lib/aarch64-linux-gnu/libpam* \
	/usr/libexec/dpkg /etc/pam.d /etc/security /etc/init.d \
	/etc/rc0.d /etc/rc1.d /etc/rc2.d /etc/rc3.d /etc/rc4.d /etc/rc5.d /etc/rc6.d /etc/rcS.d \
	/etc/systemd /usr/share/pam /usr/share/pam-configs /usr/share/pam-* \
	/usr/share/bug /usr/share/lintian /usr/share/init-system-helpers \
	/var/lib/pam

echo '==> remove package databases, docs, locales, caches'
$BB rm -rf \
	/usr/lib/apt /usr/lib/dpkg /usr/share/apt /usr/share/dpkg /usr/share/debconf \
	/var/lib/apt /var/lib/dpkg /var/lib/systemd /var/lib/ucf /var/lib/polkit-1 \
	/etc/apt /etc/dpkg /etc/debconf.conf /etc/ssl /usr/lib/ssl \
	/usr/share/doc /usr/share/man /usr/share/info /usr/share/locale /usr/share/i18n \
	/usr/include /usr/src /usr/share/gir-1.0 /usr/share/vala /usr/share/gtk-doc \
	/usr/share/help /usr/share/cmake-* /usr/share/meson /usr/share/pkgconfig \
	/usr/lib/pkgconfig /usr/lib/aarch64-linux-gnu/pkgconfig /usr/share/wayland-protocols \
	/usr/share/perl* /usr/lib/aarch64-linux-gnu/perl* /usr/share/python* /usr/lib/python3* \
	/usr/share/bash-completion /usr/share/vim /usr/share/nano /usr/share/zsh /usr/share/fish \
	/usr/lib/gcc /usr/lib/llvm-* /usr/lib/rustlib /usr/share/rust /usr/share/cargo \
	/usr/share/git-core /usr/lib/git-core /usr/lib/systemd /usr/share/systemd \
	/usr/lib/udev /usr/share/initramfs-tools /usr/share/keyrings /usr/share/ca-certificates \
	/usr/share/consolefonts /usr/share/polkit-1 /usr/lib/polkit-1 \
	/usr/lib/aarch64-linux-gnu/security /etc/pam.d /etc/security \
	/usr/lib/aarch64-linux-gnu/engines-3 /usr/lib/aarch64-linux-gnu/ossl-modules \
	/etc/init.d /etc/rc0.d /etc/rc1.d /etc/rc2.d /etc/rc3.d /etc/rc4.d /etc/rc5.d /etc/rc6.d /etc/rcS.d \
	/etc/systemd /etc/udev /etc/skel /etc/bash.bashrc /etc/profile.d \
	/var/cache/apt /var/cache/debconf /var/cache/fontconfig /var/cache/ldconfig \
	/var/backups /var/spool /var/log/* /run/* /tmp/* /root/* /home/* \
	/boot/* /media/* /mnt/* /opt/* /srv/* /etc/machine-id

# Docker/container artifacts and bash-based libc helpers are not useful here.
$BB rm -f /.dockerenv /dev/console /usr/bin/ldd /usr/bin/pldd /usr/bin/mesa-overlay-control.py

echo '==> prune distro Mesa leftovers'
# The latest Mesa release overlay is authoritative for kgsl/Freedreno.  Drop
# the older Debian libgallium and non-freedreno Vulkan ICD/library files that
# would otherwise remain unused.
$BB rm -f /usr/lib/aarch64-linux-gnu/libgallium-25*
for f in /usr/lib/aarch64-linux-gnu/libvulkan_*.so; do
	[ -e "$f" ] || continue
	case "$f" in *freedreno*) ;; *) $BB rm -f "$f" ;; esac
done
for f in /usr/share/vulkan/icd.d/*; do
	[ -e "$f" ] || continue
	case "$f" in *freedreno*) ;; *) $BB rm -f "$f" ;; esac
done
$BB rm -rf /usr/share/vulkan/implicit_layer.d /usr/share/vulkan/explicit_layer.d

echo '==> clean dangling symlinks'
for dir in /usr/bin /usr/sbin /etc/alternatives; do
	for f in "$dir"/*; do
		[ -L "$f" ] || continue
		[ -e "$f" ] || $BB rm -f "$f"
	done
done

if [ -x /usr/bin/ldconfig ]; then
	/usr/bin/ldconfig 2>/dev/null || true
fi

echo '==> busybox --install -s /usr/bin'
$BB --install -s /usr/bin 2>/dev/null || true
# Debian's busybox includes dpkg/dpkg-deb applets; the minimal rootfs must not
# expose a package manager, so drop those applet links again.
$BB rm -f /usr/bin/dpkg /usr/bin/dpkg-deb

# Drop the CLI helpers requested for the minimal rootfs.  This runs after
# busybox --install so applet links such as clear/tput cannot reappear; only
# the SPA .so plugins (not /usr/bin/spa-*) are removed, keeping PipeWire's
# plugin modules intact.
echo '==> remove selected CLI helpers'
$BB rm -f \
	/usr/bin/clear /usr/bin/tabs /usr/bin/tic /usr/bin/toe /usr/bin/tput \
	/usr/bin/tset /usr/bin/tzselect \
	/usr/bin/foot /usr/bin/footclient /usr/bin/fuzzel \
	/usr/bin/dbus-launch /usr/bin/dbus-run-session /usr/bin/dbus-monitor \
	/usr/bin/dbus-send /usr/bin/dbus-update-activation-environment \
	/usr/bin/pw-dot /usr/bin/pw-dump /usr/bin/pw-mon /usr/bin/pw-profiler \
	/usr/bin/pw-top /usr/bin/pw-reserve /usr/bin/pw-container \
	/usr/bin/pw-loopback /usr/bin/pw-mididump /usr/bin/pw-cat \
	/usr/bin/pw-config /usr/bin/pw-metadata \
	/usr/bin/spa-acp-tool /usr/bin/spa-inspect /usr/bin/spa-json-dump \
	/usr/bin/spa-monitor /usr/bin/spa-resample \
	/usr/bin/xkbbell /usr/bin/xkbevd /usr/bin/xkbprint /usr/bin/xkbvleds \
	/usr/bin/xkbwatch /usr/bin/update-mime-database /usr/bin/zdump \
	/usr/bin/fc-cat /usr/bin/fc-conflist /usr/bin/fc-list /usr/bin/fc-pattern \
	/usr/bin/fc-query /usr/bin/fc-scan /usr/bin/fc-validate

# The chroot needs these mountpoints/directories even when the rootfs tar is
# extracted without the host launcher.
$BB mkdir -p /dev /dev/dri /dev/pts /dev/shm /proc /sys /run /tmp /xdg_dir /var/lib/dbus

echo '==> verify minimal rootfs'
for applet in sh ls mkdir cat ps grep sed awk find mount ip; do
	if [ ! -e "/usr/bin/$applet" ]; then
		echo "purge-rootfs: missing busybox applet /usr/bin/$applet" >&2
		exit 1
	fi
done
for gone in bash apt apt-get dpkg dpkg-query dpkg-deb deb-systemd-helper deb-systemd-invoke ldd dash; do
	if [ -e "/usr/bin/$gone" ]; then
		echo "purge-rootfs: unexpected /usr/bin/$gone" >&2
		exit 1
	fi
done
for gone in /usr/sbin/service /usr/sbin/update-rc.d /usr/sbin/faillock /usr/sbin/unix_chkpwd /usr/bin/sqv /usr/lib/aarch64-linux-gnu/libpam.so.0; do
	if [ -e "$gone" ]; then
		echo "purge-rootfs: unexpected $gone" >&2
		exit 1
	fi
done
for gone in clear tabs tic toe tput tset tzselect foot footclient fuzzel \
	dbus-launch dbus-run-session dbus-monitor dbus-send dbus-update-activation-environment \
	pw-dot pw-dump pw-mon pw-profiler pw-top pw-reserve pw-container pw-loopback pw-mididump \
	pw-cat pw-config pw-metadata spa-acp-tool spa-inspect spa-json-dump spa-monitor spa-resample \
	xkbbell xkbevd xkbprint xkbvleds xkbwatch update-mime-database zdump \
	fc-cat fc-conflist fc-list fc-pattern fc-query fc-scan fc-validate; do
	if [ -e "/usr/bin/$gone" ]; then
		echo "purge-rootfs: unexpected /usr/bin/$gone" >&2
		exit 1
	fi
done
for keep in fc-cache fc-match dbus-daemon pipewire pipewire-pulse wireplumber; do
	if [ ! -x "/usr/bin/$keep" ]; then
		echo "purge-rootfs: missing /usr/bin/$keep" >&2
		exit 1
	fi
done
spa_so="$($BB find /usr/lib/aarch64-linux-gnu/spa-0.2 -name '*.so' 2>/dev/null | $BB head -n 1)"
if [ -z "$spa_so" ]; then
	echo 'purge-rootfs: SPA .so plugins missing' >&2
	exit 1
fi
[ -x /usr/bin/labwc ] && [ -x /usr/bin/startlabwc-anland ] && [ -x /usr/bin/anland-env ] || {
	echo 'purge-rootfs: labwc launchers missing' >&2
	exit 1
}
echo '==> minimal rootfs ready'
