---
name: dvled-docker
description: 'Build and run MTL, FFmpeg (mtl_st20p), dvledtx and dvledrx in Docker containers. Use when: editing docker/*.dockerfile or docker/docker-compose.yml; building mtl:ubuntu24-builder, dvled/mtl-dev, dvled/mtl-ffmpeg, dvled/dvledtx, dvled/dvledrx images; running ffmpeg ST 2110-20 TX/RX in a container; running several TX/RX containers on one host; MtlManager / lcore sharing between containers; SR-IOV VFs per container (mtl_nicctl.sh create_tvf); X11 display, MIT-SHM, Xauthority, per_output monitors from a container; /dev/vfio busy or permission denied in a container; missing runtime libs in image; docker.sock permission denied; IGMP join delay.'
argument-hint: 'Task, e.g. "build the images", "run 2 TX + 2 RX on VFs", "why is /dev/vfio busy"'
---

# DVLED in Containers

Container workflow for the toolkit. For app sources, configs, MTL policy and hardware known issues, also load the [dvled-toolkit skill](../dvled-toolkit/SKILL.md) and its [known issues](../dvled-toolkit/references/known-issues.md).

## Images

MTL and DPDK come **unchanged** from MTL's own `docker/ubuntu24.dockerfile` (builder stage). This repo only adds FFmpeg, a runtime stage and the apps.

| Image | Built from | Contents |
|-------|-----------|----------|
| `mtl:ubuntu24-builder` | `Media-Transport-Library/docker/ubuntu24.dockerfile`, target `builder` | eBPF/XDP, DPDK 26.07 + MTL patches, MTL, MtlManager, RxTxApp |
| `dvled/mtl-dev` | [docker/mtl-ffmpeg.dockerfile](../../../docker/mtl-ffmpeg.dockerfile), target `ffmpeg-builder` | + openh264, FFmpeg 7.0 with `mtl_st20p`, x11grab, VA-API (toolchain + headers) |
| `dvled/mtl-ffmpeg` | same file, target `runtime` | Slim Ubuntu 24.04: `/usr/local` from dev, runtime libs, user `mtl` (uid 1000) in group `vfio` |
| `dvled/dvledtx` | [docker/dvledtx.dockerfile](../../../docker/dvledtx.dockerfile) | Builds only `dvledtx` on `mtl-dev`, runs on `mtl-ffmpeg`; entrypoint `dvledtx` |
| `dvled/dvledrx` | [docker/dvledrx.dockerfile](../../../docker/dvledrx.dockerfile) | Builds only `dvledrx`; entrypoint `dvledrx` |

Wiring is in [docker/docker-compose.yml](../../../docker/docker-compose.yml): app images use named build contexts `mtl-dev: service:mtl-dev` and `mtl-runtime: service:mtl-ffmpeg`. Build context is the repo root; [.dockerignore](../../../.dockerignore) sends only `meson.build`, `meson_options.txt`, `dvledtx/`, `dvledrx/`.

Rules to preserve:
- Do not base images on MTL's `final` stage: it has no FFmpeg, and its fixed user `imtl` and `vfio` GID 2110 do not match the host.
- Root `meson.build` configures both apps, so each app Dockerfile copies both source trees and X11 dev libs, but compiles only its own target.
- Every runtime stage ends with an `ldd ... | grep 'not found'` check. Keep it: MTL's builder auto-enables optional deps (sndio, Xv, xcb-shape, ibverbs) whose runtime packages must be listed.
- Stop containers with SIGINT (`stop_signal: SIGINT`). Unclean exits can leave the E610 TX queue hung on the next start. Keep `procps` in the runtime image for `pkill -INT`.
- MTL's builder compiles DPDK and MTL with `-march=native` of the build host. dvledrx uses the `MARCH` build arg (default `x86-64-v3`) instead, but the image as a whole only runs on CPUs with the build host's features: build on the oldest CPU generation that will run it.

## Host Prerequisites

1. Docker Engine + Compose v2 (>= 2.17, for `service:` build contexts) + Buildx:
   ```bash
   sudo apt-get install -y docker.io docker-compose-v2 docker-buildx
   sudo usermod -aG docker "$USER"   # re-login, or prefix commands with: sg docker -c "..."
   ```
   Behind a proxy, add `HTTP_PROXY/HTTPS_PROXY/NO_PROXY` to `/etc/systemd/system/docker.service.d/proxy.conf` and restart docker. Build args pass the shell proxy vars automatically.
2. Pinned MTL clone in the repo root (gitignored):
   ```bash
   git clone https://github.com/OpenVisualCloud/Media-Transport-Library.git
   git -C Media-Transport-Library checkout 4382abd744105ad6d5a312b76e1f156c44828fce
   ```
3. Same as bare metal, lost on reboot: IOMMU on, 2 MiB hugepages (`HugePages_Free` > 0), NIC ports or VFs bound to `vfio-pci`, udev rule giving `/dev/vfio/*` to group `vfio`.
4. No hugetlbfs mount is needed in the container: MTL starts EAL with `--in-memory`.

