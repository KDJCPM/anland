ARG UBUNTU_VERSION=resolute

FROM ubuntu:${UBUNTU_VERSION}

ARG LABWC_URL
ARG XWAYLAND_URL
ARG MESA_URL

RUN set -eux; \
    export DEBIAN_FRONTEND=noninteractive; \
    : "${LABWC_URL:?LABWC_URL must be provided}"; \
    : "${XWAYLAND_URL:?XWAYLAND_URL must be provided}"; \
    : "${MESA_URL:?MESA_URL must be provided}"; \
    apt update; \
    apt install -y --no-install-recommends \
        apt-transport-https \
        bash-completion \
        ca-certificates \
        curl \
        dbus-x11 \
        fonts-dejavu-core \
        foot \
        fuzzel \
        libcanberra-pulse \
        libegl-mesa0 \
        libgbm1 \
        libgl1-mesa-dri \
        libglx-mesa0 \
        locales \
        mesa-libgallium \
        mesa-vulkan-drivers \
        pipewire-audio \
        pipewire-libcamera \
        procps \
        sudo \
        xkb-data \
        xwayland; \
    curl --fail --location --show-error --output /tmp/xwayland.deb "${XWAYLAND_URL}"; \
    apt reinstall -y --allow-downgrades /tmp/xwayland.deb; \
    curl --fail --location --show-error --output /tmp/labwc.deb "${LABWC_URL}"; \
    apt install -y --allow-downgrades /tmp/labwc.deb; \
    curl --fail --location --show-error --output /tmp/mesa.tar.gz "${MESA_URL}"; \
    tar -zxvf /tmp/mesa.tar.gz -C /; \
    printf '%s\n' \
        'Package: xwayland libegl-mesa0 libgbm1 libgl1-mesa-dri libglx-mesa0 mesa-libgallium mesa-vulkan-drivers labwc' \
        'Pin: release *' \
        'Pin-Priority: -1' \
        > /etc/apt/preferences.d/hold-anland-package; \
    apt clean; \
    rm -rf \
        /tmp/xwayland.deb \
        /tmp/labwc.deb \
        /tmp/mesa.tar.gz \
        /var/lib/apt/lists/*

RUN install -d -m 0755 /opt/lfdevs/anland

COPY --chmod=0755 scripts/startlabwc-anland.sh /opt/lfdevs/anland/startlabwc-anland

RUN printf '%s\n' 'export PATH="/opt/lfdevs/anland:${PATH}"' \
    > /etc/profile.d/anland-path.sh \
    && chmod 0644 /etc/profile.d/anland-path.sh

ENV PATH="/opt/lfdevs/anland:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
