<!-- SPDX-License-Identifier: GPL-2.0-only -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# PiTrac RPi 5 — Board v4 (PiTrac V2) Integration

This tree (`Software/pitrac-rpi5/`) is the Raspberry Pi 5 software stack integrating
the **PiTrac V2 RP2354B controller board ("Board v4")** and dual **ams OSRAM Mira220**
global-shutter cameras into upstream [`PiTracLM/PiTrac`](https://github.com/PiTracLM/PiTrac)
(`feature/pico` base `f198139`), while preserving full backward compatibility for
Board 1, Board 2, Board 3, and Pico installations.

- **Frozen firmware & hardware evidence gate:** [`CAPABILITY_MATRIX.md`](CAPABILITY_MATRIX.md)
- **Upstream sync, Option A licensing & patch series:** [`UPSTREAM_SYNC.md`](UPSTREAM_SYNC.md)
- **UART board daemon reference:** [`Software/boardd/README.md`](Software/boardd/README.md)
- **Web REST / WebSocket API:** [`Software/web-server/API_DOCUMENTATION.md`](Software/web-server/API_DOCUMENTATION.md)
- **Configuration schema:** [`Software/web-server/CONFIGURATIONS.md`](Software/web-server/CONFIGURATIONS.md)
- **Whole-repo developer guide & hardware pinout:** [`../../DEVELOPER_GUIDE.md`](../../DEVELOPER_GUIDE.md)

---

## 1. Architecture (Three-User Least Privilege)

On a Board v4 host (`HARDWARE_PROFILE=board_v4` in `/etc/pitrac/hardware-profile.conf`),
hardware ownership is split across **three distinct Linux service accounts** verified via
kernel `SO_PEERCRED` over AF_UNIX sockets, with **zero** legacy `BCM24/25` or SPI1 access:

```mermaid
flowchart LR
    WEB["pitrac-web.service<br/>(user: pitrac-web)<br/>Dashboard + /board-v4 Cockpit<br/>NO video/i2c/dialout/gpio/sudo"]
    BOARDD["pitrac-boardd.service<br/>(user: pitrac-board)<br/>Sole /dev/ttyAMA0 owner<br/>SO_PEERCRED leases + fsync journal"]
    CAMD["pitrac-camd.service<br/>(user: pitrac-cam)<br/>On-demand V4L2/CFE + warm YOLO26"]
    LM["pitrac-lm.service<br/>(user: pitrac-cam)<br/>Triggered stereo + V2ShotPipeline"]
    MCU["RP2354B Board v4<br/>(921.6 kbaud Protocol 5 UART)"]
    CAMS["Dual Mira220<br/>(CAM0 /dev/video8 bus 10,<br/>CAM1 /dev/video0 bus 11)"]
    DB["SQLite Shot DB<br/>(Migration 005 event_key +<br/>sim_delivery_ledger)"]

    WEB -->|"AF_UNIX /run/pitrac-boardd/board.sock<br/>MONITOR / SUPERVISED_CAL / OTA_UPDATE"| BOARDD
    WEB -->|"AF_UNIX /run/pitrac-camd/camd.sock<br/>Snapshots / Flash / RAW12 ChArUco"| CAMD
    WEB -->|"Polkit 50-pitrac-web.rules<br/>start/stop/restart pitrac-lm.service"| LM
    LM -->|"AF_UNIX /run/pitrac-boardd/board.sock<br/>SHOT_SESSION"| BOARDD
    LM -->|"HTTP POST /api/internal/shot-result"| WEB
    WEB --> DB
    BOARDD <-->|"/dev/ttyAMA0 (J8.8/10)"| MCU
    CAMD <-->|"Mutual exclusion:<br/>/run/pitrac-camera/camera.lock"| LM
    CAMD <-->|"V4L2/RP1-CFE + I2C"| CAMS
    LM <-->|"V4L2/RP1-CFE + I2C slave switch"| CAMS
    MCU <-->|"J4 via 2x TXS0108E<br/>D_Cam_Trigger + Cam_Strobe_0/1"| CAMS
```

### Service Accounts & Boundaries

| Service | Linux User | Groups | Owns | Forbidden From |
| :--- | :--- | :--- | :--- | :--- |
| `pitrac-boardd.service` | `pitrac-board` | `dialout`, `gpio`, `pitrac-board-ipc` | `/dev/ttyAMA0`, `/run/pitrac-boardd/board.sock` (`0660`), `/var/lib/pitrac-boardd/` | Cameras (`video`, `i2c`), web HTTP |
| `pitrac-camd.service` | `pitrac-cam` | `video`, `i2c`, `pitrac-board-ipc`, `pitrac-web` | On-demand dual-Mira220 preview/flash/RAW12 capture, warm `YOLO26`, `/run/pitrac-camd/camd.sock` (`0660`) | Direct `/dev/ttyAMA0` access, legacy GPIO25/SPI1 |
| `pitrac-lm.service` | `pitrac-cam` | `video`, `i2c`, `pitrac-board-ipc`, `pitrac-web` | Active shot session (`SHOT_SESSION` lease + `/run/pitrac-camera/camera.lock`), `V2ShotPipeline` | Direct `/dev/ttyAMA0` access, legacy GPIO25/SPI1 |
| `pitrac-web.service` | `pitrac-web` | `pitrac-board-ipc` | FastAPI HTTP/WS (`:8080`), `/board-v4` Cockpit, SQLite DB, sim connectors | `video`, `i2c`, `dialout`, `gpio`, `sudo` (only narrow polkit for `pitrac-lm.service`) |

---

## 2. Quickstart Installation (Raspberry Pi 5, Board v4)

### Prerequisites

1. **V2 power-contract units installed** from [`../../Hardware/firmware/pi/README.md`](../../Hardware/firmware/pi/README.md) (`pitrac-rpi5-on.service`, `pitrac-rpi5-on-shutdown.sh`, `dtoverlay=gpio-shutdown`, `enable_uart=1`, Mira220 kernel driver/overlays active on `CAM0`/`CAM1`).
2. **Board v4 seated safely:** Pi 5 powered through 40-pin header `J8` (Pi USB-C unplugged, SW2 taped over), dual Mira220 cameras connected through individual `TXS0108E` 1.8 V translators on `J4`.
3. **Runtime ML models (not stored in git):** Install `yolo26-ball-detector` and `spin-predictor` NCNN `.param`/`.bin` weights into `/etc/pitrac/models/` on the Pi per [`LICENSE.MODEL.md`](LICENSE.MODEL.md).

### Install / Upgrade

Run the development installer with `--profile=board_v4`. Board v4 profile resolution
happens **before** any installer side effect (so `libcamera` pinning, legacy camera
overlays, `GPIO25` unexport, broad hardware groups, and `sudoers` rules are skipped):

```bash
cd Software/pitrac-rpi5/packaging
sudo ./build.sh dev --profile=board_v4
```

What this performs:
- Writes `/etc/pitrac/hardware-profile.conf` (`HARDWARE_PROFILE=board_v4`) and preserves clean Board v4 overlays in `/boot/firmware/config.txt`.
- Creates the `pitrac-board`, `pitrac-cam`, `pitrac-web`, `pitrac-board-ipc`, and `pitrac-cam-lock` accounts/groups plus `/etc/tmpfiles.d/pitrac-v4.conf`.
- Provisions `/etc/pitrac/operator.token` (`root:pitrac-web`, mode `0640`) if absent (preserving any existing token) for mutating Web/Cockpit controls over LAN/Tailscale. Read it on the Pi with `sudo cat /etc/pitrac/operator.token`.
- Builds `pitrac_lm` and `pitrac_v4_camd` via Meson (with Debian 13 Trixie `libcamera 0.8.0` compatibility guards).
- Installs `pitrac-boardd.service`, `pitrac-camd.service`, `pitrac-lm.service`, `pitrac-web.service`, and narrow polkit rules (`50-pitrac-web.rules`, `50-pitrac-board-poweroff.rules`, `50-pitrac-board-lm-stop.rules`).
- Runs `packaging/scripts/verify-v4-boot.sh` to verify UART ownership, `BCM24/25` unclaimed, and V2 power-contract readiness.

### Post-Install Health Verification

```bash
systemctl is-active pitrac-boardd pitrac-camd pitrac-web
sudo /usr/lib/pitrac/verify-v4-boot.sh
curl -s http://localhost:8080/api/v2/board/status | jq '.reachable, .power_state, .fault, .gates'
curl -s http://localhost:8080/api/v2/cameras/status | jq '.reachable, .discovered, .yolo_ready'
```

---

## 3. Using the `/board-v4` Cockpit UI

Open `http://<pi-host>:8080/board-v4` in a browser to access the dedicated Board v4 Cockpit:

1. **Board Telemetry, Four Operational Gates & Session Control:** Displays live RP2354B status, freshness (`age_ms`, `stale`), firmware version/protocol, 16-word `LINK_HIST` boot/shutdown counters, `pitrac-rpi5-on-shutdown.sh check` verdict, the four operational gates (`can_start_diagnostics`, `can_arm_dry`, `can_arm_live`, `can_run_maintenance_or_ota`), and `/api/v2/session/config` controls (`standby` / `dry` / `live`, ready-ball gate, `Y12P` gain default `4×`, sheet boundary).
2. **Live Dual-Mira220 Preview, Warm `YOLO26` Overlay & Ambient NIR Health:** Captures synchronized on-demand `GREY` (`1600×1400`) snapshots via `pitrac-camd` with optional real-time `yolo26-ball-detector` (`736×544`) bounding boxes and confidence readout, plus one-click dry ambient 850 nm NIR floor health (`EXCELLENT | OK | ELEVATED_GLARE | HIGH_SUNLIGHT_GLARE`). Automatically returns `CAMERA_BUSY` if `pitrac-lm.service` holds `/run/pitrac-camera/camera.lock`.
3. **Guarded Live 850 nm Flash, Guided `strobe cal 9` & `strobe prof` Preview:** Guarded single-flash capture (`confirm_live_flash=true`, `<= 6.0 A`, `<= 80 µs`) and guided `3%`-stepped staircase + `strobe cal 9` bisection (`confirm_live_cal=true`, `<= 9.0 A`) both enforce ADC0 readback, a hard `>= 30%` open-load abort (`< 0.1 A`), and unconditional `strobe live off` in `finally:`. Includes read-only `strobe prof` burst-timing preview (`lut`, `driver`, `putter`, `short`, `mixed`).
4. **Interactive M5a / M6 RAW12 ChArUco Mono, Stereo & World Calibration:** Captures `Y12P` RAW12 (`1600×1400`, `3,360,000 B`) calibration poses plus a target-line world-registration pose into `/var/lib/pitrac/shots/charuco_v4/` with live corner feedback (`DICT_5X5_250`, `11×8`, `20 mm` / `15 mm` matching [`../../Hardware/Calibration/README.md`](../../Hardware/Calibration/README.md)), invokes `raw12_charuco_calibrator.py` for pose-disjoint mono intrinsics (`rms_px <= 0.50` native px) and joint stereo extrinsics + world leveling (`world_3d_rms_mm <= 3.0 mm`), and imports validated records through `ConfigurationManager` with automatic rollback snapshots (`intrinsics_previous`, `stereo_previous`).
5. **A/B TBYB Firmware OTA:** Supports Web `.bin` upload, preflights image SHA-256 and RP2350 TBYB metadata, stages over UART via `pitrac-boardd` (`OTA_UPDATE` lease), verifies `pitrac-rpi5-on-shutdown.sh check`, and reconciles `LINK_HIST` deltas on reboot.

---

## 4. C++20 `V2ShotPipeline` & Persist-First Shot Admission

The C++20 Board v4 pipeline in `Software/LMSourceCode/ImageProcessing/` implements:

- **`V4L2Mira220Backend`** (`v4l2_mira220_backend.hpp/.cpp`) — native V4L2/RP1-CFE media graph setup (`Y8_1X8` / `Y12_1X12`), frame-boundary `I2C_SLAVE_FORCE` master→slave switch (`0x1003=0x04 STOP_AT_FRAME → 0x10F0=0x00 → 45 ms → 0x1001 &= ~0x41 → 0x1003=0x08 → 0x10F0=0x01`), native `Y12P` black-subtracted linear digital gain (`4×` default for motion-frozen `9 A × 9–15 µs` flashes since Mira220 hardware analog gain is fixed `1×`), physical sensor commissioning, and machine-wide `flock` camera lock.
- **`RefineBallCircleSubpixel`** (`v4_ball_refiner.hpp/.cpp`) — Lambertian outside-in bright-limb radial detector with deterministic 3-point consensus circle seeding and tight Huber IRLS, plus sub-pixel centered square ball-crop extraction for `SpinPredictor`.
- **`BoardV4SessionController` & `V4RigLoader`** (`v4_shot_session.*`, `v4_rig_loader.*`) — live auto-rearm state machine (`standby`/`dry`/`live`, tee-ball ready-zone gate `IsBallInReadyZone`) and fail-closed loader for validated mono/stereo/world rig JSON from `/api/internal/config`.
- **`ShotJoiner`** (`shot_joiner.hpp/.cpp`) — associates one MCU shot report with one CAM0/CAM1 frame pair, rejects ambiguous cross-generation late frames after timeout/rearm via verified disarm + camera resynchronization, and refuses publication when ambiguous.
- **`V2PulseMatcher` & `StereoReconstructor`** (`v2_pulse_matcher.*`, `stereo_reconstructor.*`) — physical pulse-to-blob matching and calibrated stereo 3D reconstruction (`MetricValidity` explicitly marks unsupported metrics `UNAVAILABLE` rather than sending plausible zeros).
- **`V2SpinEstimator`** (`v2_spin_estimator.*`) — same-camera ball-crop pairing using continuous `cv::Vec3d` view offsets, full `R_world_from_mid`, and exact Rodrigues `log(R)/Δt` angular velocity (cross-camera spin pairing is refused).
- **`V2ShotPipeline`** (`v2_shot_pipeline.*`) — unified end-to-end join → match → stereo → spin → `ShotResult` pipeline.
- **Persist-First Simulator Deduplication** (`Software/web-server/shot_admission.py`, `db/migrations/005_board_v4_event_ledger.sql`) — atomically inserts hits by `UNIQUE(event_key)` before scheduling simulator connectors and records per-connector delivery state in `sim_delivery_ledger` for at-most-once delivery across HTTP retries and restarts.

---

## 5. Verification & Test Suites

### Python Unit & Integration Tests (Linux ARM64 or Windows)

```bash
# M0 installer & profile guard tests (8 tests)
python3 -m unittest Software/pitrac-rpi5/packaging/tests/test_m0_installer.py

# M1/M4 pitrac-boardd leases, journal, OTA, soft-fault reconcile & safety filter tests (9 tests)
python3 -m unittest Software/pitrac-rpi5/Software/boardd/tests/test_pitrac_boardd.py

# M1/M3/M5a/M6 web server, persist-first admission & calibration importer tests (11 tests)
python3 -m unittest Software/pitrac-rpi5/Software/web-server/tests/test_board_v4_integration.py

# M5a/M6 offline RAW12 ChArUco mono + stereo + world calibrator tests (4 tests, requires OpenCV + NumPy)
python3 -m unittest Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/test_raw12_charuco_calibrator.py
```

### C++20 Offline Replay & `V2ShotPipeline` Suite (13 Suites — Linux / Raspberry Pi 5 / MSVC `/W4 /WX`)

```bash
cmake -S Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests \
      -B /tmp/v4_replay_build
cmake --build /tmp/v4_replay_build -j
ctest --test-dir /tmp/v4_replay_build --output-on-failure
```

---

## 6. Live Hardware Status vs. Frozen Firmware Gate

On **2026-12-04**, Board 5 (`UID 6093584a7790419d`, firmware **`1.65` r4**, Protocol 5 `WP5` LIVE) seated under `pitrac2` (Debian 13 Trixie ARM64, kernel `6.18.50+rpt-rpi-2712`, `libcamera 0.8.0`) passed autonomous end-to-end verification of:
- Reviewed zero-unplug A/B TBYB OTA `1.64 → 1.65` (`286,612 B`, `TRIAL_BOUGHT_OK`, Partition B bought, `1.64` fallback intact in A, `power_cuts 0`, `WP0.1` `SHOT_ARMED` superloop max `145–151 µs`, `0` passes `>= 1 ms`).
- Dry ADC0 pre-flight (`200/200` DMA ringtest, widest bracket `17/40`), `BCM24/25` unclaimed, `GPIO27 = 0`, and `pitrac-boardd` soft-fault `CAM_TIMEOUT` reconcile without clearing hard/power/strobe faults.
- Dual-Mira220 native `Y12P` slave capture (`STOP_AT_FRAME 0x04` → `0x08`) + `4×` black-subtracted integer unpack (`4.63–4.91 ms`, `-7` to `-8 µs` CAM0–CAM1 skew, `0` bad rows) and calibrated `9.00 A` (`level 437`) optical sweep (`9–60 µs`), proving `Y12P 4×` delivers `118–131` ball gray levels, `YOLO26` `0.96+`, `6/6` sub-pixel Lambertian limb refinement (`0.16–0.27 px` std on unfocused lenses), and `SpinPredictor` `0 RPM` baseline (`0.958`/`0.972` match score, `0.57–0.62°`, `0` fallbacks).
- Live persist-first `POST /api/internal/shot-result` → SQLite (`shots` + `shot_events` dedup, `0` simulator deliveries for `publish_eligible: false`) → WebSocket (`20.7 ms` push).
- 180-second quiet-room soak (`beam on 2%` + DRY `shot arm`): `0` false optical triggers, `0` UART1 CRC errors (`472` frames @ `921.6 kbaud`), steady `32.3°C` (`throttled=0x0`), `5V_IN = 5.173–5.176 V`, flat service RSS/FDs.

**What remains open for physical bench work (see [`CAPABILITY_MATRIX.md`](CAPABILITY_MATRIX.md)):**
- Physical ball-pass dry-then-live `1.65` bench checks, formal 7c.2 logic-analyzer dual-exposure-skew verification, P3 lens focus ring tuning, P4 RAW12 ChArUco stereo calibration + world registration, and full 30-minute closed-enclosure garage soak (`P2`).
