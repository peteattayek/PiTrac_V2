<!-- SPDX-License-Identifier: GPL-2.0-only -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# M0 Frozen Firmware Capability-and-Evidence Gate (Board v4 / PiTrac V2)

**Audit date:** 2026-12-01 (Checkpoint 2 `1.46` Protocol 5 DRY ONLY software gate PASSED; Board 5 live `1.23` evidence retained; Board 5 `1.46` dry bench acceptance pending)  
**Audited `PiTrac_V2` commits:** `9f532efe985c2265aa5e5c576c6be64ff6f2b693` (live Board 5 `1.23`, Protocol 4) and `0e39ec079b7d5c70f4816561ec00376007bd0d3b` (Checkpoint 2 `1.46` DRY ONLY, Protocol 5)  
**Audited upstream `PiTracLM/PiTrac` base:** `feature/pico` @ `f198139`  
**Independent software review verdicts:**
- `1.23` (Protocol 4): `Hardware/firmware/captures/review_2026-11-27_v1.23/INDEPENDENT_REVIEW_v1.23.md` (`PASS`, live-verified on Board 5)
- `1.46` (Protocol 5, Checkpoint 2 DRY ONLY): `Hardware/firmware/captures/review_2026-11-30_v1.46/INDEPENDENT_REVIEW_v1.46.md` (`PASS`, 0 blocking, 0 non-blocking; software & artifact gate only — NOT flashed yet)  
**Live Board 5 (`UID 6093584a7790419d`) + `pitrac2` bring-up evidence (2026-11-29):**
- Reviewed A/B TBYB OTA `1.12 → 1.23` PASS (`256,484 B` in `3.7 s`, `0` retries, bought itself in Partition B `0x100000`, `1.12` fallback intact in Partition A `0x002000`; `LINK_HIST` deltas: `boots 13→14`, `shutdown_req 6→7`, `pi_down_in_time 6→7`, `power_cuts 0→0`, `faults 2→2`).
- Protocol 4 ticketed CLI + 3-user `SO_PEERCRED` (`pitrac-boardd` / `pitrac-camd` / `pitrac-web`) + narrow polkit `pitrac-lm.service` lifecycle PASS; `BCM24/25` unclaimed (`no`), `GPIO27 = 0`.
- Dry ADC0 pre-flight PASS: `adc 0 4096 = 9 codes (0.0073 V)`, `adc ringtest 100 = 200/200 covered` (widest bracket `14 cycles ≤ 40`).
- Native V4L2/CFE dual-Mira220 (`GREY` `1600×1400` + `Y12P` RAW12) + native I²C slave switch + 20/20 Board 5 `cam trig` handshake soak PASS (`mean |dt| = 8.4 µs`, `max = 9.0 µs`, `0` drops, `0` spurious frames).
- Guarded live 850 nm flash test (`33%` gate, `50 µs`, `4.293 A` plateau, `0.215 mC`, `within limits`, disarmed to `DRY`) + real NCNN `yolo26-ball-detector` (`736×544`, `~62 ms`, `95.9%`/`96.7%` ball conf on CAM0/CAM1) + `spin-predictor` (`PredictContinuous` + `V2SpinEstimator`, `0.17°` error on `+20°` rotation, `match_score = 0.996`) PASS.
- Formal 7c.2 logic-analyzer dual-exposure-skew review and WP0–WP6 detected-pass firmware remain required before unblocking M4–M7 live detected shots.

> **Binding Rule (Rev 3.1 §4):** Milestones are gated on **reviewed, bench-proven firmware capabilities**, never on a version number, a ping, or an unimplemented paper spec. Any capability not yet reviewed and bench-qualified leaves its dependent hardware milestone **`BLOCKED`**.

## 1. Frozen Firmware & Hardware Evidence Matrix

