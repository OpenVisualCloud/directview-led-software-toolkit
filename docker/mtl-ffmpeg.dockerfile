# syntax=docker/dockerfile:1
#
# BSD 3-Clause License
# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: BSD-3-Clause
#
# Base images: MTL + DPDK + FFmpeg (MTL plugin) on top of MTL's own builder stage
# (Media-Transport-Library/docker/ubuntu24.dockerfile, target "builder"),
# supplied as the named build context "mtl-builder".
#   target ffmpeg-builder -> dev image (toolchain + headers), used by dvledtx/dvledrx.dockerfile
#   target runtime        -> runtime image, base of the app images

ARG UBUNTU_VER=24.04

FROM mtl-builder AS ffmpeg-builder

ARG MTL_REPO=/opt/intel/mtl
ARG FFMPEG_VER=7.0
ARG OPENH264_VER=openh264v2.4.0

ENV PKG_CONFIG_PATH=/usr/local/lib/pkgconfig:/usr/local/lib/x86_64-linux-gnu/pkgconfig

SHELL ["/bin/bash", "-eo", "pipefail", "-c"]

RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        nasm libxcb1-dev libxcb-shm0-dev libxcb-xfixes0-dev libva-dev && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /src

RUN git clone -q --depth 1 --branch "${OPENH264_VER}" https://github.com/cisco/openh264.git && \
    make -C openh264 -j"$(nproc)" && \
    make -C openh264 install && \
    ldconfig

RUN git clone -q --depth 1 --branch "release/${FFMPEG_VER}" https://github.com/FFmpeg/FFmpeg.git ffmpeg && \
    cd ffmpeg && \
    git apply "${MTL_REPO}"/ecosystem/ffmpeg_plugin/"${FFMPEG_VER}"/*.patch && \
    cp "${MTL_REPO}"/ecosystem/ffmpeg_plugin/mtl_*.c "${MTL_REPO}"/ecosystem/ffmpeg_plugin/mtl_*.h libavdevice/ && \
    ./configure --enable-shared --disable-static --enable-pic --disable-doc \
        --enable-libopenh264 --enable-encoder=libopenh264 --enable-mtl --enable-vaapi && \
    make -j"$(nproc)" && \
    make install && \
    ldconfig


FROM ubuntu:${UBUNTU_VER} AS runtime

ARG USER_UID=1000
ARG USER_GID=1000
# Must match the host "vfio" group GID that owns /dev/vfio/<group>.
ARG VFIO_GID=1002

ENV DEBIAN_FRONTEND=noninteractive
ENV PKG_CONFIG_PATH=/usr/local/lib/pkgconfig:/usr/local/lib/x86_64-linux-gnu/pkgconfig

SHELL ["/bin/bash", "-eo", "pipefail", "-c"]

# Runtime package list mirrors MTL's ubuntu24.dockerfile "final" stage, plus libs that
# FFmpeg (xcb/Xv/sndio) and DPDK (ibverbs PMDs) auto-detect in MTL's builder image.
RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        ca-certificates libnuma1 libjson-c5 libpcap0.8t64 libsdl2-2.0-0 libsdl2-ttf-2.0-0 \
        libssl3t64 zlib1g libelf1t64 libcap-ng0 libatomic1 \
        libxcb1 libxcb-shm0 libxcb-xfixes0 libxcb-shape0 libxv1 libsndio7.0 \
        libibverbs1 ibverbs-providers pciutils iproute2 \
        libva2 libva-drm2 libva-x11-2 && \
    rm -rf /var/lib/apt/lists/*

COPY --from=ffmpeg-builder /usr/local /usr/local
# MTL's build_ebpf_xdp.sh installs libbpf with its default LIBDIR=/usr/lib64.
COPY --from=ffmpeg-builder /usr/lib64 /usr/lib64

RUN echo /usr/lib64 > /etc/ld.so.conf.d/zz-lib64.conf && \
    ldconfig && \
    missing=$(find /usr/local/bin /usr/local/lib /usr/lib64 -type f \
        \( -name ffmpeg -o -name 'lib*.so*' \) -print0 \
        | xargs -0 ldd 2>/dev/null | grep 'not found' | sort -u || true) && \
    if [ -n "${missing}" ]; then echo "${missing}"; exit 1; fi && \
    ffmpeg -hide_banner -muxers | grep mtl_st20p && \
    ffmpeg -hide_banner -devices | grep x11grab && \
    ffmpeg -hide_banner -hwaccels | grep vaapi

RUN (userdel -r ubuntu 2>/dev/null; groupdel ubuntu 2>/dev/null; true) && \
    groupadd -g "${VFIO_GID}" vfio && \
    groupadd -g "${USER_GID}" mtl && \
    useradd -m -u "${USER_UID}" -g "${USER_GID}" -G vfio -s /bin/bash mtl

USER mtl
WORKDIR /home/mtl
CMD ["/bin/bash"]
