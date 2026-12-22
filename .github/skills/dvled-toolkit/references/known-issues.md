# Known Issues and Solutions

Issues hit on real hardware (Intel E610 `8086:57b0` / ixgbe, Ubuntu 24.04) with the pinned MTL [`4382abd`](https://github.com/OpenVisualCloud/Media-Transport-Library/commit/4382abd744105ad6d5a312b76e1f156c44828fce) (26.09.0.DEV) and DPDK 26.07. Always find the **first** error in the log; later lines are usually consequences.

`<MTL>` = Media-Transport-Library checkout, `<BDF>` = NIC PCI address (e.g. `0000:04:00.0`).

## Healthy TX Run (reference)

```
[INFO ] dvledtx initializing...
MTL: ..., mt_eth_link_dump(0), link_speed 10g link_status 1     <- ~4-5 s after start
MTL: ..., tv_init_pacing[00], ... fps 30.000000
[INFO ] ST20P TX(0): ffmpeg_tx opened (1920x1080 gbrp12le @ 30fps) -> 239.168.85.20:20000 via <BDF>
MTL: ..., TX_VIDEO_SESSION(0,0:st20p_ffmpge): fps 29.99 frames 300 pkts 2221816:0   <- every 10 s
[INFO ] dvledtx shutdown complete
```

1080p30 `gbrp12le` uses about 2.3 Gb/s per session. Any `fps 0.000000` stats line means the session is dead.

## Healthy RX Run (reference)

- 10 s stats show `fps ~30.0`, `frames 300` and `get/succ/put 300/300/300`, with `incomplete frames 0`.
- `DEV(0) rx` Mb/s is about the per-stream rate (for example about 980 Mb/s for 960×1080 `gbrp10le` @ 30).
- The first window after start is often partial (for example 10 fps); judge from the second window onwards.

---

## 1. Exit 255 right after a reboot

**Signature:** `EAL: Cannot get hugepage information`, `HugePages_Total: 0`; `readlink /sys/bus/pci/devices/<BDF>/driver` shows `ixgbe` instead of `vfio-pci`.

**Cause:** Hugepages and the PMD binding do not persist across reboots.

**Fix:**
```bash
sudo sh -c 'sysctl -w vm.nr_hugepages=4096 && <MTL>/script/mtl_nicctl.sh bind_pmd <BDF>'
```

## 2. Exit 255: `/dev/vfio/N: Permission denied`, `mtl_init` failed

**Cause:** The user running dvledtx cannot open the VFIO group: not in group `vfio` (or the shell predates `usermod -aG vfio`), `/dev/vfio/N` not owned by group `vfio`, or locked memory too low. Also seen when a non-root run follows an earlier root run that left `dvledtx.log` owned by root.

**Fix:** Set up non-root access (README "VFIO Group Setup" and "Locked-Memory Limit (Non-Root Run)"), log in again, check `id -nG`, `ls -l /dev/vfio` and `ulimit -l`, and remove or `chown` a root-owned log file. Running with `sudo` also works; an agent cannot type the sudo password, so give the user the exact command instead of retrying.

## 3. PTP on a VF receives nothing

**Signature:** `unknown nic driver net_ixgbe_vf`, `ptp running without timesync support`, then `PTP(0): not connected` with `sync cnt 0`. Older builds also log `ixgbevf_add_mac_addr(): Unable to add MAC address 01:00:5E:00:01:81 - diag=-34`.

**Cause:** MTL only enables hardware timesync on a PF, and the ixgbevf driver rejects the PTP multicast MAC filters.

**Fix:** Use the PF (bound to `vfio-pci`) for any app that runs MTL's built-in PTP client.

## 4. RX gets 0 frames; MTL reports MAC `00:00:00:c9:a0:01`

**Cause:** The PF came up with an invalid MAC, so unicast and multicast filtering drop the stream.

**Fix (verified):** On the RX host, run `mtl_nicctl.sh bind_kernel <PF>`, then `mtl_nicctl.sh create_vf <PF>`, and use one of the VF BDFs (now `vfio-pci`, with a real MAC) in the RX `interfaces[].name`. This conflicts with #3 if RX PTP is needed.

## 5. 12-bit formats rejected (`unsupported pixel format`)

**Cause:** The FFmpeg `mtl_st20p` plugin was compiled from an older MTL that only knows 10-bit formats. Rebuilding MTL alone does not update it.

**Fix:** Rebuild FFmpeg with the plugin sources from the pinned MTL `4382abd` commit (see README "FFmpeg with the MTL Plugin").

## 6. Unit tests fail in CI with no diagnostic

**Signature:** The CI log shows `Setting up combined test build...` and then exits 1.

**Cause:** [scripts/test.sh](../../../../scripts/test.sh) sends `meson setup` and `ninja` output to `/dev/null`, so link errors are hidden. Typical trigger: a new source file is used by a module (for example `mtl_tx.c`) but is not added to **every** test target that compiles that module (`test_mtl_tx`, `test_mtl_tx_stub`, `test_session_manager`).

**Fix:** Reproduce with visible output (needs `libcmocka-dev`):
```bash
meson setup build-tests && ninja -C build-tests
```
Then add the missing source to every affected target in `dvledtx/tests/meson.build`.

## 7. dvledrx log unreadable by non-root tools

**Cause:** dvledrx creates `log_file` with mode `0640` (owner root when run with sudo). Scripts that read it as a normal user (for example over SSH) see nothing.

**Fix:** For automation, omit `log_file`: dvledrx then logs to **stderr** (not stdout), so capture it with `2>&1` (for example `dvledrx --config rx.json > rx.log 2>&1`). Running as a normal user (no sudo) also keeps the log file readable.

## 8. dvledrx under sudo shows no window

**Cause:** Root cannot authenticate to the user's X session without `XAUTHORITY`.

**Fix:**
```bash
sudo env DISPLAY=:0 XAUTHORITY=/run/user/$(id -u)/gdm/Xauthority ./build/dvledrx/dvledrx --config <rx.json>
```
For passwordless automation, use a sudoers drop-in with `Defaults!<path>/dvledrx env_keep+="DISPLAY XAUTHORITY"`. Sudoers lines go in `/etc/sudoers.d/` via `visudo`, not in a shell.

## 9. Custom MTL/DPDK build not picked up, or rebuild fails

- The apps link the **installed** libs. Check them with `pkg-config --modversion mtl libdpdk` and `ldconfig -p | grep -E 'mtl|rte_'`. A build in `<MTL>/build-*/` is only used via `sudo ninja install` or `LD_LIBRARY_PATH`.
- `Operation not permitted` during a DPDK/MTL rebuild means a previous `sudo ninja install` left root-owned files in the build dir. Run `sudo chown -R $USER <build-dir>` and build as the user; use sudo only for `install`.
- With several MTL/DPDK checkouts on one machine, confirm which one is installed before attributing a failure to local patches.

## 10. Receiver CLI changed (old scripts fail immediately)

The old RxApp flags `--time` and `--no_display` no longer exist. dvledrx accepts only `-C/--config`, `-t/--test-time`, `-v`, and `--help`, and exits with its usage text on unknown options.

## 11. RX picture flickers, tears or jumps between images

**Cause:** Two transmitters are sending to the **same `dip` + `udp_port`**. This is often a TX left running on another host, or two configs reusing the defaults `239.168.85.20:20000`. The receiver gets packets from both streams mixed into one session. dvledrx opens sessions with `ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME`, so the mixed or partial frames are still drawn, and the picture alternates or tears.

**Signature:** RX throughput about 2x the expected value (for example 2.6 Gb/s where one stream is 1.3 Gb/s); `incomplete frames N` and `unrecovered pkts` in RX stats; fps erratic or above the configured rate.

**Fix:**
- Stop stray transmitters on **every** host on the media switch: `pgrep -a dvledtx`, then `sudo pkill -f dvledtx`.
- Give each TX session a unique `dip:udp_port` across the whole network. dvledtx only rejects duplicate `udp_port` on the same NIC **within one config**. It cannot detect another host using the same group.
- Confirm the fix: RX `DEV(0) rx` Mb/s matches one stream, and `incomplete frames` stays 0.

## 12. RX window shows a picture, but it is not live

**Cause:** The X11 window keeps the **last rendered frame** after the stream stops or never fully arrives. A still image does not prove reception.

**Check:** RX stats show `fps 0.000000 frames 0` and `DEV(0) rx: 0.000000 Mb/s`. Live video changes (moving pattern or timecode); a stale frame stays perfectly still.

## 13. RX gets nothing for one multicast group, but another group works

**Signature:** MTL logs `mt_mcast_join(0), join group 239.168.85.90`, yet `DEV(0) rx: 0` for the whole run, while the TX shows full throughput. The same RX on `239.168.85.20` works.

**Cause:** The switch is forwarding multicast per group: IGMP snooping with no querier, or statically provisioned groups. A stream can also arrive only in short bursts (a few frames, then nothing) for the same reason.

**Fix:** On the media switch, enable an IGMP querier on the media VLAN or disable IGMP snooping there, or provision the groups in use. Until then, use a group known to be forwarded. Rule out #11 first: another host's stream on the "working" group can hide this.

## 14. TX fps slightly below target on E610 (for example 29.0–29.4 instead of 30)

**Cause:** MTL has no hardware rate-limit pacing for `net_ixgbe` (E610), only for `net_ice`/`net_iavf` (E810). Pacing falls back to TSC (`dev_if_init_pacing(0), use tsc as default`), which slips under load, especially with many sessions per port. This is not a dvledtx bug.

**Mitigate:** Use fewer sessions per port, spread sessions across NICs, or use an E810 (ice) NIC for RL pacing. Long soaks on E610 showed about 2–3 % epoch drops with 8 × 1080p30 `gbrp12le` sessions.

Also check the decoder side: the log line `scaler ... (sws_threads=N)` should show N > 1. The swscale thread count is `min(online_cpus/2, 8)`, and a single-threaded scaler cannot keep up with 4K or many sessions.

## 15. PTP silently not used

**Signature:** `PTP requested but MTL FFmpeg plugin lacks '<option>' AVOption; continuing without PTP`. TX runs normally on TSC pacing.

**Cause:** FFmpeg was built with an older `mtl_st20p` plugin that lacks `ptp_enable`/`ptp_pi`/`ptp_unicast`/`pacing_way`.

**Fix:** Rebuild FFmpeg with the plugin from the installed MTL commit (see #5). If the options exist but fail to set, dvledtx fails at startup instead, by design.

## 16. RX shows wrong colours, stripes, or no frames despite packets arriving

**Cause:** TX and RX disagree on the stream format.
- Wrong colours or stripes: `fmt` differs (for example TX `gbrp12le`, RX `gbrp10le`).
- `pkts` > 0 but `frames 0` or many `incomplete frames`: the RX session's `crop.w`/`h` (the size of the stream it receives) does not match the TX session's **crop** `w`/`h` (each TX session is a separate stream of its crop size).
- Nothing at all: `udp_port`, `dip`, or `payload_type` mismatch.

**Fix:** Derive the RX config from the TX config: each RX session's `crop.w`/`h` = that TX session's `crop.w`/`h`, with the same `fmt`, `fps`, `dip`, `udp_port` and `payload_type`. RX top-level `video.width`/`height` is the layout canvas, not a stream size: keep it large enough to contain every RX session's `crop` (`x + w`, `y + h`), or omit it to default to the bounding box of all crops.