| Capability | Status (2026-11-29) | Supplying Op / Pin | Min Reviewed FW & Client Rev | Required Bench Evidence | Behavior When Unavailable |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Product / Image Info, Power & Fault Status** | **`LIVE-VERIFIED` (1.12 & 1.23)** | `LINK_PING` (`0x01`), `LINK_INFO` (`0x02`), `LINK_STATUS` (`0x03`). *(Fixed responses carry image version & build stamp — NOT physical board UID or MCU ticket session.)* | Bought `1.12` (Board 5); bought `1.23` (`Nov 27 2026 22:52:29`, BIN SHA-256 `20C16DD5…2570A641`) | Board 5 §8 + 1000/1000 pings PASS (1.12); Board 5 live `1.23` `pitrac-boardd` + `/board-v4` verification PASS (2026-11-29) | Fail closed: offline / unreachable |
| **Halt Telemetry (16 Words)** | **`LIVE-VERIFIED` (1.12 & 1.23)** | `LINK_HIST` (`0x04`) — 16× `u32` words (`Hardware/firmware/src/telemetry.h`) | Bought `1.12` / bought `1.23` | Board 1 §8.6 + Board 5 live `1.12 → 1.23` normal-shutdown deltas PASS (`boots 13→14`, `pi_down_in_time 6→7`, `power_cuts 0→0`) | Hide boot deltas; mark `UNAVAILABLE` |
| **A/B TBYB Firmware Update** | **`LIVE-VERIFIED` (1.12 → 1.23)** | `UPD_BEGIN` (`0x10`), `UPD_DATA` (`0x11`), `UPD_END` (`0x12`), `UPD_APPLY` (`0x13`), `UPD_ABORT` (`0x14`), `UPD_STATUS` (`0x15`) | Bought `1.12` (partitioned A/B) → bought `1.23` | Board 1 §8.9/8.10 PASS; Board 5 live OTA `1.12 → 1.23` PASS (`256,484 B` in `3.7 s`, `0` retries, bought in Partition B, `1.12` intact in A) | Refuse update (`NO_SLOT`) |
| **Ticketed Diagnostics CLI (Protocol 4)** | **`LIVE-VERIFIED` (1.23); formal §8.11 log open** | `CLI_BEGIN` (`0x23`), `CLI` (`0x20`), `CLI_OUT` (`0x21`), `CLI_ABORT` (`0x22`) — introduces 32-bit `session` + 32-bit `ticket` | Bought `1.23` + matching `pitrac_link.py` (SHA-256 `9D64A6DD…3868A8F4`) | Confirm review PASS (`1.23`, 349/349 host, 141/141 Pi client, 210 mutations) + live Board 5 `1.23` `pitrac-boardd` dry ADC0 / supervised CLI / guarded flash PASS (2026-11-29); formal owner §8.11 checklist sign-off in `PROGRESS.md` remains open | Disable CLI maintenance; degrade to `MONITOR_ONLY` on Protocol 1 (`1.12`) |
| **Dry Camera Test Trigger** | **`CLI-ONLY` (`cam trig` / `cam shot`); 7c.2 LA review open** | Protocol 4 `CLI` invoking `cam trig` / `cam shot`; exposes **one combined `t_cam`** (`detect_cycles` when both strobes read high, `src/camera.h`) | Bought `1.23` | Board 5 `1.23` live 20/20 native I²C slave dual-Mira220 pairing PASS (`mean |dt| = 8.4 µs`, `max = 9.0 µs`, `0` drops); **formal 7c.2 logic-analyser dual-exposure-skew review still open** | Block production stereo claims until 7c.2 analyser review + M5a calibration PASS |
| **Detected Dry-Pass Arm/Disarm (One-Shot)** | **`SOFTWARE-VERIFIED (1.46 Protocol 5 DRY ONLY); Board 5 bench pending`** | `SHOT_PATH_PLAN.md` WP0–WP4 dry (`shot arm` / `shot disarm` via Protocol 5 ticketed CLI in `pitrac-boardd`) | Reviewed `1.46` (`Dec  2 2026 00:00:00`, BIN SHA-256 `8B5F5F3E…CE449E2B`) + synced `pitrac_link.py` (`1AE12F66…92FEE560`) | Owner Board 5 dry bench acceptance (`BOARD5_DRY_BENCH_v1.46.md`: `WP0.1`, `WP0.3`, dry `7d`) PASS | Protocol 4 (`1.23`): `pitrac-boardd` fails closed with `CAPABILITY_UNAVAILABLE`; Protocol 5 (`1.46`): dry arm/disarm wired, live arm still refused (`LIVE_NOT_ATTESTED`) |
| **Affirmative Live-Strobe Admission** | **`NOT IMPLEMENTED (BLOCKED — Checkpoint 3 1.47+ WP5)`** | `1.46` enforces `STROBE_REFUSE_GATED_LIVE` and `STROBE_LIVE_SPAN_MAX_US = 30000 us`; no live readiness attestation op yet | Future reviewed WP5 Checkpoint 3 (`1.47+`) image | Supervised 6c + live detected-shot bench PASS | **M5–M7 unattended live `BLOCKED`**; `live_strobe_attestation=false` & `can_arm_live=false` even on Protocol 5 `1.46` *(guarded single-flash snapshot via `/api/v2/cameras/flash-snapshot` requires explicit per-shot confirmation and always returns to `DRY`)* |
| **Shot Report Retrieval & `IRQ_OUT`/`SYSTEM_READY`** | **`SOFTWARE-VERIFIED DRY (1.46 Protocol 5); Board 5 bench pending`** | `LINK_SHOT_REPORT` (`0x05`, Protocol 5, `pitrac-boardd` `get_shot_report` + `UnixSocketBoardClient::FetchRetainedReport`) — `live=0`, `peak_ma=0` in dry WP6 | Reviewed `1.46` + synced `pitrac_link.py` | Owner Board 5 dry `7d` report parity + missed-IRQ fetch PASS | Protocol 4 (`1.23`): `CAPABILITY_UNAVAILABLE` (client returns no report cleanly); live `peak_ma` & 30 ms watch-window verification await Checkpoint 3 (`1.47+` WP5) |

