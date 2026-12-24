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
- Builds `pitrac_lm`, `pitrac_v4_camd`, and `pitrac_v4_replay` via Meson (with Debian 13 Trixie `libcamera 0.8.0` compatibility guards).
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

- **`V4L2Mira220Backend`** (`v4l2_mira220_backend.hpp/.cpp`) — native V4L2/RP1-CFE media graph setup (`Y8_1X8` / `Y12_1X12`), frame-boundary `I2C_SLAVE_FORCE` master→slave switch (`0x1003=0x04 STOP_AT_FRAME → 0x10F0=0x00 → 45 ms → 0x1001 &= ~0x41 → 0x1003=0x08 → 0x10F0=0x01`), native `Y12P` black-subtracted linear digital gain (`4×` default for motion-frozen `9 A × 9–15 µs` flashes since Mira220 hardware analog gain is fixed `1×`), always-on `raw12_tight` retention when `shot_analogue_gain >= 2` (`backend.SetRetainRaw12` in `lm_main.cpp`) so 12-bit refinement and linear spin crops run even with archival off, physical sensor commissioning, and machine-wide `flock` camera lock.
- **`RefineBallCircleSubpixel`** (`v4_ball_refiner.hpp/.cpp`) — Lambertian outside-in bright-limb radial detector operating on true 12-bit RAW12 (`raw12_saturation_dn = 4080` DN, unclipped gain-matched linear DN sampling when `HasValidRaw12`) with grey8 fallback, sibling-ball neighbor exclusion, bounded `[0.72·r0, 1.15·r0]` peak band, deterministic 3-point consensus seeding, tight Huber IRLS, honest YOLO-limb fallback `blur_px` measurement when partial shadow/turf arcs defer center refinement to YOLO26, and **`ExtractSquareBallCropLinear`** producing sub-pixel centered `CV_32FC1` gain-matched linear crops (`max(0, (raw12 - ped12) * clamp(digital_gain, 1, 16) / 16.0) + 12.0` without 255 cap) for `SpinPredictor`.
- **`BoardV4SessionController` & `V4RigLoader`** (`v4_shot_session.*`, `v4_rig_loader.*`) — live auto-rearm state machine (`standby`/`dry`/`live`/`live_once`), explicit `ready_gate` (`p6_required` fail-closed default with sensor-agnostic 3D physical tee-ball gate `IsBallInReadyZone3D`, `min_behind_sheet_m = 0.042` m clamped `[0.015, 0.12]` m, and AR mat-trapezoid projection vs. `mat_mark_bypass` enforcing mandatory `>= 2000 ms` post-shot cooldown in both `DRY` and `LIVE`), `2.0 s` post-live-shot photodiode cooldown, and fail-closed loader for validated mono/stereo/world rig JSON from `/api/internal/config`.
- **`ShotJoiner`** (`shot_joiner.hpp/.cpp`) — associates one MCU shot report with one CAM0/CAM1 frame pair, rejects ambiguous cross-generation late frames after timeout/rearm via verified disarm + camera resynchronization, classifies MCU-refused/aborted attempts (`JoinOutcome::kShotRefusedOrAborted` / `SHOT_REFUSED_OR_ABORTED`), and refuses publication when ambiguous.
- **`V2PulseMatcher` & `StereoReconstructor`** (`v2_pulse_matcher.*`, `stereo_reconstructor.*`) — physical pulse-to-blob matching (positive-right `vx*fy - vy*fx` HLA, noise-floor/margin timing ambiguity rejection, linear-vs-hinge bounce/rolling `trajectory_model` classification with constrained along-track deceleration `v0` fit for `>= 4`-point `>= 40 ms` `MAT_ROLLING` putts, `FIRST_OBSERVED_PULSE_MIDPOINT` provenance), diagnostic 2-ball stereo launch-angle recovery (`STEREO_2BALL_ANGLES_ONLY` with VLA bounded `<= 0.5°` airborne and `STEREO_2BALL_HLA_ONLY`; `speed`/`spin` `null`, `publish_eligible = false`), and calibrated stereo 3D reconstruction (`MetricValidity` explicitly marks unsupported metrics `UNAVAILABLE` rather than sending plausible zeros).
- **`V2SpinEstimator` & `SpinSurface`** (`v2_spin_estimator.*`, `spin_surface.*`, `spin_predictor.*`) — same-camera ball-crop pairing using continuous `cv::Vec3d` view offsets, O(1) `PassesSpinPreGates` (`max_blur_px = 10.0`, `max_neighbor_overlap_fraction = 0.25`), `MakeSurfaceInput` `CV_32FC1` linear input support with **`kPreSpecRatio = 2.0f * ball_median`** pre-Gaussian specular cap, proper `SO(3)` determinant/orthogonality validation, asymmetric Z `[-24, +108]°` (`ComputeCameraSpinZRangeDeg`, widened to `[-55, +108]°` RH / `[-108, +55]°` LH for `MAT_ROLLING` and `< 5 m/s` `AMBIGUOUS_ROLL_VS_FLIGHT` putts via `SpinShotHint`), `max_c4_stereo_pairs = 4`, and the strict **3-tier solver** (`Tier 1` Pass-1/Pass-2 stereo-agreed `R_mid` → `Tier 2` `SolveJointWorldOmegaSpin` multi-interval/stereo $E_2(\omega)$ unwrapper for `dt >= 3.512 ms` → `Tier 3` Guard-C solo for `dt < 3.512 ms` requiring `score >= 0.52`, `peak_margin >= 0.10`, forward backspin `>= 0`).
- **`V2ShotPipeline` & `pitrac_v4_replay`** (`v2_shot_pipeline.*`, `v4_replay_cli.cpp`) — unified end-to-end join → bit-exact `DetectGray` → match → stereo → spin → `ShotResult` pipeline (including Option 1A live publishing with `vla = 0.0°` for verified `>= 4`-point stereo `MAT_ROLLING` putts while keeping sparse/noisy/fast/mono/ambiguous rolls withheld) plus strict RFC-8259 reproducible offline replay CLI (`--use-raw12` fail-closed when missing, `--no-c4-fallback`, `--flight-dir FX,FY`).
- **Opt-in Lossless Dataset Archiver** (`v4_dataset_archive.*`) — enabled only when `PITRAC_V4_DATASET_DIR` (plus optional `PITRAC_V4_DATASET_TAG`) is set in `pitrac_lm`; writes immutable content-addressed `<dir>/rigs/rig_<sha256_16>.json`, preserves archive `input_source`, `pipeline_config_json`, and NCNN `.param`/`.bin` SHA-256 provenance, appends every non-idle join (clean or failed) to `<dir>/attempts.jsonl`, records `ready_gate`, `require_ready_ball`, `mcu_end_name`, `adc_watch_window_us`, and `shot_ext` in `attempts.jsonl`/`meta.json`, and archives per-shot tight `.raw12` (`Y12P`, `3,360,000 B`), lossless `P5` `_grey8.pgm`, and RFC-8259 `meta.json` strictly after simulator publish.
- **Persist-First Simulator Deduplication & Boundaries** (`Software/web-server/shot_admission.py`, `sim_manager.py`, `sims/`, `db/migrations/005_board_v4_event_ledger.sql`) — atomically inserts hits by `UNIQUE(event_key)` before scheduling simulator connectors, rejects malformed/non-finite Board v4 payloads (HTTP `400`), admits verified live stereo `AIRBORNE_BALLISTIC` and `MAT_ROLLING` (`vla = 0.0°`) shots subject to per-connector `STEREO` range validation, and withholds stale (`> 15 s`), cross-session, `MONO_ESTIMATE`, `BOUNCE_OR_IMPULSE`, `AMBIGUOUS_ROLL_VS_FLIGHT`, non-publishable `MAT_ROLLING`, and out-of-range `STEREO` shots without silent clamping (`WITHHELD` in `sim_delivery_ledger`).

