# Minimal labwc/Anland rootfs on Debian 13 slim.
#
# No programs are compiled here: the Anland-patched labwc and Xwayland .debs
# come from the anland-labwc-packages release, Mesa/EGL/Vulkan drivers come
# from the latest lfdevs/mesa-for-android-container release (debian_trixie
# asset), and everything else is installed from Debian 13 via apt.  The build
# context is prepared by .github/workflows/slim.yml:
#   debs/    labwc_*.deb, xwayland_*.deb
#   mesa/    extracted mesa-for-android-container debian_trixie asset
#   scripts/ POSIX launchers and purge-rootfs.sh
ARG DEBIAN_IMAGE=debian:13-slim
FROM ${DEBIAN_IMAGE}

ARG DEBIAN_FRONTEND=noninteractive
ENV DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8 LC_ALL=C.UTF-8

COPY debs/ /tmp/debs/
COPY mesa/ /tmp/mesa/
COPY scripts/ /tmp/scripts/

# Runtime packages only; no build tools and no compilers.  Mesa release files
# are overlaid below on top of Debian's mesa packages.
RUN set -eux; \
	apt-get update; \
	apt-get install -y --no-install-recommends \
		xkb-data hwdata fontconfig fonts-dejavu-core \
		dbus-x11 \
		pipewire pipewire-pulse pipewire-alsa wireplumber pipewire-audio \
		pipewire-libcamera libcanberra-pulse libcamera0.4 \
		libpipewire-0.3-0t64 libpipewire-0.3-modules \
		libspa-0.2-modules libspa-0.2-libcamera libwireplumber-0.5-0 \
		libglvnd0 libegl1 libgles2 libglx0 libopengl0 libgl1 libvulkan1 \
		libegl-mesa0 libgl1-mesa-dri libglx-mesa0 libgbm1 \
		mesa-libgallium mesa-vulkan-drivers \
		libllvm19 libdrm2 libdrm-common libdrm-amdgpu1 libdrm-etnaviv1 \
		libdrm-freedreno1 libdrm-intel1 libdrm-nouveau2 \
		libdrm-radeon1 libdrm-tegra0 \
		libwayland-client0 libwayland-server0 libwayland-egl1 libwayland-cursor0 \
		libxkbcommon0 libxkbcommon-x11-0 libxkbregistry0 \
		libpixman-1-0 libcairo2 libpango-1.0-0 libpangocairo-1.0-0 libpangoft2-1.0-0 \
		libglib2.0-0t64 libxml2 libpng16-16t64 libharfbuzz0b libfontconfig1 \
		libfreetype6 libfribidi0 libthai0 libdatrie1 libgraphite2-3 libpcre2-8-0 \
		libffi8 libexpat1 libzstd1 zlib1g libelf1t64 libstdc++6 libgcc-s1 \
		libinput10 libudev1 libseat1 libdisplay-info2 libsystemd0 libcap2 \
		libapparmor1 libselinux1 libdbus-1-3 \
		libva2 libva-drm2 libva-x11-2 libva-wayland2 libvdpau1 \
		libepoxy0 libgcrypt20 libgpg-error0 libxfont2 \
		libx11-6 libx11-xcb1 libxext6 libxfixes3 libxdamage1 libxrandr2 \
		libxxf86vm1 libxshmfence1 libxau6 libxdmcp6 libxrender1 libxi6 \
		libxtst6 libxcursor1 libxinerama1 \
		libxcb1 libxcb-dri2-0 libxcb-dri3-0 libxcb-glx0 libxcb-present0 \
		libxcb-sync1 libxcb-xfixes0 libxcb-shm0 libxcb-render0 libxcb-randr0 \
		libxcb-shape0 libxcb-icccm4 libxcb-composite0 libxcb-ewmh2 libxcb-res0 \
		libxcb-util1 libxcb-errors0 libxcb-cursor0 libxcb-xkb1 libxcb-keysyms1 \
		libasound2t64 libpulse0 libsndfile1 \
		xserver-common libdecor-0-0 libxcvt0 libtirpc3t64 \
		busybox; \
	apt-get install -y --no-install-recommends /tmp/debs/xwayland_*.deb; \
	apt-get install -y --no-install-recommends /tmp/debs/labwc_*.deb; \
	rm -rf /var/lib/apt/lists/* /tmp/debs

# Mesa and drivers from the latest mesa-for-android-container release.
RUN set -eux; \
	cp -a /tmp/mesa/. /; \
	rm -rf /tmp/mesa

# POSIX launchers replace the bash scripts shipped in the prebuilt debs;
# purge-rootfs.sh then removes bash/coreutils/apt/dpkg and installs busybox
# applets into /usr/bin.
RUN set -eux; \
	install -m755 /tmp/scripts/labwc /usr/bin/labwc; \
	install -m755 /tmp/scripts/anland-env /usr/bin/anland-env; \
	install -m755 /tmp/scripts/startlabwc-anland /usr/bin/startlabwc-anland; \
	mkdir -p /xdg_dir /run /proc /sys /tmp /home /root; \
	chmod 1777 /tmp; \
	sh /tmp/scripts/purge-rootfs.sh; \
	rm -rf /tmp/scripts

# Build-time font cache for the minimal rootfs (no fontconfig query tools are
# shipped, but fc-cache remains for rebuilds/debugging).
RUN set -eux; fc-cache -fv

LABEL org.opencontainers.image.title="labwc-slim" \
      org.opencontainers.image.description="Minimal Debian 13 slim labwc/Anland chroot rootfs (busybox userland)" \
      org.opencontainers.image.source="https://github.com/KDJCPM/anland"

CMD ["/bin/startlabwc-anland"]
