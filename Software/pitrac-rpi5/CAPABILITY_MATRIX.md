<!-- SPDX-License-Identifier: GPL-2.0-only -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# M0 Frozen Firmware Capability-and-Evidence Gate (Board v4 / PiTrac V2)

**Audit date:** 2026-11-29 (live Board 5 `1.23` bring-up evidence appended; frozen WP0–WP6 boundary unchanged)  
**Audited `PiTrac_V2` commit:** `9f532efe985c2265aa5e5c576c6be64ff6f2b693` (`Update FW`, image `1.23`)  
**Audited upstream `PiTracLM/PiTrac` base:** `feature/pico` @ `f198139`  
**Independent software review verdict:** `Hardware/firmware/captures/review_2026-11-27_v1.23/INDEPENDENT_REVIEW_v1.23.md` (`PASS`, software gate only)  
**Live Board 5 (`UID 6093584a7790419d`) + `pitrac2` bring-up evidence (2026-11-29):**
- Reviewed A/B TBYB OTA `1.12 → 1.23` PASS (`256,484 B` in `3.7 s`, `0` retries, bought itself in Partition B `0x100000`, `1.12` fallback intact in Partition A `0x002000`; `LINK_HIST` deltas: `boots 13→14`, `shutdown_req 6→7`, `pi_down_in_time 6→7`, `power_cuts 0→0`, `faults 2→2`).
- Protocol 4 ticketed CLI + 3-user `SO_PEERCRED` (`pitrac-boardd` / `pitrac-camd` / `pitrac-web`) + narrow polkit `pitrac-lm.service` lifecycle PASS; `BCM24/25` unclaimed (`no`), `GPIO27 = 0`.
- Dry ADC0 pre-flight PASS: `adc 0 4096 = 9 codes (0.0073 V)`, `adc ringtest 100 = 200/200 covered` (widest bracket `14 cycles ≤ 40`).
- Native V4L2/CFE dual-Mira220 (`GREY` `1600×1400` + `Y12P` RAW12) + native I²C slave switch + 20/20 Board 5 `cam trig` handshake soak PASS (`mean |dt| = 8.4 µs`, `max = 9.0 µs`, `0` drops, `0` spurious frames).
- Guarded live 850 nm flash test (`33%` gate, `50 µs`, `4.293 A` plateau, `0.215 mC`, `within limits`, disarmed to `DRY`) + real NCNN `yolo26-ball-detector` (`736×544`, `~62 ms`, `95.9%`/`96.7%` ball conf on CAM0/CAM1) + `spin-predictor` (`PredictContinuous` + `V2SpinEstimator`, `0.17°` error on `+20°` rotation, `match_score = 0.996`) PASS.
- Formal 7c.2 logic-analyzer dual-exposure-skew review and WP0–WP6 detected-pass firmware remain required before unblocking M4–M7 live detected shots.

> **Binding Rule (Rev 3.1 §4):** Milestones are gated on **reviewed, bench-proven firmware capabilities**, never on a version number, a ping, or an unimplemented paper spec. Any capability not yet reviewed and bench-qualified leaves its dependent hardware milestone **`BLOCKED`**.

## 1. Frozen Firmware & Hardware Evidence Matrix