## 2. Wire Observables Classification (Frozen at M0)

- **Required for M4/M5 (must be supplied by future WP6 firmware before unblocking M4/M5):**
  1. Combined `t_cam` and `cam_outcome` (`CAM_RUN_DONE | CAM_RUN_TIMEOUT | ...`).
  2. Scheduled pulse rising edges and widths (`t_start[k]`, `width[k]`) with explicit time origin and units (`µs`).
  3. Burst completion state (`COMPLETE | PARTIAL | ABORTED | UNKNOWN`).
  4. ADC0 watched-window origin and duration (`30 ms` under D3/WP5) and per-pulse `current_verified` flag (pulses extending past the 30 ms watched window MUST be marked `current_verified = false / UNAVAILABLE`).
  5. One-shot `ARM` / `DISARM` with explicit idle verification.
  6. Retained shot report retrieval for missed-IRQ reconciliation.
- **Explicitly Optional (NEVER synthesized by `pitrac-boardd` or `pitrac_lm` when firmware omits them):**
  - Per-camera `t_cam0` / `t_cam1`
  - Per-camera timeout mask
  - Physical board UID (not in `LINK_INFO` 1.12/1.23 fixed responses)
  - Echoed host generation ID

## 3. Milestone Execution Eligibility Against `9f532ef` (Image 1.23)

| Milestone | Software / Host / Fake-IO Scope | Hardware Bench Scope (`pitrac2` + Board 5 `1.23`) | Status |
| :--- | :--- | :--- | :--- |
| **M0** | Branch, sync manifest, Option A provenance, full-installer `--profile=board_v4`, fail-closed profile, regression harness (`7/7` tests) | Live `sudo ./build.sh dev --profile=board_v4` on Trixie ARM64 (`libcamera 0.8.0`), `/boot/firmware/config.txt` untouched, `BCM24/25` unclaimed | **`LIVE-VERIFIED ON 1.23`** |
| **M1** | `pitrac-boardd`, 3-user `SO_PEERCRED` leases, pre-write `fsync` ticket journal, `UPD_APPLY` OTA, fail-closed Web/LM, `/board-v4` Cockpit, fake-I/O negative tests (`6/6` + `6/6` tests) | Live Board 5 OTA `1.12 → 1.23`, `LINK_HIST` clean-shutdown deltas, polkit `pitrac-lm.service` lifecycle, dry ADC0 pre-flight | **`LIVE-VERIFIED ON 1.23`** *(formal §8.11 log entry in `PROGRESS.md` open)* |
| **M2** | `pitrac-cam` `V4L2Mira220Backend`, `pitrac-camd` (`v4_camd_main.cpp`), native I²C slave switch, `GREY`/`Y12P` RAW12, `camera.lock`, `V4BoardClient` | Live dual-Mira220 `GREY` + `Y12P` RAW12, 20/20 Board 5 `cam trig` handshake soak (`mean |dt| = 8.4 µs`, `0` drops), guarded live 850 nm flash | **`LIVE-VERIFIED ON 1.23`** *(formal 7c.2 logic-analyser dual-exposure-skew review open)* |
| **M3** | Offline C++20 `v4_replay_tests` (`7/7` PASS on ARM64): cross-gen `ShotJoiner`, `V2PulseMatcher`, `StereoReconstructor`, same-camera Rodrigues `V2SpinEstimator`, `V2ShotPipeline`, persist-first `event_key` sim ledger | Live Pi 5 warm `YOLO26` (`736×544`, `62–79 ms`, `96%`/`97%` conf), `SpinPredictor` (`0.17°` error on `+20°` rotation, cross-camera refused), live SQLite `005` deduplication | **`LIVE-VERIFIED ON 1.23`** |
| **M4** | Protocol 5 (`1.46` DRY ONLY) `pitrac-boardd` `shot arm`/`shot disarm`/`get_shot_report` & `UnixSocketBoardClient::FetchRetainedReport` wired & fake-board tested | Dry detected-pass bench integration on Board 5 (`BOARD5_DRY_BENCH_v1.46.md`) | **`SOFTWARE-READY (1.46 DRY); Board 5 bench pending`** |
| **M5a** | `raw12_charuco_calibrator.py` (`DICT_5X5_250`, `11×8`, `20/15 mm`, `2/2` tests), `v2_calibration_importer.py`, and interactive `/board-v4` RAW12 capture/solve UI | Physical CAM0/CAM1 RAW12 ChArUco board capture (30 fit + 10 holdout poses) & surveyed stand fixture | **Tooling & UI `LIVE-VERIFIED`; physical ChArUco capture session pending** |
| **M5–M7** | Downstream interfaces ready | Supervised live strobe, stereo world reg, independent-ref validation, 50-shot soak, `.deb` release, upstream PR | **`BLOCKED` on WP0–WP6 FW + M5a/M6 hardware** |
