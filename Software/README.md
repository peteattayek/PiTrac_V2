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
    (`921.6 kbaud` Protocol 4 UART) with kernel `SO_PEERCRED` leases, pre-write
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
- **Live Board 5 (`1.23`) bring-up status & firmware gate:** See
  [`pitrac-rpi5/CAPABILITY_MATRIX.md`](pitrac-rpi5/CAPABILITY_MATRIX.md) for
  bench-verified results (A/B TBYB OTA `1.12 → 1.23`, 20/20 dual-Mira220
  hardware trigger pairing at `8.4 µs` mean `|dt|`, guarded 850 nm flash +
  `YOLO26` / `SpinPredictor`) and the frozen WP0–WP6 firmware gate keeping
  unattended detected-pass live shots honestly `BLOCKED`.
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

- **`Software/camera-comparison/`** and this overview document are
  **GPL-3.0-or-later** ([`../LICENSE`](../LICENSE)). Third-party drivers and
  tools retain their own licenses.
- **`Software/pitrac-rpi5/`** mirrors upstream `PiTracLM/PiTrac` and is
  **GPL-2.0-only** ([`pitrac-rpi5/LICENSE`](pitrac-rpi5/LICENSE)), with an
  explicit owner-approved dual license (`GPL-2.0-only OR GPL-3.0-or-later`)
  exclusively on the packaging copy of `pitrac_link.py`
  ([`pitrac-rpi5/UPSTREAM_SYNC.md`](pitrac-rpi5/UPSTREAM_SYNC.md)). Runtime ML
  weights are not committed to this repository and remain governed by
  [`pitrac-rpi5/LICENSE.MODEL.md`](pitrac-rpi5/LICENSE.MODEL.md).

This does not change the licensing of existing hardware (`CERN-OHL-S v2`) or
RP2354B firmware and V2 power-contract units (`GPL-3.0-or-later`).