| Capability | Status (2026-11-27) | Supplying Op / Pin | Min Reviewed FW & Client Rev | Required Bench Evidence | Behavior When Unavailable |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Product / Image Info, Power & Fault Status** | `BENCH-QUALIFIED` (1.12); `SW-REVIEWED` (1.23) | `LINK_PING` (`0x01`), `LINK_INFO` (`0x02`), `LINK_STATUS` (`0x03`). *(Fixed responses carry image version & build stamp — NOT physical board UID or MCU ticket session.)* | Bought `1.12` (Board 5); reviewed `1.23` (`Nov 27 2026 22:52:29`, BIN SHA-256 `20C16DD5…2570A641`) | Board 5 §8 + 1000/1000 pings PASS (1.12); §8.11 Step 0+ pending for 1.23 | Fail closed: offline / unreachable |
| **Halt Telemetry (16 Words)** | `BENCH-QUALIFIED` (1.12); `SW-REVIEWED` (1.23) | `LINK_HIST` (`0x04`) — 16× `u32` words (`Hardware/firmware/src/telemetry.h`) | Bought `1.12` / reviewed `1.23` | Board 1 §8.6 + Board 5 bring-up PASS | Hide boot deltas; mark `UNAVAILABLE` |
| **A/B TBYB Firmware Update** | `BENCH-QUALIFIED` (1.12); `SW-REVIEWED` (1.23) | `UPD_BEGIN` (`0x10`), `UPD_DATA` (`0x11`), `UPD_END` (`0x12`), `UPD_APPLY` (`0x13`), `UPD_ABORT` (`0x14`), `UPD_STATUS` (`0x15`) | Bought `1.12` (partitioned A/B) / reviewed `1.23` | Board 1 §8.9/8.10 PASS; Board 5 §8.11 install pending | Refuse update (`NO_SLOT`) |
| **Ticketed Diagnostics CLI (Protocol 4)** | `SW-REVIEWED — HW §8.11 PENDING` | `CLI_BEGIN` (`0x23`), `CLI` (`0x20`), `CLI_OUT` (`0x21`), `CLI_ABORT` (`0x22`) — introduces 32-bit `session` + 32-bit `ticket` | Reviewed `1.23` + matching `pitrac_link.py` (SHA-256 `9D64A6DD…3868A8F4`) | Software confirm review PASS (`1.23`, 349/349 host, 141/141 Pi client, 210 mutations); **owner-run §8.11 on Board 5 still pending** | Disable CLI maintenance; degrade to `MONITOR_ONLY` on Protocol 1 (`1.12`) |
| **Dry Camera Test Trigger** | `CLI-ONLY` (`cam trig` / `cam shot`) | Protocol 4 `CLI` invoking `cam trig` / `cam shot`; exposes **one combined `t_cam`** (`detect_cycles` when both strobes read high, `src/camera.h`) | Reviewed `1.23` (once §8.11 passes) | 7c.2 12 handshakes + 50-trigger soak PASS on 1.12; **7c.2 logic-analyser dual exposure skew check still open** | Block Pi-initiated dry trigger until 1.23 §8.11 + 7c.2 analyser review PASS |
| **Detected Dry-Pass Arm/Disarm (One-Shot)** | **`NOT IMPLEMENTED (BLOCKED)`** | `SHOT_PATH_PLAN.md` WP0–WP4, WP6 — detected passes in `src/shot.h` currently end in `SHOT_END_NOT_IMPLEMENTED` | Future reviewed WP0–WP6 image | Bench dry detected-pass + disarm-verify test PASS | **M4 hardware execution `BLOCKED`**; `pitrac-boardd` refuses `arm_shot` with `CAPABILITY_UNAVAILABLE` |
| **Affirmative Live-Strobe Admission** | **`NOT IMPLEMENTED (BLOCKED)`** | 9 A solve is RAM-only; `config_store.c` refuses `cfg_save()` while a Pi is present; no binary live-readiness attestation op yet | Future reviewed WP5/WP6 live-shot image | Supervised 6c + live detected-shot bench PASS | **M5–M7 unattended live `BLOCKED`**; `can_arm_live` stays `false` |
| **Shot Report Retrieval & `IRQ_OUT`/`SYSTEM_READY`** | **`NOT IMPLEMENTED (BLOCKED)`** | `SHOT_PATH_PLAN.md` WP6 — no binary shot-report op in `src/link_proto.h` (`LINK_PROTO_VERSION == 4`) | Future reviewed WP6 image | Bench report + missed-IRQ fetch + retention test PASS | **M4–M7 live shot join `BLOCKED`** (offline replay & fake-board tests run in M3) |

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

| Milestone | Software / Host / Fake-IO Scope | Hardware Bench Scope | Status |
| :--- | :--- | :--- | :--- |
| **M0** | Branch, sync manifest, Option A provenance, full-installer v4 provisioning, fail-closed profile, regression harness | Clean & legacy-to-v4 Pi off-board install test | **ACTIVE** |
| **M1** | `pitrac-boardd`, 3-user `SO_PEERCRED` leases, pre-write `fsync` ticket journal, `UPD_APPLY` OTA, fail-closed Web/LM, fake-I/O negative tests | Seated-Pi §8.11 + `LINK_HIST` normal-shutdown deltas | **ACTIVE (SW/Fake-IO)**; HW gated on owner §8.11 |
| **M2** | `pitrac-cam` `V4L2Mira220Backend`, native I²C slave switch, physical commissioning, preview/RAW12 mode switch, fake-V4L2 tests | Pi 5 50/50 paired trigger + contention bench test | **ACTIVE (SW/Fake-V4L2)**; HW gated on Pi 5 + 7c.2 analyser |
| **M3** | Offline replay suite: cross-gen `ShotJoiner`, physical `V2PulseMatcher`, `StereoReconstructor`, continuous-offset same-camera Rodrigues spin, persist-first `event_key` sim ledger | Real Pi 5 dual-camera YOLO + spin thermal latency benchmark | **ACTIVE (Offline Replay)** |
| **M4** | Capability-gated interfaces wired & tested against fake WP6 board | Dry detected-pass bench integration on Board 5 | **`BLOCKED` on WP0–WP4/WP6 FW** |
| **M5a** | Offline RAW12 ChArUco calibrator (`DICT_5X5_250`, `11×8`, `20/15 mm`) & `ConfigurationManager` validator implemented & unit-tested | Capture physical CAM0/CAM1 RAW12 ChArUco sets & surveyed fixture | **Tooling ACTIVE; physical capture pending Pi/stand** |
| **M5–M7** | Downstream interfaces ready | Supervised live strobe, stereo world reg, independent-ref validation, 50-shot soak, `.deb` release, upstream PR | **`BLOCKED` on WP0–WP6 FW + M5a/M6 hardware** |
