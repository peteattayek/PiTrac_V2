<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Raspberry Pi-side software

> **New to this repo?** Start with [`../DEVELOPER_GUIDE.md`](../DEVELOPER_GUIDE.md) for
> the repo map, the board pinout, the RP2354 firmware and the Pi-to-board interface.

This directory contains software and setup guides that run on the Raspberry Pi 5.
It is separate from the existing board designs and microcontroller firmware in
[Hardware](../Hardware/); those files have not moved.

## Board v4 PiTrac RPi 5 integration (`pitrac-rpi5/`)

Start with the [Board v4 integration guide](pitrac-rpi5/README.md) for the full
Raspberry Pi 5 software stack integrating PiTrac V2 (**Board v4 / RP2354B**) with
upstream [`PiTracLM/PiTrac`](https://github.com/PiTracLM/PiTrac) (`feature/pico`
base `f198139`):

- **Three-user least-privilege architecture:**
  - `pitrac-boardd` (`pitrac-board`) — sole serialized owner of `/dev/ttyAMA0`
    (`921.6 kbaud` Protocol 5 UART + Firmware `1.74` additive opcodes
    `0x07..0x0A`: `LINK_CAPS`, `LINK_SUP_STATUS`, `LINK_SUP_CTL`, `LINK_SHOT_EXT`,
    alongside `LINK_SHOT_MIC` `0x06`) with kernel `SO_PEERCRED` leases, pre-write
    `fsync` ticket journal, operational safety gates, and A/B TBYB OTA
    ([`Software/boardd/README.md`](pitrac-rpi5/Software/boardd/README.md)).
  - `pitrac-camd` (`pitrac-cam`) — on-demand native V4L2/RP1-CFE dual-Mira220
    camera daemon (`GREY` + `Y12P` RAW12) with warm NCNN `yolo26-ball-detector`
    and `/run/pitrac-camera/camera.lock` exclusion against `pitrac-lm.service`.
  - `pitrac-web` (`pitrac-web`) — FastAPI dashboard plus the dedicated
    `/board-v4` Cockpit UI (zero hardware groups or `sudo`; narrow polkit rule
    for `pitrac-lm.service` lifecycle only) and persist-first SQLite hit/sim
    deduplication (`005_board_v4_event_ledger.sql`).
  - `pitrac_lm` (`pitrac-cam`) — fail-closed `HARDWARE_PROFILE=board_v4` startup
    (leaves legacy `BCM24/25` and SPI1 untouched), native dual-Mira220 I²C slave
    trigger backend, and `V2ShotPipeline` (cross-generation `ShotJoiner`,
    `V2PulseMatcher`, `StereoReconstructor`, same-camera Rodrigues
    `V2SpinEstimator`).
- **Live Board 5 bring-up status & Phase 2 `r3` gate (`2026-12-16`):** See
  [`pitrac-rpi5/CAPABILITY_MATRIX.md`](pitrac-rpi5/CAPABILITY_MATRIX.md) for
  the frozen capability matrix (**Firmware `1.74` r2** formal independent review
  `PASS`; Stage 1 `LIVE-once` R4 `PASS`; Phase 2 `r3` **`GO — Supervised Prototype
  Data Collection`** with simulators off), **7c.2 formal dual-Mira220
  logic-analyzer PASS (`4–16 ns` skew, `12/12` pairs)**, calibrated `Y12P`
  stereo/world metrology (`0.120 px` holdout / `0.108 mm` world 3D RMS on `12°`),
  live stereo/spin prototype shots through **`1.74`–`1.77`**, and commits
  `cc5f844` + `6307b22` (`RAW12` linear refiner/crops, `ready_gate`, `SHORT 5×20 µs`
  `alt_56`, `t1_a_20us`, `max_blur_px = 10.0`, 3-tier spin, 2-ball angles-only)
  deployed on `pitrac2`, awaiting live shots after Board 5 completes a plain PSU
  power-cycle (cold-booting bought `1.78` in Partition A over `1.77` fallback
  in B) and OTA to **`1.79`** (already silicon-verified on Board 1 on `2026-12-16`).
- **Upstream export & licensing provenance:** See
  [`pitrac-rpi5/UPSTREAM_SYNC.md`](pitrac-rpi5/UPSTREAM_SYNC.md).

## Camera comparison (`camera-comparison/`)

Start with the [tested quick start](camera-comparison/QUICKSTART.md) or the
[full setup guide](camera-comparison/README.md) for a
standalone, free-running NIR comparison between:

- ams OSRAM Mira220 EVM-SE, monochrome, on CAM/DISP1;
- INNO-MAKER CAM-MIPI296RAW-TRIGGER, monochrome IMX296, on CAM/DISP0.

The guide preserves an existing Raspberry Pi OS Trixie installation and begins
with inspection of the actual running kernel. It covers active cooling, power,
PCIe Gen 2 NVMe storage, a source-pinned Mira220 driver, reversible manual boot
configuration, direct V4L2 raw capture, and evidence-based verification.

For manual focusing, the [live browser preview](camera-comparison/FOCUS.md)
uses the same raw capture path, keeps only the latest frames in RAM, and offers
side-by-side full-resolution views without the Pi ISP. Smooth mode uses
display-only JPEG compression at up to 10 fps; lossless raw viewing remains
available for inspecting fine detail and native pixel values.

**A 60-second simultaneous disk recording has passed on the inspected Pi 5**
with kernel 6.18.50, Mira220 RAW8 at approximately 89.080 fps and IMX296 packed
RAW10 at approximately 60.375 fps. This required 32 capture buffers per camera,
128 MiB asynchronous writers, and an explicitly approved 20% minimum storage
headroom (measured 24.32%, below the default 25%). See the guides for the exact
conditions, desktop-camera contention, and retained evidence. This does not
establish compatibility with every kernel or module revision.

## License

Two license boundaries apply under `Software/` (see [`../LICENSING.md`](../LICENSING.md)):

- **`Software/camera-comparison/`**, standalone **`Software/pitrac-rpi5/Software/boardd/**`**
  (including `pitrac_link.py`, isolated behind `/run/pitrac-boardd/board.sock`
  AF_UNIX IPC), standalone **`Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py`**,
  and this overview document are strictly **`GPL-3.0-or-later`**
  ([`../LICENSE`](../LICENSE)). Third-party drivers and tools retain their own licenses.
- **`Software/pitrac-rpi5/`** upstream-linked binaries and modules (`pitrac_lm`,
  `pitrac_v4_camd`, `Software/pitrac-rpi5/Software/web-server/`, and
  `Software/pitrac-rpi5/packaging/`) mirror upstream `PiTracLM/PiTrac` and remain
  strictly **`GPL-2.0-only`** ([`pitrac-rpi5/LICENSE`](pitrac-rpi5/LICENSE); see
  [`pitrac-rpi5/UPSTREAM_SYNC.md`](pitrac-rpi5/UPSTREAM_SYNC.md)). Runtime ML
  weights are not committed to this repository and remain governed by
  [`pitrac-rpi5/LICENSE.MODEL.md`](pitrac-rpi5/LICENSE.MODEL.md).

This does not change the licensing of existing hardware (`CERN-OHL-S v2`) or
RP2354B firmware and V2 power-contract units (`GPL-3.0-or-later`).