---

### Pre-data checks after moving a rigid pod

With focus locked, capture a **new synchronized world pair** and choose **World-Only (Keep Stereo)**. The standalone alternative is `raw12_charuco_calibrator.py --world-only --existing-stereo stereo.json --cam0-intrinsics cam0.json --cam1-intrinsics cam1.json --world-cam0 world0.raw12 --world-cam1 world1.raw12 --board-placement vertical_facing_lm --output updated.json`. Use the actual placement. Collinear corners cannot certify a world frame; a low residual alone cannot verify target direction, vertical, or mat height. Verify those independently, check the resting-ball view if the ready gate is enabled, and reload the LM after an import. Positive HLA means right of target (`forward × up`), including for a left-handed target.

For each non-idle join, `attempts.jsonl` and any corresponding `meta.json` record `flight_dir_horiz_world`, configured `beam_duty_pct`, nullable `live_applied_beam_duty_pct` from that generation's post-arm status, `enable_c4`, `ready_gate` (`"p6_required" | "mat_mark_bypass"`), `require_ready_ball`, `mcu_end_name`, and `adc_watch_window_us`. The bundle's `report` retains firmware `hand`, `pattern_mode`, `first_delay_us`, the full 16-bit `adc_sat_samples`, and the pulse train. Missing evidence stays `null`. A fired report requires ordered, non-overlapping pulses with finite unsigned rise times and positive widths. A valid tail beyond the active ADC0 watched window (**`30 ms` on FW `<= 1.74`** vs. **`28 ms` on FW `1.75+`** [`kAdcWatchWindowV175Us`]) is retained but never current-verified. These are **capture** fields; replay does not yet restore all of them.

