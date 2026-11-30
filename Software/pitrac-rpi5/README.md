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
    MCU["RP2354B Board v4<br/>(921.6 kbaud Protocol 4 UART)"]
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
- Writes `/etc/pitrac/hardware-profile.conf` (`HARDWARE_PROFILE=board_v4`) and skips modifying `/boot/firmware/config.txt`.
- Creates the `pitrac-board`, `pitrac-cam`, `pitrac-web`, and `pitrac-board-ipc` accounts/groups.
- Builds `pitrac_lm` and `pitrac_v4_camd` via Meson (with Debian 13 Trixie `libcamera 0.8.0` compatibility guards).
- Installs `pitrac-boardd.service`, `pitrac-camd.service`, `pitrac-lm.service`, `pitrac-web.service`, and `/etc/polkit-1/rules.d/50-pitrac-web.rules`.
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

1. **Board Telemetry & Four Operational Gates:** Displays live RP2354B status, freshness (`age_ms`, `stale`), firmware version/protocol, 16-word `LINK_HIST` boot/shutdown counters, `pitrac-rpi5-on-shutdown.sh check` verdict, and the four operational gates (`can_start_diagnostics`, `can_arm_dry`, `can_arm_live`, `can_run_maintenance_or_ota`).
2. **Live Dual-Mira220 Preview & Warm `YOLO26` Overlay:** Captures synchronized on-demand `GREY` (`1600×1400`) snapshots via `pitrac-camd` with optional real-time `yolo26-ball-detector` (`736×544`) bounding boxes and confidence readout. Automatically returns `CAMERA_BUSY` if `pitrac-lm.service` holds `/run/pitrac-camera/camera.lock`.
3. **Guarded Live 850 nm Flash Snapshot:** Requires explicit operator confirmation (`confirm_live_flash=true`), caps target current (`<= 6.0 A`) and pulse width (`<= 80 µs`), walks a `3%`-stepped gate staircase with ADC0 readback and a hard `>= 30%` open-load abort (`< 0.1 A`), triggers a single synchronized flash exposure, and unconditionally runs `strobe live off` in `finally:` so the board always returns to `DRY`.
4. **Interactive M5a RAW12 ChArUco Calibration:** Captures `Y12P` RAW12 (`1600×1400`, `3,360,000 B`) calibration poses into `/var/lib/pitrac/shots/charuco_v4/` with live corner feedback (`DICT_5X5_250`, `11×8`, `20 mm` / `15 mm` matching [`../../Hardware/Calibration/README.md`](../../Hardware/Calibration/README.md)), invokes `raw12_charuco_calibrator.py` with pose-disjoint holdout validation (`rms_px <= 0.50` native px), and imports validated intrinsics through `ConfigurationManager` with automatic rollback snapshots (`intrinsics_previous`).
5. **A/B TBYB Firmware OTA:** Preflights image SHA-256 and RP2350 TBYB metadata, stages over UART via `pitrac-boardd` (`OTA_UPDATE` lease), verifies `pitrac-rpi5-on-shutdown.sh check`, and reconciles `LINK_HIST` deltas on reboot.

---

## 4. C++20 `V2ShotPipeline` & Persist-First Shot Admission

The C++20 Board v4 pipeline in `Software/LMSourceCode/ImageProcessing/` implements:

- **`V4L2Mira220Backend`** (`v4l2_mira220_backend.hpp/.cpp`) — native V4L2/RP1-CFE media graph setup (`Y8_1X8` / `Y12_1X12`), bench-proven `I2C_SLAVE_FORCE` master→slave switch (`0x1003=0x02 → 0x10F0=0x00 → 40 ms → 0x1001 &= ~0x41 → 0x1003=0x08 → 0x10F0=0x01`), physical sensor commissioning, and machine-wide `flock` camera lock.
- **`ShotJoiner`** (`shot_joiner.hpp/.cpp`) — associates one MCU shot report with one CAM0/CAM1 frame pair, rejects ambiguous cross-generation late frames after timeout/rearm via verified disarm + camera resynchronization, and refuses publication when ambiguous.
- **`V2PulseMatcher` & `StereoReconstructor`** (`v2_pulse_matcher.*`, `stereo_reconstructor.*`) — physical pulse-to-blob matching and calibrated stereo 3D reconstruction (`MetricValidity` explicitly marks unsupported metrics `UNAVAILABLE` rather than sending plausible zeros).
- **`V2SpinEstimator`** (`v2_spin_estimator.*`) — same-camera ball-crop pairing using continuous `cv::Vec3d` view offsets, full `R_world_from_mid`, and exact Rodrigues `log(R)/Δt` angular velocity (cross-camera spin pairing is refused).
- **`V2ShotPipeline`** (`v2_shot_pipeline.*`) — unified end-to-end join → match → stereo → spin → `ShotResult` pipeline.
- **Persist-First Simulator Deduplication** (`Software/web-server/shot_admission.py`, `db/migrations/005_board_v4_event_ledger.sql`) — atomically inserts hits by `UNIQUE(event_key)` before scheduling simulator connectors and records per-connector delivery state in `sim_delivery_ledger` for at-most-once delivery across HTTP retries and restarts.

---

## 5. Verification & Test Suites

### Python Unit & Integration Tests (Linux ARM64 or Windows)

```bash
# M0 installer & profile guard tests (7 tests)
python3 -m unittest Software/pitrac-rpi5/packaging/tests/test_m0_installer.py

# M1 pitrac-boardd leases, journal, OTA & safety filter tests (6 tests)
python3 -m unittest Software/pitrac-rpi5/Software/boardd/tests/test_pitrac_boardd.py

# M1/M3/M5a web server, persist-first admission & calibration importer tests (6 tests)
python3 -m unittest Software/pitrac-rpi5/Software/web-server/tests/test_board_v4_integration.py

# M5a offline RAW12 ChArUco calibrator tests (2 tests, requires OpenCV + NumPy)
python3 -m unittest Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/test_raw12_charuco_calibrator.py
```

### C++20 Offline Replay & `V2ShotPipeline` Suite (Linux / Raspberry Pi 5)

```bash
cmake -S Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests \
      -B /tmp/v4_replay_build
cmake --build /tmp/v4_replay_build -j
ctest --test-dir /tmp/v4_replay_build --output-on-failure
```

---

## 6. Live Hardware Status vs. Frozen Firmware Gate

On **2026-11-29**, Board 5 (`UID 6093584a7790419d`, firmware **`1.23`**) seated under `pitrac2` (Debian 13 Trixie ARM64, kernel `6.18.50+rpt-rpi-2712`, `libcamera 0.8.0`) passed autonomous end-to-end verification of:
- Reviewed A/B TBYB OTA `1.12 → 1.23` (`256,484 B` in `3.7 s`, `0` retries, `1.12` fallback intact, `LINK_HIST` clean-shutdown deltas).
- Dry ADC0 pre-flight (`9 codes` offset, `200/200` DMA ringtest), `BCM24/25` unclaimed, `GPIO27 = 0`.
- Dual-Mira220 native `GREY` / `Y12P` RAW12 capture, native I²C slave switch, and **20/20** Board 5 `cam trig` handshake pairing (`mean |dt| = 8.4 µs`, `max = 9.0 µs`, `0` drops).
- Guarded live 850 nm flash (`33%` gate, `50 µs`, `4.293–4.322 A` plateau, `0.215 mC`, auto-disarmed to `DRY`) + real `YOLO26` (`96%`/`97%` conf on CAM0/CAM1) + `SpinPredictor` (`0.17°` error on synthetic `+20°` rotation).
- Live persist-first `POST /api/internal/shot-result` deduplication across duplicate `event_key` retries.

**What remains `BLOCKED` (see [`CAPABILITY_MATRIX.md`](CAPABILITY_MATRIX.md)):**
- Protocol 4 (`1.23`) does **not** yet implement `SHOT_PATH_PLAN.md` WP0–WP6 detected-pass arming, live-readiness attestation, or binary UART shot reports. `pitrac-boardd` therefore fails closed (`CAPABILITY_UNAVAILABLE` on `arm_shot`, `can_arm_live=false`), keeping M4–M7 unattended live detected-shot execution honestly **`BLOCKED`** until reviewed WP0–WP6 firmware and formal 7c.2 logic-analyzer skew verification pass.