## Build

```bash
cd docker
docker compose build                              # all images (cached layers reused)
docker compose build dvledtx dvledrx              # after app code changes only
ENABLE_MTL_TX=true docker compose build dvledtx   # direct-MTL TX path
```

Build args: `USER_UID`/`USER_GID` (default 1000, must match the X session owner), `VFIO_GID` (host `getent group vfio`, default 1002), `MARCH` (dvledrx `-march`, default `x86-64-v3`). At run time compose also adds `VFIO_GID` from the environment, so set `VFIO_GID=$(getent group vfio | cut -d: -f3)` on a host whose vfio GID differs from the build host.

## Run

```bash
cd docker
docker compose up -d --no-build mtl-manager       # lcore arbitration for all MTL containers
TX_CONFIG_DIR=/path/cfg TX_CONFIG=tx.json MEDIA_DIR=/path/media docker compose up -d --no-build dvledtx
RX_CONFIG_DIR=/path/cfg RX_CONFIG=rx.json docker compose up -d --no-build dvledrx
docker logs -f dvledtx
docker compose stop dvledtx dvledrx               # SIGINT, clean MTL shutdown
docker compose run --rm --entrypoint bash dvledtx # shell in an app image
```

| Variable | Default | Purpose |
|----------|---------|---------|
| `TX_CONFIG` / `RX_CONFIG` | `tx_1session_12bit.json` / `rx_fullhd_1session.json` | Config file name |
| `TX_CONFIG_DIR` / `RX_CONFIG_DIR` | `../dvledtx/config` / `../dvledrx/config` | Host dir mounted read-only as the config dir |
| `MEDIA_DIR` | `/tmp` | Mounted at the **same path**, so absolute `tx_url` paths work unchanged; also the dvledtx working dir, so relative `tx_url` paths resolve in it |
| `DVLED_DISPLAY` | `:0` | X display |
| `XAUTH_FILE` | `/run/user/1000/gdm/Xauthority` | X auth cookie of the desktop session |
| `RENDER_GID` | `992` | Host `render` group, for VA-API (`hwaccel: true`) |
| `VFIO_GID` | `1002` | Host `vfio` group, added to every MTL container so it can open `/dev/vfio/N` |

Runtime settings every MTL container needs (already in the compose anchor): `/dev/vfio`, `memlock: -1`, `SYS_NICE`, `IPC_LOCK`, `/var/run/imtl` (MtlManager socket). X11 apps add `/tmp/.X11-unix`, `XAUTHORITY`, and `ipc: host` so MIT-SHM works (`shm=yes` in the dvledrx log; otherwise it falls back to slow `XPutImage`).

Use console logging in container configs (omit `log_file`), so output goes to `docker logs`.

### Hosts without a source tree (prebuilt images)

Build on one host, copy the images, and start them with the deploy override, which drops the `build:` sections:

```bash
docker save dvled/dvledtx:ubuntu24.04 dvled/mtl-ffmpeg:ubuntu24.04 | gzip | ssh <host> 'gunzip | docker load'
# on <host>, with docker/docker-compose.yml and docker/docker-compose.deploy.yml copied there:
VFIO_GID=$(getent group vfio | cut -d: -f3) docker compose -f docker-compose.yml -f docker-compose.deploy.yml up -d mtl-manager
VFIO_GID=$(getent group vfio | cut -d: -f3) TX_CONFIG_DIR=/path/cfg MEDIA_DIR=/path/media \
  docker compose -f docker-compose.yml -f docker-compose.deploy.yml run -d --name dvledtx1 dvledtx \
  --config /opt/dvled/dvledtx/config/<file>
```

### FFmpeg only (no app)

```bash
docker compose up -d --no-build mtl-ffmpeg
docker exec -it mtl-ffmpeg ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=30 -pix_fmt yuv422p10le \
  -p_port <BDF> -p_sip <IP> -p_tx_ip 239.168.85.21 -udp_port 20000 -payload_type 96 -fb_cnt 8 -f mtl_st20p -
docker exec mtl-ffmpeg pkill -INT ffmpeg
```

## Many Containers on One Host

