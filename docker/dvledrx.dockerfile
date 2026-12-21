# syntax=docker/dockerfile:1
#
# BSD 3-Clause License
# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: BSD-3-Clause
#
# dvledrx only. Named build contexts (see docker-compose.yml):
#   mtl-dev     -> mtl-ffmpeg.dockerfile target ffmpeg-builder
#   mtl-runtime -> mtl-ffmpeg.dockerfile target runtime
# Build context: repo root.

FROM mtl-dev AS build

# Portable CPU baseline instead of the build host's -march=native.
ARG MARCH=x86-64-v3

SHELL ["/bin/bash", "-eo", "pipefail", "-c"]

RUN apt-get update && \
    apt-get install -y --no-install-recommends libx11-dev libxext-dev libxrandr-dev && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /src/dvled
# Root meson.build also configures dvledtx, so its sources are needed to configure.
COPY meson.build meson_options.txt ./
COPY dvledtx dvledtx
COPY dvledrx dvledrx

RUN meson setup build -Dmarch="${MARCH}" && \
    ninja -C build dvledrx/dvledrx


FROM mtl-runtime

USER root
SHELL ["/bin/bash", "-eo", "pipefail", "-c"]

RUN apt-get update && \
    apt-get install -y --no-install-recommends libx11-6 libxext6 libxrandr2 && \
    rm -rf /var/lib/apt/lists/*

COPY --from=build /src/dvled/build/dvledrx/dvledrx /usr/local/bin/
COPY dvledrx/config /opt/dvled/dvledrx/config

RUN missing=$(ldd /usr/local/bin/dvledrx | grep 'not found' || true) && \
    if [ -n "${missing}" ]; then echo "${missing}"; exit 1; fi && \
    dvledrx --version

USER mtl
WORKDIR /home/mtl
ENTRYPOINT ["dvledrx"]
CMD ["--config", "/opt/dvled/dvledrx/config/rx_fullhd_1session.json"]