Do not count an unknown applied duty as a verified sweep point. Normal supervised lease release disarms LIVE and clears duty evidence; a separate external LIVE arm does not establish that evidence. Firmware 1.73's live shot arm enables the beam (microphone backup is not proof of a beam-off trial); genuine beam-off **`MIC_ONLY` (`CAP_F_MIC_ONLY_BEAM_OFF`)** requires Firmware **`1.74+`**.

### Supervised single-shot mode (software validation only)

`live_once` is distinct from continuous `live`. It requires an active RAW12 archive, working detector, validated stereo/world rig, both camera probes and a matching configured duty. LM startup only requests supervision. The existing calibration-only button still returns to DRY. The separate one-shot calibration can transfer a verified solve directly back to the original camera connection; **it does not authorize a shot**. A new operator confirmation is required, and the configured P6 ready-ball policy still applies. Use **Stop LM** to cancel. No browser badge, calibration success or saved mode is proof of hardware readiness.

The first terminal join, including a failed join, ends the attempt. The LM requests verified LIVE OFF before processing and exits instead of rearming. If OFF is unverified, the diagnostic archive may be retained but no image-ready notifications, hit delivery or shot heartbeat are sent. Idle poll slices are not shots. The selected mode is saved, but the authorization is not: restart requires new supervision. After the pilot restore standby and P6. See [board ownership and timeouts](Software/boardd/README.md#supervised-one-shot) and the [API](Software/web-server/API_DOCUMENTATION.md).

**Matched installation required:** the LM, daemon, web application and [LM service unit](packaging/templates/pitrac-lm.service.template) must be reviewed together. Handled one-shot startup failures, lease loss and degraded completion use exit status `78`, excluded from `Restart=on-failure` by `RestartPreventExitStatus=78`. An older unit does not have this exclusion. Verify the effective unit before bench acceptance. No firmware changes; software tests are not bench qualification.

## 5. Verification & Test Suites

### Python & Node Unit / Integration Tests (Linux ARM64 or Windows)

```bash
# M0 installer & profile guard tests (25 tests total: 24 in test_m0_installer.py + 1 in test_camera_lock_permissions.py; 1 POSIX AF_UNIX test skipped on Windows)
python3 -m unittest discover -s Software/pitrac-rpi5/packaging/tests -p "test_*.py"

# M1/M4 pitrac-boardd leases, journal, OTA, soft-fault reconcile, mic telemetry & safety filter tests (85 tests)
python3 -m unittest discover -s Software/pitrac-rpi5/Software/boardd/tests -p "test_pitrac_boardd.py"

# M1/M3/M5a/M6 web server, persist-first admission, strobe ChArUco & calibration importer tests (890 def test_ across Software/web-server/tests/, incl. 25 integration + 38 wave2)
python3 -m unittest discover -s Software/pitrac-rpi5/Software/web-server/tests -p "test_board_v4_integration.py"

# /board-v4 Cockpit status freshness, ready_gate selector, trigger config & preflight invalidation tests (24 tests)
node --test Software/pitrac-rpi5/Software/web-server/tests/board_v4_status.test.cjs

# M5a/M6 offline RAW12 ChArUco mono + stereo + world calibrator tests (8 tests; requires OpenCV, NumPy, jsonschema and repo root)
python3 -m unittest discover -s Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests -p "test_raw12_charuco_calibrator.py"
```

### C++20 Offline Replay & `V2ShotPipeline` Suite (`46/46` `test_v4_pipeline` + `9/9` `test_cone_refiner` + `7/7` `test_zero_ml_spin` — Linux ARM64 GCC `-Werror` / MSVC `/W4 /WX`)

```bash
cmake -S Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests \
      -B /tmp/v4_replay_build
cmake --build /tmp/v4_replay_build -j
ctest --test-dir /tmp/v4_replay_build --output-on-failure
```

---

## 6. Live Hardware Status vs. Frozen Firmware Gate (`2026-12-24`)

Formal independent release review last completed at **Firmware `1.74` r2 (`PASS`, Prototype-Ready / Bench-Bring-Up gate)** along with Stage 1 `LIVE-once` R4 (`PASS`) and Phase 2 `r3` (`GO — Supervised Prototype Data Collection`, simulators off). Board 5 (`UID 6093584a7790419d`) subsequently ran live prototyping shots through `1.74`–`1.85` and is **LIVE & TBYB self-committed on FW `1.86` (`Dec 23 2026 05:59:15`, `pitrac.bin = 325,308 B`, `caps = 0x0000007f` `CAPS_OUTDOOR_SHUTTER`, Partition A `0x002000`, `1,016 KiB` streaming OTA slot, `1.85` fallback intact in Partition B `0x100000`, `mode = short` auto-synced by `boardd`, `effective_piv_period_us = 8350` / `119.8 fps`, `outdoor_hold_us = 120`, `outdoor_max_hold0_us = 1500`, `pitrac-lm` stopped)** on the **`MidB200` rig** (`B = 196.70 mm`, `CAM0 +8.0°`, `CAM1 -17.3°`, `28.1°` horizontal uprange light sheet + `1.5 mm` photodiode slit: `L_eff,⊥ = 35.12 ± 2.04 mm`, `2.15%` CV depth-adjusted, `18/18 = 100%` clean `DQ_OK`, `0%` saturation). Pi 5 (`pitrac2`) runs **SW `v1.87` Unified Zero-ML Vision Pipeline** (deployed `2026-12-24`, backup `/var/backups/pitrac-pre-187-20261224T113357Z`, `ZERO_ML_RELIEF_STEREO` default, opt-in `--spin-backend spincnn` / `PITRAC_V4_SPIN_BACKEND=spincnn`, active dataset `/var/lib/pitrac/shots/dataset_midb200_187_roi1000_v1` [`midb200_187_roi1000`]). Board 1 (`COM5`) remains silicon-verified on FW `1.79`. Earlier live Board 5 + `pitrac2` (`0°`-yaw cams / `12°` uprange sheet) milestones verified:
- Reviewed zero-unplug A/B TBYB OTA progression through **`1.72 → 1.73`** (`TRIAL_BOUGHT_OK`, `RECONCILED`, Partition B bought, `1.72` r2 fallback intact in Partition A, `power_cuts 0`, `boots 24`, `shutdown_clean 19`, `faults +0`, `adc ringtest 200/200 PASS`, live dry smoke of `shot param list`, `shot pat custom`, `shot mic backup ... custom`, `shot pat gaps`, and safety bounds refusal PASS).
- **7c.2 formal dual-Mira220 logic-analyzer verification PASSED (2026-12-09):** `4–16 ns` inter-camera exposure skew, `12/12` paired frames, `CAM_TIMEOUT` recovery PASS, `power/control="on"` + `autosuspend_delay_ms = 10000` udev rule persisted across reboot, `0` kernel camera errors.
- **`12°` rigid-pod P3 focus & P4 strobe-lit RAW12 ChArUco VALIDATED (2026-12-11):** `CAM0` `0.234 px`, `CAM1` `0.181 px`, stereo baseline `234.53 mm`, **stereo holdout `0.120 px`**, Sampson RMS `0.165 px`, **world 3D RMS `0.108 mm`** (`max 0.219 mm`).
- **Live `1.71`/`1.72` multi-club hits (`42` lossless `.raw12` bundles across `dataset_yaw12_v1` + `dataset_yaw12_v2`):** Verified `detect path 39.90 mm`, J7 Ready LED + `IsBallInReadyZone3D` AR trapezoid, **`22/22` exact `2.20 s` post-shot re-arms** (zero `11 s` blackouts), **`1.72-B` acoustic backup (`mic_backup=1`) full-stereo solves up to `99.8 mph`**, `shot probe 10` (`9,026 mA`, `-8.0 µs` skew), **`173–175 ms` live 3D spin latency**, **`4.2 / 3.2 px` stereo gate + `0.25` multi-exposure neighbor-overlap guard** (`18 → 22` publishable stereo shots across `42` bundles, `0` false positives), and **`C4` Pass-2 stereo-corroborated spin fallback** (`4/7` on `v1`).
- Live persist-first `POST /api/internal/shot-result` → SQLite (`shots` + `shot_events` dedup) → WebSocket (`20.7 ms` push), dry ADC0 pre-flight (`200/200`), `BCM24/25` unclaimed, `GPIO27 = 0`, and 180-second quiet-room soak (`0` false triggers, `0` UART1 CRC errors).

**Gate status & what remains next (see [`CAPABILITY_MATRIX.md`](CAPABILITY_MATRIX.md) & [`INDEPENDENT_REVIEW_v4_phase2_r3.md`](INDEPENDENT_REVIEW_v4_phase2_r3.md)):**
- **Stage 1 (`LIVE-once` R4):** Independent review **`PASS`** (`0` blockers). **Phase 2 `r3`:** Independent review **`GO — Supervised Prototype Data Collection`** (`0` Bucket A blockers, simulators disabled).
- **Pi-side Firmware `1.74`–`1.81` + SW Option 1A integration (`0d72948` + uncommitted `1.81` / Option 1A) deployed live on `pitrac2` (backup `/var/backups/pitrac-pre-opt1a-181-20261219T130332Z/`):**
  - FW `1.80` (`0d72948`): Multi-Frame `87 fps` PIV (`2` strobe frames + `1` BG frame, `LINK_SHOT_FRAMES 0x0B`, `11.50 ms` period); FW `1.81`: non-clipped slow `SHORT` putt fallback (`UPSTREAM_PUTTER`) and `< 4.0 m/s` multi-frame pulse trim (`25 µs → 15 µs`).
  - Live `dataset_yaw0_179_raw12_alt56_v1` (`21` shots on `1.79` + `6307b22`) and `dataset_midb200_180_mf_v1` (`26` shots on `MidB200` `1.80` MF-PIV: **`17/18 = 94.4%` published shots with valid stereo spin**, `14/17` pure `PASS1`).
  - Full 10-dataset historical replay (`N = 151` shots, 100% SHA-256-matched rigs) via installed `/usr/lib/pitrac/pitrac_v4_replay` with **Option 1A** (`MAT_ROLLING_PUTT_SOLVED`, `VLA = 0.0°`, KKT horizontal deceleration `v0` fit, tri-state `BounceEvidence`, `SpinHintCallback` `reverse_z_deg = 55.0°`, GSPro eligible; E6/OGS fail closed): **zero regressions**, `publish_eligible` `77 → 82` (including `q10_g10`: `2.416 m/s = 5.40 mph`, `VLA=0.0°`, `HLA=+3.89°`, `-76/+80 RPM` `PASS1_STEREO_AGREED`).
- **2026-12-24 current deployment on Board 5 / `pitrac2` — FW `1.86` + SW `v1.87` Unified Zero-ML Vision Pipeline (backup `/var/backups/pitrac-pre-187-20261224T113357Z`):**
  - **FW `1.86` (`Dec 23 2026 05:59:15`, `325,308 B`, `8.4 s` streaming OTA, `0` retries, `~698 KiB` free in `1,016 KiB` Partition A, `1.85` fallback in B):** Outdoor shutter mode (`CAPS_OUTDOOR_SHUTTER` `0x40`, `outdoor_hold_us = 120`, `outdoor_max_hold0_us = 1500`), `GPIO11` ring-LED trigger polish (`500 ms` OFF → `4 s` slow blink → solid), `704/704` host CTests, `elf_audit.py` PASS.
  - **SW `v1.87` Unified Zero-ML (`pitrac2`, active dataset `/var/lib/pitrac/shots/dataset_midb200_187_roi1000_v1`):** Track 4 classical `strobe_bg` primary detector + Sprint A perspective sphere-cone tangent 3D refiner + Sprint B default `ZERO_ML_RELIEF_STEREO` spin solver (opt-in `--spin-backend spincnn` retained). Verified **`46/46`** `test_v4_pipeline`, **`9/9`** `test_cone_refiner`, **`7/7`** `test_zero_ml_spin`, **`85/85`** `boardd`, **`24/24`** Cockpit JS. Blind Tier-A scorecard (`21/24` golden): **`0.071 mph`** speed MAE, **`0.039°`** VLA, **`0.114°`** 3+p HLA, **`46.4 RPM`** 3D spin MAE (`22.5 ms` med spin vs `286.9 RPM` / `256.7 ms` `spincnn`). Full `143`-bundle replay: **`91/89/82`** MidB200, **`0/11`** outdoor FPs.
- **Historical `2026-12-21` deployment on Board 5 / `pitrac2` — FW `1.82` + `SW-2` + `SW-3` + `SW-4` + patched `mira220.ko` (backup `/var/backups/pitrac-pre-sw234-182-20261221T115913Z`):**
  - **FW `1.82` (`Dec 20 2026 15:29:15`, UART OTA, TBYB bought itself in Partition A `0x002000`):** `pitrac.bin = 318,300 B` (`+592 B` vs `1.81`, `+1,188 B` headroom under `319,488 B` `FWU_STAGE_BYTES`), SHA-256 `573C882B09B26EE7F337D47C4F758ED0645A05C6B1BC55B940DC51052899C12C`; `pitrac.uf2 = 636,928 B`, SHA-256 `38A6B7E95E64F758E86DC72AFE3884CE389790B2DC4A3E7DA28BB809D3A071C5`; `elf_audit.py` PASS (`free_above_heap = 12,836 B` / `12.54 KiB`), host CTests `665/665 PASS`. Adds pre-edge rolling quiet `adc_baseline` latch (`<= thr_low` double-buffered `256`-sample blocks, preserving `DQ_WINDOW_CLIP | DQ_NO_CROSSING` / `SHOT_FB_WINDOW_CLIP_PUTTER` on `> 30.72 ms` transits) and ROI-ready `STROBE_PIV_PERIOD_MIN_US = 4500u` (`piv_period_us ∈ [4500, 25000]`, default `11500`) + shared `strobe_multiframe_crossovers()` (`12/18 m/s` scaled dynamically).
  - **Native ARM64 build & tests:** GCC 14.2.0 + OpenCV 4.13.0 strict `-Werror` `test_v4_pipeline` **`39/39` suites PASS**; installed `/usr/lib/pitrac/{pitrac_lm,pitrac_v4_camd,pitrac_v4_replay}`, `hardware-profile.sh`, `boardd`, and `web-server`.
  - **`SW-2`:** Stage-C (C4)→Tier-2 seed-leak fix (`B4`), `12-bit sqrt` Anscombe tone-map (`C2`, `MakeSurfaceInputNormalized` only; Stage-1 NCNN untouched), end-to-end `adc_asym_q8` persistence into `meta.json`, and `2a OPTICAL_ONLY` passive `ADC7` logging via `shot mic log` (`0 B` FW flash). Full `N = 151` replay: **`+5` net spin locks (`38 → 43`; `36 → 40` on `108` RAW12; `s954486787_q5_g5` solved `-638/-1032/-95` via `TIER2_JOINT_OMEGA_STEREO`)**, `0` kinematics diffs, `0` legacy `meta.json` regressions.
  - **`SW-3`:** Patched `mira220.ko` (`srcversion = A3B86AD4CCE4369EDA8AC0C`, `patch_sha = 89f99762...`, `install-mira220.sh --check` PASS), `V4L2Mira220Backend` `.set_selection` + `pitrac-camd` ROI + `ApplyRoiToRigCalibration` (raw `[1600, 1400]` `rig.json` / `rig_sha256` invariant) + `boardd` `piv_period_us` + `board_v4.js` `cy - roi_y` fix. Live Mira220 silicon (passive ambient free-running, `N = 40` frames/cam, `0` drops/errors, `±0.001 ms` jitter, zero strobe): `1600×1400` = `11.218 ms` (**`89.14 fps`**, `282 µs` slack under `11500`); `1600×1000` = `8.051 ms` (**`124.21 fps`**, `299 µs` slack under `8350`); `1600×900` = `7.259 ms` (**`137.76 fps`**, `291 µs` slack under `7550`). Real-silicon `VSTART` (`0x107d`) row-shift proof: `cam0` (`11-0054`) `best_dy = 260` vs expected `260` (`0 px` err), `cam1` (`10-0054`) `best_dy = 240` vs expected `240` (`0 px` err), `full_frame: true` ChArUco fallback verified live; default `pitrac-camd` restored to `1600×1400` (`roi_y = 0`).
  - **`SW-4`:** Cleaned `/board-v4` Web UI (`Session` | `Calibration` | `Bench & Firmware` tabs + persistent `Advanced` toggle default OFF, single shared Dual Preview card, retired `2a-LUT` / `t1_a` 10 µs / duplicate `Stop LM` buttons, `#v4-trig-opt-piv-period` dropdown, hidden broken V1–V3 nav links on `is_board_v4`, `/` golfer HUD links routed to `/board-v4`), verified live on `:8080`.
- **Next steps:**
  1. Run live **`v1.87` indoor session** (`dataset_midb200_187_roi1000_v1`) across putts, wedges, irons, and driver to verify live `ZERO_ML_RELIEF_STEREO`, sub-`100 ms` airborne / `~250 ms` putt e2e latency, `Auto`/`Putt` mode, `mode=short` auto-sync, `FW 1.86` `GPIO11` ring-LED trigger polish, and `60 s` wave-to-wake auto-rearm.
  2. Run **`1E` commercial reference LM** side-by-side comparison against the deployed `v1.87` Zero-ML pipeline.
  3. Run **outdoor `120 µs` shutter + `940 nm` filter A/B** field test, then gated `1.88+` `FW-4` trigger-delay cut + `SW-3`/`FW-5` mid-shot Mira220 expanding ROI; complete 30-min garage soak (`P2`), live sim delivery (`P10`), 50-shot benchmark (`P11`), and `.deb` packaging (`I7`).
