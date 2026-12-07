# syntax=docker/dockerfile:1
#
# BSD 3-Clause License
# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: BSD-3-Clause
#
# dvledtx only. Named build contexts (see docker-compose.yml):
#   mtl-dev     -> mtl-ffmpeg.dockerfile target ffmpeg-builder
#   mtl-runtime -> mtl-ffmpeg.dockerfile target runtime
# Build context: repo root.

FROM mtl-dev AS build

ARG ENABLE_MTL_TX=false

SHELL ["/bin/bash", "-eo", "pipefail", "-c"]

# Root meson.build also configures dvledrx, so its X11 dev deps are needed to configure.
RUN apt-get update && \
    apt-get install -y --no-install-recommends libx11-dev libxext-dev libxrandr-dev && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /src/dvled
COPY meson.build meson_options.txt ./
COPY dvledtx dvledtx
COPY dvledrx dvledrx

RUN meson setup build -Denable_mtl_tx="${ENABLE_MTL_TX}" && \
    ninja -C build dvledtx/dvledtx


FROM mtl-runtime

USER root
SHELL ["/bin/bash", "-eo", "pipefail", "-c"]

# VA-API driver for "hwaccel": true.
RUN apt-get update && \
    apt-get install -y --no-install-recommends intel-media-va-driver-non-free && \
    rm -rf /var/lib/apt/lists/*

COPY --from=build /src/dvled/build/dvledtx/dvledtx /usr/local/bin/
COPY dvledtx/config /opt/dvled/dvledtx/config

RUN missing=$(ldd /usr/local/bin/dvledtx | grep 'not found' || true) && \
    if [ -n "${missing}" ]; then echo "${missing}"; exit 1; fi && \
    dvledtx --version

USER mtl
WORKDIR /home/mtl
ENTRYPOINT ["dvledtx"]
CMD ["--config", "/opt/dvled/dvledtx/config/tx_fullhd_single_session_noptp.json"]