- **One process per PCI function.** A second container on the same BDF fails with `Cannot open /dev/vfio/N: Device or resource busy`. More containers need more ports or SR-IOV VFs.
- **Run `mtl-manager`.** Containers have separate IPC namespaces, so without it every instance picks the same busy-poll lcore. Check `docker logs mtl-manager` for `Added lcore N` per instance.
- **Several instances of one service:** `docker compose run -d --name <name> <service> --config /opt/dvled/<app>/config/<file>`. `container_name` is ignored by `run`; `--no-build` exists only for `up`.
- **Unique streams:** every TX session needs a unique `dip:udp_port` on the network (see dvled-toolkit known issue #12).
- **CPU:** each instance busy-polls one lcore. On hybrid/HT CPUs, MtlManager may hand out HT siblings (e.g. lcores 2 and 3), which can cause occasional `incomplete frames`.

### SR-IOV VFs (E610 / ixgbe)

```bash
cd Media-Transport-Library/script
sudo env PATH="$PATH" ./mtl_nicctl.sh create_tvf <PF_BDF> 2     # PF -> ixgbe, 2 trusted VFs -> vfio-pci
# dvledrx cannot reach the PF from a container ("VF setup: cannot find PF netdev"), so do it on the host:
sudo sh -c 'ip link set <pf_if> promisc on; for vf in 0 1; do ip link set <pf_if> vf $vf trust on spoofchk off; done'
./mtl_nicctl.sh list all                                         # VF BDFs, e.g. 0000:03:10.0
```
- E610 VF is `8086:57ad`, supported by the DPDK ixgbe PMD.
- `/dev/vfio` devices are resolved at container creation: **recreate** containers after creating VFs.
- VFs, PF promisc and trust settings are lost on reboot.
- Back to PF mode: `mtl_nicctl.sh disable_vf <PF>` then `mtl_nicctl.sh bind_pmd <PF>`.
- PTP needs the PF, not a VF (dvled-toolkit known issue #4).

### Several receivers, several monitors

Single-session dvledrx opens a normal window and the window manager may stack all receivers on one monitor. Pin each receiver to an output with `"display_mode": "per_output"` and per-session `"output": "<name>"` (names from `DISPLAY=:0 XAUTHORITY=... xrandr --listmonitors`).

## Container Known Issues

| Symptom | Cause | Fix |
|---------|-------|-----|
| `permission denied ... /var/run/docker.sock` | Shell started before `usermod -aG docker` | Re-login, `newgrp docker`, or `sg docker -c "..."`; avoid `sudo docker compose` (changes `$HOME`, proxy, UID) |
| Build fails at the `ldd` check (`libX.so => not found`) | MTL builder has extra `-dev` packages, so FFmpeg/DPDK auto-enabled optional features | Add the runtime package to the runtime stage (e.g. `libsndio7.0` (not 7.1), `libxv1`, `libxcb-shape0`, `ibverbs-providers`); find names with `docker run --rm mtl:ubuntu24-builder dpkg -S <lib>` |
| `/dev/vfio/N: Permission denied` in container | Container not in the host `vfio` group (`VFIO_GID` unset on a host whose vfio GID is not 1002) | Start with `VFIO_GID=$(getent group vfio \| cut -d: -f3)`; no rebuild needed |
| `/dev/vfio/N: Device or resource busy` | Another process or container owns that BDF | One container per BDF; use VFs |
| TX `video_trs_burst_fail`, `tx_queue_fatal_error`, ffmpeg `Error muxing a packet` at start | E610 TX queue left hung by an unclean exit | Stop with SIGINT; reset before retry: `echo 1 > /sys/bus/pci/devices/<BDF>/reset` (root), or dvled-toolkit known issue #1 |
| RX `pkts 0` for ~15 s after start, then 30 fps | Switch IGMP snooping waits for the membership report | Expected; judge after 20 s. Persistent zero: dvled-toolkit known issue #14 |
| Two receivers, one visible window | Window manager stacked both windows on one monitor | `per_output` + `output` per receiver (see above) |
| dvledrx `Cannot open X11 display` after re-login | `XAUTH_FILE` cookie changed | `docker compose up -d --force-recreate dvledrx` |
| Long-running container behaves like an old build | Container still on the previous image | `docker compose up -d --no-build --force-recreate <service>` |
| `MIT-SHM unavailable ... falling back to XPutImage` | Container not in host IPC namespace | Keep `ipc: host` on X11 services |
| `Illegal instruction` (SIGILL) on another host | DPDK/MTL in the image were built with `-march=native` on a newer CPU | Rebuild the images on the oldest CPU generation in the deployment |
| dvledtx `video source file not found` with a relative `tx_url` | Working dir is not the media dir (plain `docker run`) | Use Compose, or `docker run -w <MEDIA_DIR>` |

## Agent Notes

- `sudo` needs a password: run the command and let the user type it in the terminal; never route passwords through chat.
- Do not modify, rebuild or re-pin the `Media-Transport-Library` clone without approval (dvled-toolkit skill: MTL policy). Image changes go in `docker/*.dockerfile`.
- Keep host-specific values (BDFs, IPs, GIDs, Xauthority path) in env vars or local configs, not in committed defaults beyond the documented ones.
- Test configs for local runs belong outside the repo (e.g. `/tmp/dvled-test`); do not commit them.
- Verify a run from logs, not from a window: TX `TX_VIDEO_SESSION ... fps ~30`, RX `Session 0 [...]: rx ~30 fps, display ~30 fps, skipped 0`.
