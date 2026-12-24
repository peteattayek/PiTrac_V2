<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Changelog

What each commit brings in, newest first. This is a summary. The dated record of every
measurement, review and decision is [`Hardware/firmware/PROGRESS.md`](Hardware/firmware/PROGRESS.md)
§6 and §8, and the live status is its §0 and the top block of §10.

Earlier history is in `git log`. This file starts with the commit after `b467166`.

---

## 2026-12-24 — FW `1.86` + SW `v1.87` Unified Zero-ML Vision Pipeline (`22912ab`)

- **Firmware `1.86` (`Dec 23 2026 05:59:15`, LIVE & TBYB bought in Partition A `0x002000` on Board 5, `1.85` fallback intact in Partition B `0x100000`):**
  - `pitrac.bin` **`325,308 B`** (`~698 KiB` free in `1,016 KiB` streaming-OTA A/B slot, `8.4 s`, `0` retries, SHA-256 `AF1986459BFCA34887A7A5204183499A0520351E436316010EC45585D8177D39`), `free_above_heap = 323,944 B` (`316.35 KiB`), `caps = 0x0000007f` (`CAPS_OUTDOOR_SHUTTER`), `mode = short` auto-synced by `boardd`, `effective_piv_period_us = 8350` (`119.8 fps`).
  - Adds Outdoor Shutter Mode (`outdoor_hold_us = 120` [`110..500 µs`], `outdoor_max_hold0_us = 1500` [`110..2500 µs`], `strobe_profile.h:298-302` / `shot.h:416-417`) and `GPIO11` ring-LED trigger polish (`500 ms` OFF `0%` flash → `4,000 ms` `1.25 Hz` slow blink → armed solid; excluded on `shot_probe`/`shot_test`).
- **Pi 5 SW `v1.87` Unified Zero-ML Vision Pipeline (deployed live on `pitrac2`, active dataset `/var/lib/pitrac/shots/dataset_midb200_187_roi1000_v1`, `pitrac-lm` stopped, simulators off):**
  - **Track 4:** Hardened classical `strobe_bg` primary ball detector (`v4_classical_ball_detector.{hpp,cpp}`).
  - **Sprint A:** Perspective sphere-cone tangent 3D subpixel limb refiner (`v4_ball_refiner.{hpp,cpp}`) + `185_q1` mat-trough `uncertain_rebound` fix (`v2_pulse_matcher.cpp`).
  - **Sprint B:** Default **`ZERO_ML_RELIEF_STEREO`** 3D spin solver (`v4_zero_ml_spin_solver.hpp` + `v2_spin_estimator.{hpp,cpp}`, `spin_bin_sha256=none`), retaining lazy-loaded opt-in `--spin-backend spincnn` / `PITRAC_V4_SPIN_BACKEND=spincnn`.
- **Verification & blind scorecard (`2026-12-24`):**
  - **`704/704`** FW host CTests, `elf_audit.py` PASS, **`85/85`** `boardd`, **`24/24`** Cockpit JS, **`46/46`** `test_v4_pipeline`, **`9/9`** `test_cone_refiner`, **`7/7`** `test_zero_ml_spin`.
  - Blind Tier-A scorecard (`21/24` golden): **`0.071 mph`** speed MAE, **`0.039°`** VLA, **`0.114°`** 3+p HLA, **`46.4 RPM`** 3D spin MAE (**`22.5 ms`** med spin vs `286.9 RPM` / `256.7 ms` for opt-in `spincnn`); `143`-bundle replay **`91/89/82`** MidB200, **`0/11`** outdoor FPs.

---

## 2026-12-22 — FW `1.84`–`1.85`: Streaming OTA, Outdoor Probe, `putt_12f` & Wave-to-Wake (`e049afe`, `773fab3`)

- **FW `1.85` (`e049afe`, `Dec 22 2026 15:44:58`, intact Partition B fallback on Board 5):** First real-silicon streaming OTA `> 319,488 B` (`322,684 B`, `8.2 s`, `0` retries, `690/690` CTests); adds `FW-1` live `STA/LTA` + beam-off `putt_12f`, `FW-2` `(0.7, 3.0) ms` dual-pair flash spacing (`20–55 mph`), `FW-3` fast current-verified strobe-cal hint, and `FW-LED` unified `GPIO11` ring LED + SW Polish / `60 s` wave-to-wake auto-rearm.
- **FW `1.84` (`773fab3`, `Dec 22 2026 12:09:01`):** Replaces the `319,488 B` static RAM staging buffer with `2 × 4 KiB` deferred-Sector-0 streaming flash-sector OTA (`1,016 KiB` A/B slots, freeing `~308 KiB` SRAM) + `CLIPPED` near-rail `<=16 / >=4079` fix; outdoor direct-sunlight probe `s1385287628` (`N = 11` throws, `adc_sat = 0`, `f0` `10 µs` froze dimples at `881 µs` vs `f1` `8.25 ms` smear) motivated FW `1.86` Outdoor shutter mode.

---

## 2026-12-20 → 2026-12-21 — FW `1.81`–`1.83`: MF-PIV, Mira220 ROI & Audio `STA/LTA` (`06783b8`, `24c6487`, `f36df0d`)

- **FW `1.83` (`06783b8`, `Dec 21 2026 15:37:30`):** Adds `short_cmp_piv`, `refine_reject_mask` + `reject_peak_dev`, passive `~224 ms` mic streaming latch, and causal `STA/LTA` telemetry (`SHOT_FRAMES[35..47]`); live `q1–q25` (`19/19` airborne pub, `17/19 = 89.5%` spin, `18/19 = 94.7%` mic HIT). Also adds `SW-3` Mira220 vertical ROI (`1600×1000` @ `124.21 fps` / `1600×900` @ `137.76 fps` silicon-timed).
- **FW `1.82` (`24c6487`, `Dec 20 2026 15:29:15`):** Adds pre-edge rolling quiet `adc_baseline` latch + ROI-ready `STROBE_PIV_PERIOD_MIN_US = 4500u` (`665/665` CTests).
- **FW `1.81` (`f36df0d`, `Dec 18 2026 22:08:32`):** Slow `SHORT` putt fallback (`UPSTREAM_PUTTER`) + `< 4.0 m/s` multi-frame pulse trim (`25 µs → 15 µs`, `658/658` CTests).

---

## 2026-12-18 — FW `1.80`: Multi-Frame `87 fps` PIV (`0d72948`)

- Unified Multi-Frame `87 fps` PIV scheduler (`2` strobe frames + `1` BG frame, `11.50 ms` period) and `LINK_SHOT_FRAMES (0x0B)`; live-verified on Board 5 `MidB200` rig (`dataset_midb200_180_mf_v1`, `26` shots, `17/18 = 94.4%` published spin).

---

## 2026-12-16 — Firmware `1.78 + 1.79` & Board 1 silicon pass (`9e8778a`)

- **Firmware `1.79` (`Dec 16 2026 09:25:22`, Release `-Os` + `-O3`/`-O2` on hot TUs; uncommitted under `Hardware/firmware/`):**
  - `pitrac.bin` **`315,508 B`** (`+3,980 B` headroom under `319,488 B` 312 KiB `FWU_STAGE_BYTES` cap, SHA-256 `1F7852766C7A6EF9538E454066A4E283B1AFA9758B5BCDE5878EF518F5A305D8`); `pitrac.uf2` **`631,296 B`** (SHA-256 `7540249A27CAD4753C2464C43EEB92A31447E6DB0CA697250B4EFCBD476B15E9`); `free_above_heap = 13,120 B`, Core-0 stack `3,160 / 4,096 B`.
  - **`fw_layout.c` (`explicit_buy_cb()`):** Runs Boot ROM `'E','B'` (`rom_explicit_buy`) strictly inside SRAM via `flash_safe_execute()` — cleaning XIP cache, saving QSPI pads + `QMI M1`, copying `BOOTRAM_BASE` (`256 B`) setup stub to stack, exiting XIP (`connect_internal_flash()` + `flash_exit_xip()`) before `'E','B'`, flushing cache, re-entering XIP via the `boot2` copyout, and restoring pads/`QMI M1` — **fixing the TBYB hang under `0xEB` continuous-read XIP** (`PITRAC_XIP_QSPI_EB` ON or OFF).
  - **`dma_safe.[ch]` + `adc_engine.c`:** Snapshots `CHx_TRANS_COUNT` into `dma_stop_t.remaining` after `CTRL.EN = 0` + `1 us` bus settle *before* RP2354B `CHAN_ABORT` zeroes it; moves `adc_run(false)` strictly before `dma_stop_safely()` and uses `st.remaining` in `adc_capture_triggered()` and `adc_capture()` (`W1-15`).
  - **Verification (`1.79`):** `elf_audit.py` PASS (`11/11` self-test), CTest **`646/646`**, `Hardware/firmware/tools/tests` **`52/52`** (`46` `test_scope.py` + `6` LUT), `test_pitrac_link.py` **`153`** (`147` PASS / `6` POSIX skips on Windows / `0` warnings), `test_shutdown_hook.sh` **`32`** cases, `test_pitrac_boardd.py` **`77/77`**, `check_doc_links.py` `0` problems.
- **Firmware `1.78` (uncommitted working tree):**
  - Hardware Cortex-M33 VFP `float` parity in `detect_shot.c` (`refine_interval()`) and `shot.c` (`plan_interval_consistent()` / `step_analysing()`), eliminating `libm:s_nextafter.o` and reclaiming Flash + SRAM headroom; `SHOT_LIVE_BURST_OVERLAP_MAX_CMP_US` raised `1500 -> 2500 us`; live `xip qmi` readout in `cmd_id()` (`.github/prototype/DEFERRED.md` `D004`); `shot_stage_timing_t` (`shot stage` / `shot stat`); and `PITRAC_XIP_QSPI_EB=ON` (`boot2_w25q080` `75.0 MHz` 4-bit `0xEB` continuous-read XIP, `CLKDIV=2`, `RXDELAY=2`).
- **Silicon checks (`2026-12-16`):**
  - **Board 1 (`UID a764f5332ca5ac53`, USB-only desk testbed, `COM5`):** Verified **FW `1.79` bought in Partition B (`0x100000`)** (partner A = `1.78` bought): real TBYB `picotool load -p 1 -v -x` PASS in `+0.859 s` USB / `+1.085 s` `id`, soft `reset` persisted Partition B `1.79`, `adc ringtest` `6/6` (`17 <= 40` cyc), plain `capture` `4/4` PASS, `capture trig` `8/8` `ch7` + `1/1` `ch5` + `1/1` timeout PASS.
  - **Board 5 (`UID 6093584a7790419d`, `pitrac2`):** `1.78` OTA into Partition A (`1.77` bought fallback in B) hit the pre-repower `0xEB` TBYB hang after buying `1.78` and before Pi repower — awaits a plain PSU power-cycle to cold-boot `1.78` + `pitrac2`, then OTA to `1.79` to capture the first live shots on `1.79` + `6307b22` and measure `analysis_us`.

---

## 2026-12-15 — `RAW12` crops & `ready_gate` (`6307b22`) + FW `1.75`–`1.77` & data-gathering SW (`cc5f844`)

- **Commit `6307b22` (`sw bugfix`, branch `feature/pitrac-rpi5-integration`):**
  - Deployed linear **`RAW12`** ball refiner/crop processing (`v4_ball_refiner`, `spin_surface`, `v4_dataset_archive`, `v4_replay_cli`) and synchronized **`ready_gate`** policy (`p6_required` vs. `mat_mark_bypass`) across `lm_main.cpp`, `v4_shot_session.cpp`, `server.py`, and `/board-v4`, with regression coverage across `test_v4_pipeline.cpp`, `test_board_v4_integration.py`, `test_wave2_remediation.py`, and `board_v4_status.test.cjs`.
- **Commit `cc5f844` (`fw 1.77 and sw update for data gathering`):**
  - **Prototyping FW `1.75`–`1.77` (live on Board 5):** `1.75` lowered `STROBE_LIVE_WATCH_MAX_US` `30,000 -> 28,000 us` and added `KNOWN_CLEAN` slow-putt/slow-chip `SHORT` routing; `1.76` added 3-instruction `pre_wait:` to `strobe_tail.pio` (offsets `0..18`, `32/32` PIO0 slots used), raised `STROBE_LIVE_TAIL_MIN_SLACK_US` `2000 -> 6000 us`, and added `tail_cut=%u` reporting; `1.77` reserved `1,024`-slot DMA stop headroom (`15,360` max samples for `capture trig`) and added independent post-warmup `shot mic` `max_dev` diagnostics.
  - **Pi 5 data-gathering software:** Added Step 2a/2b trigger configuration presets (**`SHORT 5×20 µs` `alt_56`** `[56, 98, 65, 79] mm` at `38.00 mm` path, and **`t1_a_20us`** `13×20 µs` `34,880 µs` span), raised `max_blur_px = 10.0`, added 3-tier spin estimation and 2-ball stereo angles-only recovery (`v2_shot_pipeline.cpp`, `v2_spin_estimator.cpp`, `pitrac-boardd`, `/board-v4`), and ran live stereo/spin + optical-pilot shots on Board 5 through `1.77`.

---

## 2026-12-13 — FW `1.74 r2` `PASS` & Board 5 `1.63`–`1.73` rollup (`5959907`)

- **Firmware `1.74 r2` (`5959907`) PASSED formal independent offline release review** ([`INDEPENDENT_REVIEW_v1.74_r2.md`](Hardware/firmware/captures/review_2026-12-12_v1.74/INDEPENDENT_REVIEW_v1.74_r2.md): `VERDICT: PASS`) and installed live on Board 5 via zero-unplug Pi OTA:
  - **Scopes A + B + C:** Event/generation-bound saturation history (`UNKNOWN`/`KNOWN_CLEAN`/`OBSERVED_CLIPPED`), strict optical `CUSTOM` validation, firmware-owned supervised one-shot lifecycle via additive Protocol 5-compatible opcodes **`LINK_CAPS (0x07)`**, **`LINK_SUP_STATUS (0x08)`**, **`LINK_SUP_CTL (0x09)`**, and **`LINK_SHOT_EXT (0x0A)`** (`INTERFACE_CONTRACT_v1.74.md`, `42` golden fixtures), and genuine beam-off **`SHOT_MIC_ONLY`** + `T1-A` (`13×10 µs`, `34,860 µs` last rise).
  - **Pi 5 Stage 1 `LIVE-once` R4 (`PASS`) & Phase 2 `r3` (`GO — Supervised Prototype Data Collection`):** Remediated metrology/web/simulator blockers (`F1–F12`, `P2-F1..F5`, `R2-F1..F3`), keeping `P10`/`P11` on hold until 50-shot reference validation.
- **Rollup of `1.63`–`1.73` landed on `feature/pitrac-rpi5-integration` (`466d115`..`56c3e36`):**
  - **`1.63` (`466d115`, 2026-12-03):** Checkpoint 3 (`WP5` live detected shot) `PASS` (see `2026-12-03` entry below).
  - **`1.64`–`1.68` (`22f0ca5`..`d5c7c6c`):** `-Os` + `312 KiB` OTA staging (`1.64`), `WP0.1` `SHOT_ARMED` latency fix & 30% open-load guard (`1.65`), Wave 1 `W1-1..W1-16` (`1.66 r3` `PASS`), Option B ADC-only software Schmitt trigger retiring `U15`/`PIO2 SM0` from `shot arm` (`1.67 r2` `PASS`), and `HPF_TRACK` default + hybrid clipped-flank + diagnostic mic onset (`1.68 r2` `PASS`; formal **7c.2** dual-Mira220 LA skew `4–16 ns` PASS on Board 5 on 2026-12-09).
  - **`1.69`–`1.73` (`e3b9292`..`56c3e36`):** Aperiodic `[54, 60, 96, 58] mm` schedule + first live `STEREO_SOLVED` 9-iron hits (`1.69 r3` `PASS`), `HPF_HOLD`-only drift-fault gating + `10.0 s` live settle (`1.70` `PASS`), `12°` rigid-pod LUT + `P3`/`P4` strobe-lit RAW12 ChArUco validation + `P6` live 3D ready zone (`1.71 r2` `PASS`), `4095` settle guard + `mic_backup` stereo solves up to `99.8 mph` + `shot probe` + `42` lossless `.raw12` bundles (`1.72 r2` `PASS`), and 36 runtime CLI `shot param`/`shot pat` knobs + `80 ms` slow-putter routing (`1.73 r3` `PASS`).

---

## 2026-12-03 — Checkpoint 3 (`WP5` live detected shot, `466d115`)

- **Firmware image 1.63 — Checkpoint 3 (`WP5` live detected shot; Round 17) PASSED independent
  offline confirm review (`0` blocking, 1 non-blocking reporting-label note `V163-N1`; landed in
  `466d115` off `0e39ec0`):**
  - **Independent review verdict:** **PASS** ([1.63 PASS report](Hardware/firmware/captures/review_2026-12-02_v1.63/INDEPENDENT_REVIEW_v1.63.md)) for controlled Board 5 prototype bring-up (closes `V162-F1`–`F2` and `V162-N1`–`N2` on top of `1.47`–`1.62` NOT PASSED rounds; branch `feature/fw-shot-path` off `0e39ec0`).
  - **Key WP5 capabilities:** non-blocking live readback FSM (`src/strobe.[ch]`, `src/strobe_live.[ch]`, `src/strobe_tail.pio`, `src/shot.[ch]`), owner-approved D3 `150 ms` live span / `30 ms` watched window with immediate early-cut on watched-window faults, unconditionally $O(N)$-bounded single-pass integer waveform judgement + exact 2-pass 6-bit radix median + 4-sample 32-bit `adc_ring_nb_copy()` (`<= 3,464 us` modeled unconditional upper bound), `shot_busy()`-confined non-blocking `adc_5vin_read()` preserving full `524`-word reads for `PS_STANDBY` and keeping `src/{detect.pio,power_fsm.c,beam.c}` unchanged, explicit `shot arm live` (`cam shot` and dry `shot arm` remain strictly DRY ONLY), immediate `strobe_safe_off()` on Pi/USB emergency stops, and Protocol 5 `LINK_SHOT_REPORT` `LINK_SHOT_F_LIVE` + per-pulse `peak_ma` + `LINK_SHOT_PEAK_UNWATCHED = 0xFFFFu` (`pi/pitrac_link.py`).
  - **Verification:** Deterministic Release ARM `1.63` (`SOURCE_DATE_EPOCH=1796268715`, `Dec  3 2026 03:31:55`), BIN `345,460 B` `3E09794E…6855D50A`, UF2 `691,200 B` `6CDE8FEC…CA6D72F4`, ELF `2,626,272 B` `4133697E…336A9A97` (all 3 byte-exact across path lengths 57 and 101; `text 351,600 / data 0 / bss 451,324`; stack bound independently cross-checked at `2,644 B / 4,096 B`, `1,452 B` margin across `761` functions); x64 `536/536`, Win32 `536/536`, `scope.py` `45/45` (`0` skips), `pitrac-link` `139/139` on Windows (`6` POSIX skips, `0` warnings), `303/303` verified mutations, `lut_from_controller.py --check` exit `0`, `check_doc_links.py` `0` problems ([review brief](Hardware/firmware/captures/review_2026-12-02_v1.63/REVIEW_BRIEF_v1.63.md)).
- **Burndown update (`BURNDOWN.md`):** Marked **P1** offline firmware complete (`1.63` PASS) and added Parallel R&D Track **R2** (940 nm vs. 850 nm strobe & matched bandpass filter sunlight comparison).

---

## 2026-11-30 — Board v4 PiTrac RPi 5 integration (`f0fd7a3`, branch `feature/pitrac-rpi5-integration`)

- **Full Rev 3.1 Board v4 PiTrac RPi 5 software integration** landed under [`Software/pitrac-rpi5/`](Software/pitrac-rpi5/README.md) mirroring upstream `PiTracLM/PiTrac` (`feature/pico` @ `f198139`) without modifying `Hardware/firmware/`:
  - **M0 fail-closed installer & boot profile:** `packaging/lib/hardware-profile.sh`, early `--profile=board_v4` resolution in `packaging/build.sh` before libcamera pinning / GPIO25 / groups / sudoers / restarts, `packaging/scripts/verify-v4-boot.sh`, Trixie `libcamera 0.8.0` Meson compatibility guards, and zero committed ML weights or closed `.o` binaries ([`UPSTREAM_SYNC.md`](Software/pitrac-rpi5/UPSTREAM_SYNC.md)).
  - **M1 three-user least-privilege daemons:** `pitrac-boardd` (`pitrac-board`, sole `/dev/ttyAMA0` owner, `SO_PEERCRED` leases, pre-write `fsync` ticket journal, Option A dual-licensed `pitrac_link.py`, A/B TBYB OTA & `LINK_HIST` deltas, strict four-gate operational safety), `pitrac-camd` (`pitrac-cam`, on-demand native V4L2/CFE dual-Mira220 daemon + warm NCNN `YOLO26` + `/run/pitrac-camera/camera.lock`), `pitrac-web` (`pitrac-web`, zero hardware groups/sudo, narrow polkit `50-pitrac-web.rules` for `pitrac-lm.service` lifecycle), and dedicated **`/board-v4` Cockpit UI** (`templates/board_v4.html`, `static/js/board_v4.js`, `/api/v2/*`).
  - **M2/M3 C++20 native capture & `V2ShotPipeline`:** `V4L2Mira220Backend` (native V4L2/RP1-CFE `GREY`/`Y12P` + bench-proven `0x1003`/`0x10F0`/`0x1001` I²C slave switch), `V4BoardClient`, cross-generation `ShotJoiner`, physical `V2PulseMatcher`, `StereoReconstructor`, same-camera Rodrigues `V2SpinEstimator`, unified `V2ShotPipeline`, and persist-first SQLite hit/sim admission (`005_board_v4_event_ledger.sql`).
  - **M5a RAW12 ChArUco calibration tooling:** `raw12_charuco_calibrator.py`, `v2_calibration_importer.py` (pose-disjoint holdout `<= 0.50` native px + rollback snapshots), and interactive `/board-v4` capture/solve workflow.
- **Autonomous live Board 5 (`UID 6093584a7790419d`) + `pitrac2` verification (`1.23`):**
  - Reviewed A/B TBYB OTA `1.12 → 1.23` PASS (`256,484 B` in `3.7 s`, `0` retries, bought in Partition B, `1.12` fallback intact in A; `LINK_HIST` normal shutdown deltas `boots 13→14`, `pi_down_in_time 6→7`, `power_cuts 0→0`).
  - Dry ADC0 pre-flight PASS (`adc 0 4096 = 9 codes`, `adc ringtest 100 = 200/200`, widest bracket `14 cycles`), `BCM24/25` unclaimed, `GPIO27 = 0`.
  - Dual-Mira220 native I²C slave switch + 20-trigger Board 5 `cam trig` soak PASS (`20/20` paired, mean `|dt| = 8.4 µs`, max `9.0 µs`, `0` drops).
  - Guarded live 850 nm flash test (`33%`, `50 µs`, `4.293–4.322 A` plateau, `0.215 mC`, auto-disarmed to `DRY`) + real `YOLO26` (`736×544`, `96%`/`97%` conf on CAM0/CAM1) + `SpinPredictor` (`0.17°` error on synthetic `+20°` rotation, cross-camera refused) PASS.
  - **Tests:** `7/7` ARM64 C++20 `v4_replay_tests`, `21/21` Linux ARM64 Python tests, `19/19` Windows Python tests, `check_doc_links.py` (`0` problems).
  - **Frozen gate unchanged ([`CAPABILITY_MATRIX.md`](Software/pitrac-rpi5/CAPABILITY_MATRIX.md)):** M4–M7 hardware detected-pass and live-shot execution remain `BLOCKED` on future WP0–WP6 firmware and formal 7c.2 logic-analyzer review.

## 2026-12-01 (commit `0e39ec0`)

- **Strong-copyleft licensing & REUSE metadata overhaul:**
  - Updated [`LICENSING.md`](LICENSING.md) with real `Source location: https://github.com/peteattayek/PiTrac_V2`,
    full directory-by-directory coverage (`Hardware/Calibration/`, `Hardware/Stand/`,
    `Software/camera-comparison/`, and the strict `GPL-2.0-only` upstream `pitrac_lm` link boundary),
    `AGPL-3.0-or-later` for new V2 web/network-facing software (starting with
    [`Hardware/Calibration/index.html`](Hardware/Calibration/index.html)), and a GPLv3 §6 anti-Tivoization /
    RP2354B Secure Boot reminder.
  - Added [`REUSE.toml`](REUSE.toml), canonical texts in `LICENSES/` (`GPL-3.0-or-later.txt`,
    `AGPL-3.0-or-later.txt`, `BSD-3-Clause.txt`, alongside existing `CERN-OHL-S-2.0.txt`),
    [`CONTRIBUTING.md`](CONTRIBUTING.md) (inbound = outbound + DCO `Signed-off-by`),
    [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md), and `CERN-OHL-S-2.0` / `AGPL-3.0-or-later`
    notices on hardware READMEs/design docs and `Hardware/Calibration/index.html` (zero edits to any
    reviewed `1.46` firmware file).

- **Firmware image 1.46 — Checkpoint 2 (WP3 dry + WP4 + WP6-dry Protocol 5; Round 17) PASSED
  independent offline confirm review (DRY ONLY; 0 blocking, 0 non-blocking; NOT flashed, zero
  hardware acceptance):**
  - **Independent review verdict:** **PASS** ([1.46 PASS report](Hardware/firmware/captures/review_2026-11-30_v1.46/INDEPENDENT_REVIEW_v1.46.md)) — closes `V145-F1`–`F3` on top of
    `1.30`–`1.45` NOT PASSED dry candidates (no firmware C defect identified in `1.43`–`1.45`
    reviews; no firmware C changes in `1.44`–`1.46`; branch `feature/fw-shot-path`). Independent
    stack cross-check on the shipping ELF confirmed `2,620 B / 4,096 B` (`1,476 B` margin).
  - **Prior Round 1 (`1.30`) through Round 16 (`1.45`, no firmware C defect identified; zero
    non-blocking findings; all `V144-F1`–`F2` and `N1`–`N2` controls closed) all returned NOT
    PASSED (DRY ONLY, never flashed); Checkpoint 3 (`WP5` live detected shot) is NOT assigned to
    `1.30`–`1.46` (next minor `1.47+`).**
  - **`V145-F1` (Address-keyed executable bodies, call edges, and `SymbolTable`):** Upgraded
    `stack_bound_v146.py` (`ANALYZER_VERSION = "v1.46"`) to preserve every symbol in
    `SymbolTable` (`by_name`/`by_addr`), key parsed disassembly blocks by entry address (assigning
    unique `node_id = name@0xADDR` whenever multiple distinct addresses share a file-local C name,
    while preserving genuine same-address alias merging), resolve call targets by exact hex
    address first, and check uniqueness of monitored API and driver-table symbols (verified in
    `--self-test` across both TU link orders).
  - **`V145-F2` (Multi-hop veneer chain resolution with cycle detection):** Added iterative
    `_resolve_veneer_chain()` across ALL registration, callback, stdio, and priority scans and
    exempted veneer literal words from `_check_indirect_api_refs()` only after their full chain
    resolves cleanly (verified for 1-hop, 2-hop, cyclic, and unresolved chains in `--self-test`).
  - **`V145-F3` (Strict allowlist in `_prove_stack_slot0_store()`):** Inverted stack-slot-0
    lookback into an explicit allowlist passing only proven non-memory-writing instructions
    (`_PROVEN_NO_MEM_WRITE_STEMS` / conditional branches with zero SP delta) or plain
    non-writeback `[sp, #imm]` stores with `imm >= 4`, failing closed on `stl`, `stlex`, `strex`,
    partial-width `strb`/`strh` overlapping `[sp+0..3]`, non-`sp` `str`, or any unrecognized
    mnemonic (`682` reachable functions; `2,220 B` FG + `400 B` ordinary `0x80` IRQ =
    `2,620 B / 4,096 B`, `1,476 B` margin).
  - **Verification:** Deterministic Release ARM `1.46` (`SOURCE_DATE_EPOCH=1796169600`,
    `Dec  2 2026 00:00:00`), BIN 301508 B `8B5F5F3E…E449E2B`, UF2 603136 B `27275C38…6401D0F`,
    ELF 2373500 B `9F678951…8736718` (all 3 byte-exact; identical `307648/0/446116` text/data/bss
    to `1.43`–`1.45`); x64 454/454, Win32 454/454, `scope.py` 45/45 (0 skips), `pitrac-link`
    138/138 on Windows (6 POSIX skips, 0 warnings/unraisables), 173/173 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.46/REVIEW_BRIEF_v1.46.md)).

- **Firmware image 1.45 (Checkpoint 2 Round 16 — NOT PASSED: `V145-F1`–`F3`, 0 non-blocking; no
  firmware C defect identified; DRY ONLY, NOT flashed):** Superseded by `1.46`
  ([1.45 report](Hardware/firmware/captures/review_2026-11-30_v1.45/INDEPENDENT_REVIEW_v1.45.md)).

- **Firmware image 1.45 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`) through Round 15 (`1.44`, no firmware C defect identified; all
    `V143-F1`–`F2` and `N1`–`N3` controls closed) all returned NOT PASSED (DRY ONLY, never
    flashed); Checkpoint 3 (`WP5` live detected shot) is NOT assigned to `1.30`–`1.45` (next
    minor `1.46+` after Checkpoint 2 PASS).**
  - **`V144-F1` & `V144-F2` (Unified transfer decoding + strict straight-line reaching-definition
    proof for IRQ, alarm, and stdio registration discovery):** Upgraded `stack_bound_v145.py` to
    reuse `_split_ctrl_mnem()` via `_decode_direct_transfer_target()` across ALL registration and
    priority scans (`discover_registered_irqs`, `discover_registered_alarms`,
    `discover_enabled_stdio_drivers`, `verify_nvic_priorities`) — discovering predicated `bl<cc>`,
    conditional tail `b<cc>`, `cbz`/`cbnz`, and 2-entry veneers while failing closed on any
    address-taken literal-pool reference to a registration API — and replaced permissive backward
    argument scans with a strict fail-closed straight-line reaching-definition prover
    (`_prove_reg_literal()`, `_prove_stack_slot0_store()`) that fails closed on any CFG join,
    intervening call/terminator, register overwrite (`mov r1, r3`, `movne r1, r3`, `ldrne`,
    unknown op), or non-disjoint stack store; verified with comprehensive positive and negative
    controls in `--self-test`: `682` reachable functions; `2,220 B` FG + `400 B` ordinary `0x80`
    IRQ = `2,620 B / 4,096 B` (`1,476 B` margin).
  - **`V144-N1` (Clean-control `subprocess.TimeoutExpired` diagnostics in `mutate_v145.py`):**
    Wrapped both final clean-control runs in `run_clean_controls()` catching
    `subprocess.TimeoutExpired` separately, safely decoding `bytes` partial stdout/stderr,
    emitting generator/config/parallelism, distinguishing `TIMED OUT` vs `FAILED` vs `SKIPPED`
    (with explicit CTest-skipped notice on build timeout), and printing bounded 60-line tails
    (verified in `--precheck` self-tests for both clean-build and clean-CTest timeouts).
  - **`V144-N2` (Accurate status phrasing & single checker version constant):** Replaced
    overstated phrasing in active docs with *"no firmware C defect identified in the 1.43–1.44
    reviews; no firmware C changes in 1.44–1.45"* and derived the checker label from a single
    `ANALYZER_VERSION = "v1.45"` constant in `stack_bound_v145.py`.
  - **Verification:** Deterministic Release ARM `1.45` (`SOURCE_DATE_EPOCH=1796169600`,
    `Dec  2 2026 00:00:00`), BIN 301508 B `F6575B3D…A608B12E`, UF2 603136 B `88837C55…0CE681E3`,
    ELF 2373500 B `4413E4ED…5CF95175` (all 3 byte-exact; identical `307648/0/446116` text/data/bss
    to `1.43`–`1.44`); x64 454/454, Win32 454/454, `scope.py` 45/45 (0 skips), `pitrac-link`
    138/138 on Windows (6 POSIX skips, 0 warnings/unraisables), 173/173 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.45/REVIEW_BRIEF_v1.45.md)).

- **Firmware image 1.44 (Checkpoint 2 Round 15 — NOT PASSED: `V144-F1`–`F2`, `N1`–`N2`; no
  firmware C defect identified; DRY ONLY, NOT flashed):** Superseded by `1.45`
  ([1.44 report](Hardware/firmware/captures/review_2026-11-30_v1.44/INDEPENDENT_REVIEW_v1.44.md)).

- **Firmware image 1.44 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`) through Round 14 (`1.43`, zero firmware C defects; all `V142-F1`–`F3`
    and `N1` controls closed) all returned NOT PASSED (DRY ONLY, never flashed); Checkpoint 3
    (`WP5` live detected shot) is NOT assigned to `1.30`–`1.44` (next minor `1.45+` after
    Checkpoint 2 PASS).**
  - **`V143-F1`, `V143-F2`, `V143-N3` (Predicated control-transfer normalization, strict SP!
    LDM-to-PC return guard, and increasing-SP loop convergence guard):** Upgraded
    `stack_bound_v144.py` to normalize `.w`/`.n` and ARM/Thumb condition-code suffixes across ALL
    control-transfer instructions (`bl<cc>`, `blx<cc>`, `bx<cc>`, `b<cc>`, `pop<cc>`, `ldmia<cc>`,
    `ldmfd<cc>`, `ldr<cc>`, `tbb<cc>`, `tbh<cc>`, `cbz`/`cbnz`), recording predicated `blne`
    direct calls (`24 B` peak on `IT NE; blne local_leaf`) and `blxne` indirect call sites;
    restrict LDM-to-PC returns strictly to `ldmia/ldmfd sp!, {..., pc}` with SP writeback
    (rejecting non-SP `ldmia.w r0!, {r1, pc}`, `ldmiane.w r0!, {r1, pc}`, and non-writeback
    `ldmia.w sp, {r4, pc}` in `unsupported_pc`); and add a fail-closed convergence guard in
    `enqueue()` (`sp > 8192` or `updates > 16` -> explicit `bad_cfg` non-convergence error on
    both balanced conditional and growing stack loops): `682` reachable functions; `2,220 B` FG +
    `400 B` ordinary `0x80` IRQ = `2,620 B / 4,096 B` (`1,476 B` margin).
  - **`V143-N1` (Deterministic child reaping + `sys.unraisablehook` assertion in Pi-link tests):**
    Updated `pi/tests/test_pitrac_link.py:test_v119_f2_request_poweroff` to track and
    deterministically reap the dummy timeout child in `finally` outside the timing-sensitive
    production call (leaving production `pi/pitrac_link.py` untouched) and assert zero unexpected
    `sys.unraisablehook` exceptions / `ResourceWarning`s through teardown after `gc.collect()`.
  - **`V143-N2` (Clean-control failure diagnostics in `mutate_v144.py`):** Added
    `format_clean_control_diagnostics()` emitting CMake generator, configuration, parallelism,
    explicit `CLEAN CTEST SKIPPED` notice on rebuild failure, and bounded 60-line stdout/stderr
    tails on clean-control failure (verified in `--precheck` self-tests).
  - **Verification:** Deterministic Release ARM `1.44` (`SOURCE_DATE_EPOCH=1796169600`,
    `Dec  2 2026 00:00:00`), BIN 301508 B `798AF611…B66854B9`, UF2 603136 B `48E184D3…1D990D363`,
    ELF 2373500 B `876A44DB…C7994A7` (all 3 byte-exact; identical `307648/0/446116` text/data/bss
    to `1.43`); x64 454/454, Win32 454/454, `scope.py` 45/45 (0 skips), `pitrac-link` 138/138 on
    Windows (6 POSIX skips, 0 warnings/unraisables), 173/173 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.44/REVIEW_BRIEF_v1.44.md)).

- **Firmware image 1.43 (Checkpoint 2 Round 14 — NOT PASSED: `V143-F1`–`F2`, `N1`–`N3`; zero
  firmware C defects; DRY ONLY, NOT flashed):** Superseded by `1.44`
  ([1.43 report](Hardware/firmware/captures/review_2026-11-30_v1.43/INDEPENDENT_REVIEW_v1.43.md)).

- **Firmware image 1.43 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`) through Round 13 (`1.42`) all returned NOT PASSED (DRY ONLY, never
    flashed); Checkpoint 3 (`WP5` live detected shot) is NOT assigned to `1.30`–`1.43` (next
    minor `1.44+` after Checkpoint 2 PASS).**
  - **`V142-F1` (Translation-invariant exact rational crossing-width enclosure):** Stored
    interpolated crossings as `(idx, num, den)` in `src/detect_shot.c` and formed exact 64-bit
    rational sample widths `P/Q` via `rational_width_pq()` from translation-invariant `(r_idx -
    f_idx)` before applying directed outward `nextafter`/`floor`/`ceil`/`nextafterf` conversions
    through nanosecond and speed bounds (closing both `1505 / 43.99 mm` -> missing bin 39 and
    `1250 / 40.61 mm` -> 3-pulse bin 35 across start indices `376`, `525`, `1050`, `2000` with
    bit-for-bit identical intervals matching an independent rational oracle).
  - **`V142-F2` (Interior non-monotonic launch-time bound):** Bounded discrete rounded launch
    targets across ALL real/float interior speeds in `[v_lo, v_hi]` inside
    `plan_interval_consistent()` (`src/shot.c`): when `first_slot_idx > 0` and `travel_coeff < 0`
    (opposite-signed separately rounded positive slot offset + negative travel time), enforced
    `floor(c_max_hi + 1.0) - ceil(c_min_lo - 1.0) <= 200 us` alongside the exact monotonic
    endpoint check (closing both `RH bin 9, 10.20 mm / x_ref=80.15` and `10.22 mm / x_ref=80.04`
    controls in both orders while preserving the exact `200 us` fixed-mode positive control and
    clean RH bin 9 positive controls).
  - **`V142-F3` (Predicated/conditional implicit-SP instructions):** Upgraded `analyze_sp_insn()`
    in `stack_bound_v143.py` to strip `.w`/`.n` and ARM/Thumb condition-code suffixes across ALL
    implicit-SP (`push<cc>`, `pop<cc>`, `vpush<cc>`, `vpop<cc>`, `srs*`, `rfe*`) and explicit-SP
    instruction families BEFORE the `"sp" not in ops` exemption, propagating conservative
    `max(max(0, sp + d) for d in deltas)` so conditional pushes add to live SP while untaken
    conditional pops never subtract (exact assembled `IT NE; pushne {r4-r7}; bl leaf16; popne`
    control reports `24 B` live / `40 B` peak): `682` reachable functions; `2,220 B` FG + `400 B`
    ordinary `0x80` IRQ = `2,620 B / 4,096 B` (`1,476 B` margin).
  - **`V142-N1` (Dynamic usage filename in `mutate_v143.py`):** Updated docstring (`mutate_v143.py`,
    173 mutations) and runtime `--help`/usage output via `os.path.basename(__file__)`.
  - **Verification:** Deterministic Release ARM `1.43` (`SOURCE_DATE_EPOCH=1796166000`,
    `Dec  1 2026 23:00:00`), BIN 301508 B `5E3776D0…28B48E73`, UF2 603136 B `9E3C2203…D57288F`,
    ELF 2373500 B `0FBADE2C…39E371F4` (all 3 byte-exact); x64 454/454, Win32 454/454, `scope.py`
    45/45 (0 skips), `pitrac-link` 138/138 on Windows (6 POSIX skips), 173/173 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.43/REVIEW_BRIEF_v1.43.md)).

- **Firmware image 1.42 (Checkpoint 2 Round 13 — NOT PASSED: `V142-F1`–`F3`, `N1`; DRY ONLY,
  NOT flashed):** Superseded by `1.43`
  ([1.42 report](Hardware/firmware/captures/review_2026-11-30_v1.42/INDEPENDENT_REVIEW_v1.42.md)).

- **Firmware image 1.42 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`) through Round 12 (`1.41`) all returned NOT PASSED (DRY ONLY, never
    flashed); Checkpoint 3 (`WP5` live detected shot) is NOT assigned to `1.30`–`1.42` (next
    minor `1.43+` after Checkpoint 2 PASS).**
  - **`V141-F1` & `V141-N1` (Unconditional launch-time uncertainty check for ALL 5 modes +
    distinct `LINK_SHOT_F_UNCERTAIN` flag):** Separated pulse-shape equivalence from launch-time
    equivalence inside `plan_interval_consistent()` (`src/shot.c`) so fixed-shape `UPSTREAM` and
    `CUSTOM` modes also validate `[speed_lo_mps, speed_hi_mps]` and refuse to timing-independent
    D4 fallback whenever endpoint launch-time spread exceeds `200 us` (verified on default &
    non-default geometry `x_ref=1.0`, negative targets `x_ref=71.6`, exact `200` vs `202 us`,
    and the `1100`/`1099` 12-sample shelf in both orders). Preserved `STROBE_LUT_F_MISSING`
    (`0x01`) strictly for genuinely absent LUT entries; added `shot_result_t.interval_rejected`
    and Protocol 5 flag `LINK_SHOT_F_UNCERTAIN` (`0x20`) in `src/link_proto.[ch]`, `src/cli.c`,
    and `pi/pitrac_link.py` (`interval_uncertain`).
  - **`V141-F2` (Mathematically sound outward endpoint rounding):** Rounded `adc_transit_lo_ns`
    down (`floor`) and `adc_transit_hi_ns` up (`ceil`), and rounded `speed_lo_mps` outward down
    and `speed_hi_mps` outward up via `nextafter`/`nextafterf` from exact double-precision widths
    in `src/detect_shot.c` so integer-ns quantization and float conversion never shrink the
    bracket inward (closing both `142 @ 747, 40.90 mm` -> bin 35 and `126 @ 1503, 39.31 mm` ->
    missing bin 39 controls).
  - **`V141-F3` (Terminal reentry guard at `j == 0` and `rise_scan_hi`):** Cleared `f_out_ok` /
    `r_out_ok` whenever a subsequent outer sample reenters `[thr_lo, ...)` without exiting again
    in `src/detect_shot.c` (closing the `k=0:1099, k=1:1092, 2..141:2100` dip+reentry and exact
    boundary equality `ch5[0] == thr_lo` controls while preserving `+25` continuations and
    `refine_decim2_slow_pass_125k`).
  - **`V141-F4` & `V141-F5` (Strict PC-relative canonical `tbb`/`tbh` + fail-closed SP
    destination classification):** Upgraded `stack_bound_v142.py` to require strictly PC-relative
    `tbb [pc, rIdx]` / `tbh [pc, rIdx, lsl #1]` with contiguous `cmp; bhi/bcs/bhs; tbb/tbh`,
    zero table address gaps, and Pass-2 domination in the unified predecessor set (rejecting
    `tbb [r2, r3]`, missing bounds, table gaps, and `tbb` targeting another dispatch's guard),
    AND classify SP destination registers FIRST before addressing-mode writeback checks
    (rejecting `ldr.w sp, [sp]`, `ldrd r0, sp, [r1]`, `ldmia r0, {r1, sp}`, `pop {r0, sp}`):
    `682` reachable functions; `2,220 B` FG + `400 B` ordinary `0x80` IRQ = `2,620 B / 4,096 B`
    (`1,476 B` margin).
  - **`V141-N2` (Accurate subsecond timeout formatting & non-flaky 16k scope fixture):** Added
    `_fmt_timeout()` in `tools/scope.py` (prints `0.15 s`, never `0 s`) and gave the 16,384-sample
    complete-record parse in `tools/tests/test_scope.py:test_v116_f3_triggered` a `5.0 s` budget
    while retaining dedicated `0.15 s` / `0.3 s` timeout tests and leaving production timeouts
    unchanged.
  - **Verification:** Deterministic Release ARM `1.42` (`SOURCE_DATE_EPOCH=1796162400`,
    `Dec  1 2026 22:00:00`), BIN 299308 B `2334AC04…2D4E59F5`, UF2 599040 B `80333484…64AA8E4C`,
    ELF 2354540 B `FC59CE4F…5BFF49DC` (all 3 byte-exact); x64 451/451, Win32 451/451, `scope.py`
    45/45 (0 skips), `pitrac-link` 138/138 on Windows (6 POSIX skips), 170/170 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.42/REVIEW_BRIEF_v1.42.md)).

- **Firmware image 1.41 (Checkpoint 2 Round 12 — NOT PASSED: `V141-F1`–`F5`, `N1`–`N2`; DRY ONLY,
  NOT flashed):** Superseded by `1.42`
  ([1.41 report](Hardware/firmware/captures/review_2026-11-30_v1.41/INDEPENDENT_REVIEW_v1.41.md)).

- **Firmware image 1.41 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`) through Round 11 (`1.40`) all returned NOT PASSED (DRY ONLY, never
    flashed); Checkpoint 3 (`WP5` live detected shot) is NOT assigned to `1.30`–`1.41` (next
    minor `1.42+` after Checkpoint 2 PASS).**
  - **`V140-F1` (Uncertainty interval carried into plan selection):** Exported the observed
    crossing-width bracket `[adc_transit_lo_ns, adc_transit_hi_ns]` and speed uncertainty interval
    `[speed_lo_mps, speed_hi_mps]` from `detect_shot_refine_event()` (`src/detect_shot.[ch]`,
    with `thr_eps = max(base_span/2 + 4, h_med/256)`) into `shot.c` (`plan_interval_consistent()`).
    Refuses clean plans to D4 fallback whenever ANY attainable speed/LUT bin in `[speed_lo_mps,
    speed_hi_mps]` is missing/invalid, changes active slot mask / pulse count / slot-0 usage,
    varies per-slot width by `> 10 us`, or shifts first-slot target timing by `> 200 us`
    (closing the 11/12/13-sample `1100`/`1099` 3-pulse bin 35 vs 7-pulse bin 38 shelf jump in
    both orders while passing clean materially-equivalent bin transitions such as `20/21` and
    `73/74` and all clean interior positive controls).
  - **`V140-F2` (No unobserved `j == 0` symmetric reflection):** Removed the symmetric
    extrapolation when `ch5[0]` has not crossed below `thr_lo`, refusing unobserved newest-edge
    snapshots conservatively to D4 fallback (closing the early `1099` snapshot vs `+25`
    baseline/shelf continuations while `refine_decim2_slow_pass_125k` observes `thr_lo` at
    `ch5[2] = 992 < 993` with zero extrapolation).
  - **`V140-N1` (Exact `detect_shot_last_scan_ops()` on every exit path):** Reset
    `s_last_scan_ops = 0u` at entry of `detect_shot_refine_event()` / `refine_interval()`, counted
    every `snap->ch5[]` read via `read_ch5()` before testing bit-15 poison, and published the
    exact count on every exit path (`0` on hw_err/invalid timestamps, `1` on baseline[0] poison,
    `257` on search[0] poison).
  - **`V140-F3`, `V140-F4`, `V140-N2` (Instruction-verified veneers with mandatory Thumb bit 0,
    two-pass unified jump-table predecessor set, fixed `\badr\b` regex):** Upgraded
    `stack_bound_v141.py` to remove the name-only `_veneer` shortcut, recognize zero-frame veneers
    strictly by exact 2-entry `ldr.w pc, [pc, #imm]` + `.word` encoding at `lit_addr` with
    mandatory Thumb bit 0 == 1 before masking (framed `demo_veneer` analyzes normally as `24 B`;
    even target `0x20001628` and multi-`.word` blocks fail closed); run Pass 1 table decoding
    globally across all `tbb`/`tbh` and word tables before Pass 2 builds the unified
    `incoming_targets` predecessor set and checks `(cmp_gidx .. ldr_gidx]` domination (catching
    nonadjacent `bx lr`-separated and `> 127`-entry tables targeting another table's guard); and
    fix line 383's literal backspace byte to `r"\badr\s+\w+,\s*([0-9a-fA-F]+)"`: `675` reachable
    functions; `2,220 B` FG + `400 B` ordinary `0x80` IRQ = `2,620 B / 4,096 B` (`1,476 B` margin).
  - **Verification:** Deterministic Release ARM `1.41` (`SOURCE_DATE_EPOCH=1796158800`,
    `Dec  1 2026 21:00:00`), BIN 298516 B `8F045ADA…2B9FBC81`, UF2 597504 B `2F66EE6A…564880EE`,
    ELF 2352972 B `9703FF08…BA55185` (all 3 byte-exact); x64 447/447, Win32 447/447, `scope.py`
    44/44 (0 skips), `pitrac-link` 138/138 on Windows (6 POSIX skips), 165/165 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.41/REVIEW_BRIEF_v1.41.md)).

- **Firmware image 1.40 (Checkpoint 2 Round 11 — NOT PASSED: `V140-F1`–`F4`, `N1`–`N2`; DRY ONLY,
  NOT flashed):** Superseded by `1.41`
  ([1.40 report](Hardware/firmware/captures/review_2026-11-30_v1.40/INDEPENDENT_REVIEW_v1.40.md)).

- **Firmware image 1.40 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`) through Round 10 (`1.39`, where all Round 9 counterexamples were
    closed and all offline/Python/mutation gates passed) all returned NOT PASSED (DRY ONLY, never
    flashed); Checkpoint 3 (`WP5` live detected shot) is NOT assigned to `1.30`–`1.40` (next
    minor `1.41+` after Checkpoint 2 PASS).**
  - **`V139-F1` & `V139-N1` (Median-peak thresholds + direct crossing-time uncertainty bracketing
    + exact sample-read counter):** Derived crossing thresholds from the 3-sample median peak
    `pk_med` AND directly bracketed half-height crossing-time ambiguity across `[thr_lo, thr_hi]`
    (covering `thr_50(pk_med)`, `thr_50(pk_v)`, and `thr_eps = max(base_span/2 + 4, h_med/64)`)
    in `src/detect_shot.c` (`refine_interval()`), refusing to D4 fallback whenever
    `(w_outer - w_inner) > 0.08 * w_inner + 1.5` samples (blocking clean-bin flips from 1-code
    peak `2101/2102` or shelf `1100/1099` perturbations on half-height shelves in both orders
    while preserving clean quiet/noisy/fast/slow pulses). Counted every `snap->ch5[]` read 1-for-1
    across all passes (including baseline, poison/sat, and both stride ends in
    `flank_flatness_score()`), documenting the exact `<= 6 * snap->len` read-count contract in
    `src/detect_shot.h` and `src/detect_shot.c`.
  - **`V139-F2` (Executable-entry-only target resolution):** Restricted `addr_to_exec_body` /
    `alias_to_exec_body` in `stack_bound_v140.py` strictly to decoded Thumb executable entries
    (excluding all `.word`/`.short`/`.byte`/etc. data-only symbols such as `rtwopi`) and rejected
    any reachable non-excluded call/branch/veneer edge targeting a missing or non-executable
    symbol (verified by veneer-to-`rtwopi` and direct-call-to-`rtwopi` `--self-test` controls).
  - **`V139-F3` (Strict 4-instruction canonical allowlist for word-address jump tables):**
    Replaced the blacklist clobber check in `decode_word_table_targets()` with a strict contiguous
    4-instruction allowlist (`cmp rIdx, #K` -> `bhi/bcs/bhs <outside>` -> `add/adr rBase, pc` ->
    `ldr.w pc, [rBase, rIdx, lsl #2]`, `rBase != rIdx`, strict domination across `(cmp_gidx ..
    ldr_gidx]`), rejecting any intervening instruction including `ldmia r1!, {r0, r3}` in
    `--self-test`: `674` reachable functions; `2,220 B` FG + `400 B` ordinary `0x80` IRQ =
    `2,620 B / 4,096 B` (`1,476 B` margin).
  - **Verification:** Deterministic Release ARM `1.40` (`SOURCE_DATE_EPOCH=1796155200`,
    `Dec  1 2026 20:00:00`), BIN 296396 B `EE7D9C1A…2EFF6745`, UF2 592896 B `7345F7DD…99A5DC0`,
    ELF 2335844 B `409F3F67…126A4AB` (all 3 byte-exact); x64 443/443, Win32 443/443, `scope.py`
    44/44 (0 skips), `pitrac-link` 138/138 on Windows (6 POSIX skips), 160/160 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.40/REVIEW_BRIEF_v1.40.md)).

- **Firmware image 1.39 (Checkpoint 2 Round 10 — NOT PASSED: `V139-F1`–`F3`, `N1`; DRY ONLY,
  NOT flashed):** Superseded by `1.40`
  ([1.39 report](Hardware/firmware/captures/review_2026-11-30_v1.39/INDEPENDENT_REVIEW_v1.39.md)).

- **Firmware image 1.39 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`) through Round 9 (`1.38`, where `V137-F3`, `V137-F4`, and `V137-N1`
    were closed with 0 non-blocking findings) all returned NOT PASSED (DRY ONLY, never flashed);
    Checkpoint 3 (`WP5` live detected shot) is NOT assigned to `1.30`–`1.39` (next minor `1.40+`
    after Checkpoint 2 PASS).**
  - **`V138-F1` (Scale-invariant smooth-ramped stride-flatness + 3-sample median peak + tight
    quartile shoulder rejection):** Replaced the hard-`band_w` / single-sample-peak dwell
    heuristic in `src/detect_shot.c` (`refine_interval()`) with a strictly $O(N)$ (`<= 4N`),
    $O(1)$-stack smooth stride-flatness score (`flank_flatness_score()` over stride
    `d = max(3, round(0.06*span))` against `slope_ref = max(max(16, base_span), 0.60*h_med*(d/span))`,
    limit `0.16*span + 3.0`), a 3-sample median peak reference `pk_med` with smooth piecewise-linear
    upper/lower band ramps (`top_lo = clamp(base_span+4, 20, 40)`, `top_hi = top_lo + 6`,
    `lo_ramp = max(8, h_med/32)`), and tighter quartile limits (`q_lim = 0.35*span + 3.0`).
    Closes both `V138-F1` counterexample families (stepped `1850/1950` `k=406=1850 vs 1849` plus
    wider steps, and peak-noise `k=480=2100 vs 2101` on alternating `84/116` `shelf=2004` & quiet
    `shelf=2076`) in both orders through `shot.c` while preserving all clean positive controls.
  - **`V138-F2` (Same-address ELF alias canonicalization & fail-closed unresolved targets):**
    Upgraded `stack_bound_v139.py` to resolve veneers and call targets by executable body address
    (`____aeabi_f2d_veneer` -> `__aeabi_f2d` `12 B`, `____wrap___aeabi_d2iz_veneer` ->
    `__wrap___aeabi_d2iz` `40 B`, `____wrap___aeabi_d2lz_veneer` -> `__wrap___aeabi_d2lz` `0 B`)
    and fail closed on ANY reachable non-excluded call edge with no executable body (`674`
    reachable functions; `2,220 B` FG + `400 B` ordinary `0x80` IRQ = `2,620 B / 4,096 B`,
    `1,476 B` margin).
  - **`V138-F3` (Word-table guard comparison dominance):** Extended `decode_word_table_targets()`
    domination audit to `(cmp_gidx .. ldr_gidx]` (specifically including `guard_gidx` itself so a
    branch skipping `cmp rIdx, #K` directly to `bhi`/`bcs`/`bhs` fails closed), verified by both
    setup-bypass and guard-entry negative controls in `--self-test`.
  - **Verification:** Deterministic Release ARM `1.39` (`SOURCE_DATE_EPOCH=1796151600`,
    `Dec  1 2026 19:00:00`), BIN 295892 B `AFA568DC…4ED6FCC18`, UF2 591872 B `55EBF391…BB941E4`,
    ELF 2330856 B `0F30F525…CF59376B` (all 3 byte-exact); x64 441/441, Win32 441/441, `scope.py`
    44/44 (0 skips), `pitrac-link` 138/138 on Windows (6 POSIX skips), 158/158 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.39/REVIEW_BRIEF_v1.39.md)).

- **Firmware image 1.38 (Checkpoint 2 Round 9 — NOT PASSED: `V138-F1`–`F3`, 0 non-blocking;
  DRY ONLY, NOT flashed):** Superseded by `1.39`
  ([1.38 report](Hardware/firmware/captures/review_2026-11-30_v1.38/INDEPENDENT_REVIEW_v1.38.md)).

- **Firmware image 1.38 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`), Round 2 (`1.31`), Round 3 (`1.32`), Round 4 (`1.33`), Round 5
    (`1.34`), Round 6 (`1.35`), Round 7 (`1.36`), and Round 8 (`1.37`, where `V136-F3` 3-artifact
    BIN+UF2+ELF reproduction was closed) all returned NOT PASSED (DRY ONLY, never flashed);
    Checkpoint 3 (`WP5` live detected shot) is NOT assigned to `1.30`–`1.38` (next minor `1.39+`
    after Checkpoint 2 PASS).**
  - **`V137-F1` (Uninterrupted 1-Lipschitz in-band sliding-window dwell detector):** Replaced the
    hard `f_dwell_open`/`r_dwell_open` reset on out-of-band samples in `detect_shot.c`
    (`refine_interval()`) with a strictly $O(N)$ (`<= 4N`), $O(1)$-stack uninterrupted two-pointer
    sliding-window count (`f_in_band`/`r_in_band`) of `[thr_625, hi_cut)` samples inside every
    contiguous `band_w` window on BOTH flanks. Raising or lowering an isolated middle sample across
    `hi_cut` or `thr_625` changes the dwell count by at most 1 instead of splitting a 61-sample
    shelf in half; closes BOTH exact `V137-F1` pairs (`baseline=100, 2075/2076` and `alternating
    84/116, 2003/2004`) plus `lo_cut` (`225/224`) symmetry in both orders through `shot.c` while
    preserving clean quiet and noisy positive controls.
  - **`V137-F2` & `V137-N1` (Global cross-symbol CFG, word-table guard domination, strict missing-ELF):**
    Upgraded `stack_bound_v138.py` to propagate CFG successors and live SP by global instruction
    address across symbol boundaries for `cbz`/`cbnz` (`trigtab+0x2e2 -> __wrap_atan2+0x5c`,
    `__wrap_cosf -> fsc_sintail+0x1a`), `b*` (`__wrap_cos -> drr_core+0xa0`), and implicit
    fall-through (`__wrap___aeabi_d2iz -> double2int_z_entry`), failing closed on any invalid
    target/fall-through; validated word-address jump-table guard target avoidance AND strict
    guard domination over `ldr.w pc`; added real-instruction-stream `--self-test` negative
    controls and strict non-zero rejection (`ExitCode=2`) on missing ELF paths: `2,220 B` FG +
    `400 B` ordinary `0x80` IRQ = `2,620 B / 4,096 B` (`1,476 B` margin).
  - **`V137-F3` (Active status docs forward-version consistency):** Marked `1.30`–`1.37` NOT
    PASSED and aligned EVERY active Checkpoint 3 WP5 reference (including `PROGRESS.md` §0
    Firmware row and §10 resume block) consistently to **`1.39+`**.
  - **Verification:** Deterministic Release ARM `1.38` (`SOURCE_DATE_EPOCH=1796148000`,
    `Dec  1 2026 18:00:00`), BIN 294964 B `2876CCF5…5BAA0AA8`, UF2 590336 B `7B903687…CF656177`,
    ELF 2323664 B `DE14ED89…F0E23A38` (all 3 byte-exact); x64 439/439, Win32 439/439, `scope.py`
    44/44 (0 skips), `pitrac-link` 138/138 on Windows (6 POSIX skips), 156/156 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.38/REVIEW_BRIEF_v1.38.md)).

- **Firmware image 1.37 (Checkpoint 2 Round 8 — NOT PASSED: `V137-F1`–`F4`, `N1`; DRY ONLY,
  NOT flashed):** Superseded by `1.38`
  ([1.37 report](Hardware/firmware/captures/review_2026-11-30_v1.37/INDEPENDENT_REVIEW_v1.37.md)).

- **Firmware image 1.37 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`), Round 2 (`1.31`), Round 3 (`1.32`), Round 4 (`1.33`), Round 5
    (`1.34`), Round 6 (`1.35`), and Round 7 (`1.36`) all returned NOT PASSED (DRY ONLY, never
    flashed); Checkpoint 3 (`WP5` live detected shot) is NOT assigned to `1.30`–`1.37` (next
    minor `1.38+` after Checkpoint 2 PASS).**
  - **`V136-F1` (Overlapping sliding-window dwell detector):** Replaced the greedy prefix-resetting
    dwell counter in `detect_shot.c` (`refine_interval()`) with a strictly $O(N)$ (`<= 4N`),
    $O(1)$-stack two-pointer sliding window in BOTH directional scans, advancing the left window
    pointer only while `val(L) > run_min + band_w` so every overlapping contiguous window within
    `band_w` is enforced (closing the `1949` vs `1950` leader pair before the 61-sample `1849`/`1870`
    shoulder in both orders through `shot.c` while preserving clean positive controls).
  - **`V136-F2` (Word-address jump tables, PC-write fail-closed, & self-call SCC audit):** Added
    `stack_bound_v137.py` decoding and validating every admissible entry of all 4 word-address
    jump tables (`ldr.w pc, [rBase, rIdx, lsl #2]` in `cli_service`, `shot_step`, `tud_task_ext`,
    `_strtod_l`) with per-edge live SP, failing closed on ANY unsupported PC write, preserving and
    auditing direct self-calls (`fpow_0`, `fpow_int2`, plus explicit `drr_core+0xa0 -> drr_core`
    leaf modeling and RP2350 DCP `generic_save_state` coroutine return accounting) in the SCC
    audit with conservative recursion stack budgeting, and verifying negative controls on real
    instruction streams in `--self-test`: `2,220 B` FG + `400 B` ordinary `0x80` IRQ =
    `2,620 B / 4,096 B` (`1,476 B` margin).
  - **`V136-F3` (Byte-exact 3-artifact reproduction including debug ELF):** Added C/C++/ASM
    `-ffile-prefix-map` and `-Wa,--debug-prefix-map` mappings (both forward-slash and native
    Windows backslash roots for SDK, source, and build directories) in `CMakeLists.txt`, and
    updated `reproduce_image.ps1` to verify byte-exact `fc /b` and SHA-256 equality of **ALL
    THREE** outputs (`pitrac.bin`, `pitrac.uf2`, AND `pitrac.elf`) across distinct path lengths.
  - **`V136-N1`–`N2`:** Pre-masked C comments (`//...`, `/*...*/`) and string/char literals
    (preserving newlines) in `mutate_v137.py:_index_macro_sites` before locating `CHECK()`/
    `hard_assert()` starts (with `--precheck` negative controls); marked `1.30`–`1.36` NOT PASSED
    and aligned Checkpoint 3 WP5 to `1.38+` across all active status docs.
  - **Verification:** Deterministic Release ARM `1.37` (`SOURCE_DATE_EPOCH=1796144400`,
    `Dec  1 2026 17:00:00`), BIN 294980 B `4BBFF60F…1C3816DA`, UF2 590336 B `A51EBEEA…419B44CC`,
    ELF 2324264 B `CC6F7B2A…7B50F05` (all 3 byte-exact); x64 437/437, Win32 437/437, `scope.py`
    44/44 (0 skips), `pitrac-link` 138/138 on Windows (6 POSIX skips), 154/154 verified mutations,
    `lut_from_controller.py --check` exit 0, `check_doc_links.py` 0 problems
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.37/REVIEW_BRIEF_v1.37.md)).

- **Firmware image 1.36 (Checkpoint 2 Round 7 — NOT PASSED: `V136-F1`–`F4`, `N1`–`N2`; DRY ONLY,
  NOT flashed):** Superseded by `1.37`
  ([1.36 report](Hardware/firmware/captures/review_2026-11-30_v1.36/INDEPENDENT_REVIEW_v1.36.md)).

- **Firmware image 1.36 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`), Round 2 (`1.31`), Round 3 (`1.32`), Round 4 (`1.33`), Round 5
    (`1.34`), and Round 6 (`1.35`) all returned NOT PASSED (DRY ONLY, never flashed); Checkpoint 3
    (`WP5` live detected shot) is NOT assigned to `1.30`–`1.36` (next minor `1.37+` after
    Checkpoint 2 PASS).**
  - **`V135-F1` (High-shoulder compound-waveform rejection):** Added strictly $O(N)$ (`<= 4N`
    inspections) intermediate-flank plateau dwell rejection across `[thr_625, pk_v - 1.5*dip_tol)`
    in `detect_shot.c` (`refine_interval()`), refusing flat, noisy, and sloped compound shoulders
    above as well as below 75% (`1599/1600/1601` up to near-peak `2075`) across both peak orders
    and varying durations while accepting clean square, Gaussian, saturated, triangular, and noisy
    single-wave controls through `shot.c`.
  - **`V135-F2` (Bucketed ADC phase-envelope & boundary-anchor preservation):** Replaced the
    1000 µs observation-dropping gate and single-entry expiry in `adc_engine.c` with bucketed
    phase-envelope merging (`t_first_a`, `t_last_b`, `p_lo_max`, `p_hi_min`, `p_lo_min`,
    `p_hi_max`) and successor-based expiry (`t_now - next->t_last_b > 35000`), failing closed on
    bucket saturation so NO rapid observation is dropped and the boundary anchor straddling
    `t_now - 35 ms` is always preserved; rejects the exact `10000 -> (10002,1001) -> 20000 ->
    44999..45002` shortfall both with and without the `10002` poll.
  - **`V135-F3` (Per-site fail-closed linked ARM stack analyzer):** Added `stack_bound_v136.py`
    resolving all 61 reachable indirect call sites individually by `(caller, pc)` with local
    instruction-context checks (specifically binding inlined `d->out_flush()` in `__wrap_vprintf`
    and `__wrap_puts` to `stdio_usb_out_flush`/`link_out_flush`, `stdio_put_string` to
    `stdio_out_chars_crlf`/`stdio_out_chars_no_crlf`, and auto-discovered alarm callbacks
    `timer_task` + `sleep_until_callback`), mechanically verifying `_usbd_driver`/`s_link_stdio`/
    `stdio_usb` ELF tables, validating EVERY admissible entry of all 18 `tbb`/`tbh` switch tables,
    and passing `--self-test` negative controls including unbound sites inside already-bound
    callers and partially invalid `tbb`/`tbh` tables: `2,220 B` FG + `400 B` ordinary `0x80` IRQ =
    `2,620 B / 4,096 B` (`1,476 B` margin).
  - **`V135-N1`–`N2`:** Added source-site kill provenance verification in `mutate_v136.py`
    confirming file existence, valid line number, and an actual single- or multi-line `CHECK()`/
    `hard_assert()` invocation at that site matching the reported expression (rejecting bogus
    `tests/engine_test.c:142`); matched `src/camera.c`'s 1200 ns launch / early-FIRE projection
    comment to `src/camera.h` and corrected `"12.5%"` to `"6.25% (h/16)"` in `src/detect_shot.c`.
  - **Verification:** Deterministic Release ARM `1.36` (`SOURCE_DATE_EPOCH=1796112000`,
    `Dec  1 2026 08:00:00`), BIN 294804 B `79ADFA03…750A1FED`, UF2 589824 B `EB29ABB0…66A82E7B`;
    x64 435/435, Win32 435/435, `scope.py` 44/44 (0 skips), `pitrac-link` 138/138 on Windows (6
    POSIX skips), 152/152 verified mutations, `lut_from_controller.py --check` exit 0,
    `check_doc_links.py` 0 problems ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.36/REVIEW_BRIEF_v1.36.md)).

- **Firmware image 1.35 (Checkpoint 2 Round 6 — NOT PASSED: `V135-F1`–`F4`, `N1`–`N2`; DRY ONLY,
  NOT flashed):** Superseded by `1.36`
  ([1.35 report](Hardware/firmware/captures/review_2026-11-30_v1.35/INDEPENDENT_REVIEW_v1.35.md)).

- **Firmware image 1.35 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`), Round 2 (`1.31`), Round 3 (`1.32`), Round 4 (`1.33`), and Round 5
    (`1.34`) all returned NOT PASSED (DRY ONLY, never flashed); Checkpoint 3 (`WP5` live detected
    shot) is NOT assigned to `1.30`–`1.35` (next minor `1.36+` after Checkpoint 2 PASS).**
  - **`V134-F1` (Waveform identity without valley cliff):** Replaced the 25%-of-peak dip heuristic
    in `detect_shot.c` (`refine_interval()`) with a strictly $O(N)$ (`<= 4N` inspections)
    connected-excursion symmetric unimodality check against the empirical ADC noise floor
    (`dip_tol = clamp(2*base_span, 16, 64)` codes) plus 75%/50%/25%/6.25% edge-shape shelf
    rejection, refusing ambiguous valleys (including 775/776/800) and zero-dip shelves in both
    peak orders while accepting clean single-wave controls through `shot.c`.
  - **`V134-F2` & `V134-F3` (Continuous-time ADC phase envelope & strict 16-sample budget):**
    Replaced single-anchor floor-rounded cadence tracking in `adc_engine.c` with exact integer
    half-conversion phase `p(T) = 2*C(T) - T` over a bounded 35 ms sliding history ring
    (`ADC_CAD_HIST_LEN = 48`), carrying full `[t_a, t_b]` and `[c_lo, c_hi]` intervals across
    re-anchoring so read-bracket stalls on either side enclose known conversion timestamps (e.g.
    slot 1494 @ `10990 us`), odd/even poll intervals (`1001 us`) in both clock phases with empty
    or moving FIFOs accumulate zero rounding drift, vanishing slow/fast streams fail closed, and
    the strict non-expanding 16-conversion (`32 us`) budget is enforced.
  - **`V134-F4` (Fail-closed linked ARM stack analyzer):** Added `stack_bound_v135.py` directly
    enumerating all registered IRQs (`alarm_pool_irq_handler`, `dcd_rp2040_irq` on IRQ 14,
    `low_priority_worker_irq`, `usb_irq`), decoding all 18 `tbb`/`tbh` switch tables, closing all
    reachable indirect edges (`stdio_getchar_timeout_us`->`stdio_usb_in_chars`,
    `pitrac_yield_ms`->`cli_poll`, `link_out_chars`, `link_cli_out_put`->`cli_emit`, etc.),
    keeping operational read-only `cmd_cfg`/`cmd_upd`, auditing SP instructions and SCCs, and
    failing closed on broken premises (`--self-test` PASS): `2,268 B` FG + `512 B` ordinary `0x80`
    IRQ = `2,780 B / 4,096 B` (`1,316 B` margin).
  - **`V134-N1`–`N3`:** Restricted `mutate_v135.py` C-test kill parser strictly to real `CHECK`
    and `hard_assert` grammars (existing source file, exact matching case name, nonempty
    expression) with self-tests rejecting `hard_assert support unavailable` and
    `tests/mock.c:7: runner failed: fixture input missing`; synchronized `REVIEW_BRIEF_v1.35.md`
    stack numbers verbatim to `stack_bound.txt` and updated `src/camera.h` to document the 1200 ns
    launch / early-FIRE projection accurately; added `DETECT_SHOT_MAX_WORDS_PER_STEP = 32u`
    per-service FIFO drain budget in `src/detect.c` preserving `s_shot_last_empty_us` and never
    inferring quiet while undrained.
  - **Verification:** Deterministic Release ARM `1.35` (`SOURCE_DATE_EPOCH=1796112000`,
    `Dec  1 2026 08:00:00`), BIN 294084 B `C6796F6A…CE1208CA`, UF2 588288 B `740D97D9…5779CD8`;
    x64 432/432, Win32 432/432, `scope.py` 44/44 (0 skips), `pitrac-link` 138/138 on Windows (6
    POSIX skips), 148/148 verified mutations, `lut_from_controller.py --check` exit 0,
    `check_doc_links.py` 0 problems ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.35/REVIEW_BRIEF_v1.35.md)).

- **Firmware image 1.34 (Checkpoint 2 Round 5 — NOT PASSED: `V134-F1`–`F5`, `N1`–`N3`; DRY ONLY,
  NOT flashed):** Superseded by `1.35`
  ([1.34 report](Hardware/firmware/captures/review_2026-11-30_v1.34/INDEPENDENT_REVIEW_v1.34.md)).

- **Firmware image 1.34 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`), Round 2 (`1.31`), Round 3 (`1.32`), and Round 4 (`1.33`) all
    returned NOT PASSED (DRY ONLY, never flashed); Checkpoint 3 (`WP5` live detected shot) is NOT
    assigned to `1.30`–`1.34` (next minor `1.35+` after Checkpoint 2 PASS).**
  - **`V133-F1` (Camera trigger & dry strobe gate ownership):** Excluded manual camera trigger
    high (`gpio 10 1`) and nonzero strobe gate setpoint (`strobe gate > 0`) while `shot_state() !=
    SHOT_IDLE` (always permitting safe low/0); added `camera_trigger_is_high()` and
    `strobe_dry_gate_ready()`, checked on `shot_arm(true)` and every `shot_step()` while armed.
  - **`V133-F2` & `V133-F6` (O(N) linear multi-peak excursion analysis):** Replaced the
    per-excursion full-window scan in `detect_shot.c` (`refine_interval()`) with a single-pass
    $O(N)$ valley-splitting local-peak detector bounded strictly to disjoint peak segments (<= 4N
    sample inspections, eliminating the 1.78M-inspection quadratic blowup) that splits peaks across
    small valley lifts (`109`) and flags shallow double-humps as ambiguous (`DQ_NO_CROSSING` / D4).
  - **`V133-F3` (ADC cadence-deficit propagation & FIFO read skew):** `adc_engine.c` retains
    admitted conversion-count deficits across the full 35 ms ring-flush window (never discarded on
    1 ms re-anchoring), rejects deficits > 16 raw samples (32 us), propagates smaller admitted
    deficits into `t_newest_min_us`, and brackets `FCS.LEVEL` with two `WRITE_ADDR` reads (`w1`,
    `w2`) so DMA drain during the read widens `fifo_at_w1_max`.
  - **`V133-F4` (Conservative sub-tick + PIO pipeline launch tolerance & clip refusal):**
    `camera_start_for_deadline()` models integer-tick truncation + 4-cycle PIO enable-to-`set`
    pipeline + encoded early-FIRE cycles in nanoseconds (`CAM_DEADLINE_TOL_NS = 1200 ns`) and
    explicitly refuses unrepresentable `first_delay_us > cam_timeout_us` with
    `CAM_START_DELAY_EXCEEDS_TIMEOUT` / `SHOT_END_REFUSED` instead of silently clamping.
  - **`V133-F5` (Reproducible call-site/edge ARM stack bound):** Added `stack_bound_v134.py`
    analyzing `build_v1.34/pitrac.elf` directly (exact call-site live SP, RAM veneers, switch
    tables, indirect callbacks, actual `0x80` single-priority NVIC IRQ model): `2,220 B` FG +
    `472 B` ordinary IRQ = `2,692 B / 4,096 B` (`1,404 B` margin).
  - **`V133-N1`–`N4`:** Hardened `mutate_v134.py` per-test-block source-assertion parser (+
    precheck negative self-test); strengthened `cli_optical_test.c` exact `DRY profile` line
    assertion; updated `pi/pitrac_link.py` to protocol-5 capability wording; added `VERBATIM` in
    `tests/CMakeLists.txt` for Windows Ninja `$` preservation.
  - **Verification:** Deterministic Release ARM `1.34` (`SOURCE_DATE_EPOCH=1796112000`,
    `Dec  1 2026 08:00:00`), BIN 293252 B `C86853F4…C54B5DF`, UF2 586752 B `1D347165…CC904B1`;
    x64 427/427, Win32 427/427, `scope.py` 44/44, `pitrac-link` 138/138 on Windows (6 POSIX
    skips), 140/140 verified mutations, `lut_from_controller.py --check` exit 0,
    `check_doc_links.py` 0 problems ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.34/REVIEW_BRIEF_v1.34.md)).

- **Firmware image 1.33 (Checkpoint 2 Round 4 — NOT PASSED: `V133-F1`–`F6`, `N1`–`N4`; DRY ONLY,
  NOT flashed):** Superseded by `1.34`
  ([1.33 report](Hardware/firmware/captures/review_2026-11-30_v1.33/INDEPENDENT_REVIEW_v1.33.md)).

- **Firmware image 1.33 details (superseded — NOT PASSED):**
  - **Prior Round 1 (`1.30`), Round 2 (`1.31`), and Round 3 (`1.32`) all returned NOT PASSED
    (DRY ONLY, never flashed); Checkpoint 3 (`WP5` live detected shot) is NOT assigned to
    `1.30`–`1.33` (next minor `1.34+` after Checkpoint 2 PASS).**
  - **`V132-F1` (Optical readiness & CLI guards):** `shot_arm(true)` and `shot_step()` require
    `beam_optically_active()` (`beam_enabled() && beam_level() > 0u && beam_duty() > 0.0f`,
    leaving locked `src/beam.c` unchanged). `beam duty 0` is never refused (safety stop) and
    immediately disarms `SHOT_ARMED` / drops `PIN_SYSTEM_READY`; disruptive `threshold` setters /
    sweeps and nonzero `beam` setters are refused while `shot_state() != SHOT_IDLE` while
    read-only status remains allowed. Covered end-to-end through verbatim CLI handlers + real
    `beam.c` + real `shot.c` (`cli_optical_test.c`).
  - **`V132-F2` (Per-excursion peak/crossing association):** `detect_shot.c` (`refine_interval()`)
    scans every contiguous excursion above `baseline + 8` independently using its own local
    half-height, fixes the newest-first index-direction rise-before-earliest-fall check, and fails
    closed to D4 when multiple excursions have feasible falling crossings (verified on the exact
    paired counterexample and single-wave positive control through both `detect_shot` and `shot.c`).
  - **`V132-F3` (ADC FIFO backlog & continuous 500 ksps cadence):** `adc_armed_snapshot()` reads
    `FCS.LEVEL` inside the opening IRQ-masked clock bracket `[t_open_before, t_open_after]` to
    bound conversion time conservatively under 8-entry FIFO backlog without overflow, and tracks
    O(1)-bounded continuous 500 ksps conversion cadence via `adc_ring_poll_wrap()` to reject
    paused/resumed converters.
  - **`V132-F4` (Absolute camera launch deadline):** Added `camera_start_for_deadline()` in
    `src/camera.[ch]`; `shot.c` anchors the absolute target fire timestamp to the physical fall
    midpoint and carries it to launch, performing all slow setup before an IRQ-masked bracket right
    at PIO trigger rise and re-evaluating `t_after + actual_delay_us` honestly for `late`.
  - **`V132-F5` (Core-0 stack bound):** Owner-approved `PICO_STACK_SIZE=0x1000` (4,096 B) in
    `CMakeLists.txt` with complete link-specific worst-case call-graph + 2-level nested IRQ
    (extended FP + alignment) stack proof (`2,468 B / 4,096 B`, `1,628 B` margin), preserving
    retained RAM (`s_mirror 0x20000110/0xa0`, `s_notes 0x200001b0/0x58`) and `cmd_strobe` `288 B`.
  - **`V132-F6` (Real production ADC ownership in `shot_supply_test`):** Removed local ownership
    mocks; extracted verbatim production `adc_engine_set_shot_owned`, `adc_engine_shot_owned`,
    `adc_engine_bench_capture_active`, `adc_engine_mode`, and `adc_ring_running` from
    `src/adc_engine.c`, proving real `adc_capture()` is refused while owned and available after
    supply-loss cleanup (`power_fsm.c` unchanged).
  - **`V132-N1`–`N4`:** Refused `shot cfg` mutations while active (`cli.c` + `shot_set_cfg()`);
    fixed all 4 test labeling/assertion mismatches (`engine_test.c`, `adc_snap_test.c`,
    `test_pitrac_link.py`, `cli_optical_test.c`); hardened `mutate_v133.py` (120 s build timeout,
    timeouts/unverified exits classified as ERROR never kills, TEMP prefix stripped from assertion
    predicates, 130 mutations); updated `strobe prof lut` fallback printout (`applied=none
    attempted=<bin>`) and `id` banner (`mic post-shot analysis (D6)`).
  - **Verification (software/host/PIO-sim/Release-object only; zero hardware acceptance):** two
    fresh Release ARM builds at `SOURCE_DATE_EPOCH=1796106000` (`Dec  1 2026 06:20:00`) match
    byte for byte (BIN 291308 B `80FC62CB…5BB8E47`, UF2 582656 B `E9DCB524…63F9216`, ELF
    297448 text / 0 data / 443560 bss, `PICO_STACK_SIZE=4096 B`, `cmd_strobe` `sub sp, #288`,
    retained RAM unchanged, `detect.pio`/`power_fsm.c`/`beam.c` unchanged); host x64 **421/421**
    and full Win32 (`0x014c`, `sizeof(size_t)==4`) **421/421**; `scope.py` **44/44**; Windows
    `pitrac-link` **138/138** (6 POSIX skips); LUT `--check` exit 0; `check_doc_links.py` 0
    problems ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.33/REVIEW_BRIEF_v1.33.md)).

- **Firmware image 1.32 (Checkpoint 2 Round 3 — NOT PASSED: `V132-F1`–`F7`, `N1`–`N4`; DRY ONLY,
  NOT flashed):** Superseded by `1.33`
  ([1.32 report](Hardware/firmware/captures/review_2026-11-30_v1.32/INDEPENDENT_REVIEW_v1.32.md)).

- **Firmware image 1.31 (Checkpoint 2 Round 2 — NOT PASSED: `V131-F1`–`F9`, `N1`–`N5`; DRY ONLY,
  NOT flashed):** Superseded by `1.32`/`1.33`
  ([1.31 report](Hardware/firmware/captures/review_2026-11-30_v1.31/INDEPENDENT_REVIEW_v1.31.md)).

- **Firmware image 1.30 (Checkpoint 2 Round 1 — NOT PASSED: `V130-F1`–`F6`, `N1`–`N3`; DRY ONLY,
  NOT flashed):** Superseded by `1.31`/`1.32`/`1.33`
  ([1.30 brief](Hardware/firmware/captures/review_2026-11-30_v1.30/REVIEW_BRIEF_v1.30.md)).
  - **`V129-N1`–`N3`:** `adc_read_avg_safe()` aborts on `s_ring_dma_unsafe` after `ring_stop()`
    with 0 direct conversions and `*out_base` untouched; `cmd_capture_trig()` reports neutral
    `ERR: capture failed (bad arguments or ADC/DMA fault)`; `campio.detect_pio_notches_during_poll`
    runs both full 75-phase notch sweeps at both offsets `0` and `24`.
  - **`WP3` (dry detected shot):** Exclusive PIO2 SM0 shot mode (`detect_arm_shot()` / verbatim
    `detect_shot_step()` preserving `1.29`'s `ERLPERTU` PC/FIFO/RXSTALL contract while
    `detect_service()` steals 0 words); dry-only single-stage `strobe_gated_arm_profile()`
    enforcing `STROBE_REFUSE_GATED_LIVE` and keeping `STROBE_LIVE_SPAN_MAX_US = 30000u`;
    `shot_step()` enforcing A9 order (beam quench + detect disarm + static-BSS
    `adc_armed_snapshot()` before `ADC_MODE_IDLE`), `detect_shot_refine()`, selected pattern or
    D4 driver fallback on invalid speed, `strobe_compute_first_delay()`, `camera_start()`,
    `CAM_TIMEOUT` `STROBE_GATE_CLOSED` witness, return to `SHOT_IDLE` + `HPF_TRACK`, Pi-present-gated
    `PIN_SYSTEM_READY` and non-blocking `1000 us` `PIN_IRQ_OUT`, and `noinline` `cmd_shot` CLI.
  - **`WP4` (calibration persistence):** Carved `x_ref_mm`, `detect_shot_quiet_us`,
    `detect_shot_min_us`, `shot_hand`, and `shot_pattern_mode` out of `pitrac_cfg_t.reserved[123]`
    (`CFG_VERSION == 1u`, `256 B`, pre-1.30 zero-byte compat, NaN/range clamping in
    `cfg_apply_shot()`, and `shot_state() != SHOT_IDLE` flash-write guard).
  - **`WP6` (dry-only Protocol 5):** `LINK_PROTO_VERSION = 5u` (`UPDATE_PROTOS = (1, 2, 3, 4, 5)`),
    `LINK_SHOT_REPORT = 0x05` (`47 + 8 * n_pulses <= 175 B`, `peak_ma = 0` & `live = 0`), and
    `pitrac-link shot-last [--json]`.
  - **Verification (software/host/PIO-sim/Release-object only; zero hardware acceptance):** two
    fresh Release ARM builds at `SOURCE_DATE_EPOCH=1796092109` (`Dec  1 2026 02:28:29`) match
    byte for byte (BIN 283852 B `298BEF91…5EB3ACE2`, UF2 567808 B `ADDC1573…641E6A61`, `cmd_strobe`
    stack `288 B`, retained RAM unchanged); host x64 **395/395** and full Win32 **395/395**;
    `scope.py` **44/44**; Windows `pitrac-link` **138/138** (6 POSIX skips); LUT `--check` exit 0;
    **91/91** mutations caught in disposable `%TEMP%` copy (`tree_hash.py` 609 files `differ: none`)
    ([review brief](Hardware/firmware/captures/review_2026-11-30_v1.30/REVIEW_BRIEF_v1.30.md)).
- **Firmware image 1.29 (Checkpoint 1: WP0–WP2, branch `feature/fw-shot-path`) PASSED
  [independent offline closure review](Hardware/firmware/captures/review_2026-11-30_v1.29/INDEPENDENT_REVIEW_v1.29.md)
  (0 blocking `V129-F`; 3 non-blocking `V129-N1`–`N3` deferred to Checkpoint 2; software &
  artifact gate only — NOT flashed):** closes both blocking
  (`V128-F1`–`F2`) and one non-blocking (`V128-N1`) findings from rejected `1.28`
  ([1.28 report](Hardware/firmware/captures/review_2026-11-30_v1.28/INDEPENDENT_REVIEW_v1.28.md)),
  retains all prior `1.24`–`1.28` closures on top of reviewed `1.23` (`9f532ef`), with **zero**
  safety-limit or hardware-control regressions (`STROBE_LIVE_SPAN_MAX_US` locked at `30 ms` until
  WP5, `GPIO27` untouched, beam duty `<= 25 %` untouched, `src/detect.pio` untouched, retained RAM
  layout unchanged, `cmd_strobe` stack `288 B`, WP3 unwired).
  - **WP0:** `stat` / `stat reset` superloop latency telemetry (`"no-yield"` / `"with yield"` /
    `in_yield`, buckets saturated at `UINT32_MAX`); `detect log` CSV adds `max_read_gap_us`.
  - **WP1:** `tools/lut_from_controller.py` compiles `weighted020/CONTROLLER.json` into flash-only
    `src/strobe_lut.[ch]` (`--check` verified); `src/strobe_profile.[ch]` adds `strobe_profile_t`,
    dry (150 ms) and live (30 ms) validators, 5 C pattern modes (`lut`, `short`, `mixed`, `upstream`,
    `custom`), fixed-Stage-0 reconciliation + post-slip 150 ms dry-span re-validation for **both**
    multi-pulse and single-pulse Stage 1 (`V125-F1`, `V126-F4`: `wait=149,980` OK at `150,000 us`,
    `wait=149,981`/`UINT32_MAX` refused with buffer untouched) + `strobe_encode_stage1_abort()`
    safe LOW termination, verified on assembled `strobe_burst.pio`; read-only `__attribute__((noinline))`
    `strobe prof` CLI presets.
  - **WP2:** `src/detect_shot.[ch]` derives conservative cycle-accurate **1 MHz-sampled HIGH
    envelope** bounds `[W_min, W_max] = [n, n+2]` (equals physical HIGH for notch-free pulses;
    authoritative speed comes from ADC5 `detect_shot_refine()`, `V127-F3`) and fall-to-push delay
    (`< 3 us`, `detect_shot_fall_bounds_from_fifo()`) directly from `src/detect.pio` (`V126-F1`),
    propagates feasible chronological bounds `e_m = max(a_m, e_{m-1} + W_min)` across merged
    chatter while rejecting regressing observer endpoints (`V126-F2`), uses **PIO-domain continuous
    idle confirmation** via `detect.pio`'s `wait 1 pin 0` PC (`DETECT_PIO_IDLE_PC_OFFSET = 1u`,
    `DETECT_PIO_QUIET_MARGIN_US = 2u`, `detect_shot_pio_is_active()`, `V127-F2`, `V128-F1`) so
    CPU-visible `0.2 us` LOW notches while the SM is counting HIGH never split one sampled pass
    into two events (verified on real assembled `detect.pio` across all 75 SM phases at `offset = 0`
    and relocated `offset = 24`), and keeps 64-bit `detect_shot_refine()` checks + direct bit-15
    defense; `src/adc_engine.[ch]` checks `s_ring_dma_unsafe || s_mode_busy` **before**
    `s_bench_capture` and `ADC_MODE_OFF` in `adc_5vin_read()`, makes `adc_capture()` and
    `adc_capture_triggered()` refuse entry or abort before arming capture DMA when `s_ring_dma_unsafe`
    is set (`V127-F1`, `V128-F2`), keeping `ADC_5VIN_STALLED` visible so real `power_fsm.c` refuses
    `STANDBY` immediately and drops a `BENCH_RUNNING` latch after the existing 500 ms debounce
    (6th 100 ms monitor step, `V128-N1`) while preserving healthy capture's `NOT_SAMPLED` behavior,
    gives the wrap tracker one writer path (`ring_start` + IRQ-masked `adc_ring_poll_wrap`), makes
    `adc_armed_snapshot()` strictly read-only on wrap state with IRQs masked only across
    opening/closing brackets (`V126-F3`, `V127-N1`), enforces the 4-way metadata contract (`V126-N1`)
    and `s_mode_busy` non-reentrancy (`V126-N2`), and skips the 32 KB `0x8000` poison fill on
    BURST/IDLE (`V125-N2`).
  - **Verification (software/host/PIO-sim/Release-object only; zero hardware acceptance):** two
    fresh Release ARM builds at `SOURCE_DATE_EPOCH=1796088008` (`Dec  1 2026 01:20:08`) match
    byte for byte (BIN 271468 B `7A35EEFC…A8F70E57`, UF2 543232 B `E523062E…C025F4F`); host x64
    **388/388** and full Win32 32-bit **388/388**; `scope.py` **44/44**; `pitrac-link` **135/135**
    on Windows (6 POSIX skips); `lut_from_controller.py --check` exit 0; **77/77** mutations caught
    in disposable `%TEMP%` copy (`tree_hash.py` `differ: none`)
    ([closure brief](Hardware/firmware/captures/review_2026-11-30_v1.29/REVIEW_BRIEF_v1.29.md)).
  - **Images 1.24–1.28 NOT PASSED (`V124-F1`–`F6`, `N1`–`N4`; `V125-F1`–`F3`, `N1`–`N2`; `V126-F1`–`F4`, `N1`–`N2`; `V127-F1`–`F3`, `N1`; `V128-F1`–`F2`, `N1`; never flashed).**
- **Firmware image 1.23 and matching Pi client passed [independent confirm review](Hardware/firmware/captures/review_2026-11-27_v1.23/INDEPENDENT_REVIEW_v1.23.md)** (protocol 4; the Pi can run any CLI command over the link).
  **V122-F1 closed; not flashed.** Board 5 remains on bought 1.12 in A with r5 in B.
  The software gate is closed; owner-run hardware acceptance starts at §8.11 Step 0.
  1.23 is 1.22's machine code, as 1.22 was 1.21's,
  with only the version changed; their reviews' findings were all off the board.
  - **Images 1.13–1.22 failed their reviews:** V122-F1
    ([review](Hardware/firmware/captures/review_2026-11-27_v1.22/INDEPENDENT_REVIEW_v1.22.md)); V121-F1–F4
    ([review](Hardware/firmware/captures/review_2026-11-27_v1.21/INDEPENDENT_REVIEW_v1.21.md)); V113-F1–F6;
    V114-F1–F8 ([review](Hardware/firmware/captures/review_2026-11-24/INDEPENDENT_REVIEW_v1.14.md));
    V115-F1–F7, 2026-11-26
    ([review](Hardware/firmware/captures/review_2026-11-25/INDEPENDENT_REVIEW_v1.15.md));
    V116-F1–F4, 2026-11-26
    ([review](Hardware/firmware/captures/review_2026-11-26/INDEPENDENT_REVIEW_v1.16.md));
    V117-F1–F3, 2026-11-26
    ([review](Hardware/firmware/captures/review_2026-11-26_v1.17/INDEPENDENT_REVIEW_v1.17.md));
    V118-F1, F2, 2026-11-26
    ([review](Hardware/firmware/captures/review_2026-11-26_v1.18/INDEPENDENT_REVIEW_v1.18.md));
    V119-F1–F3, 2026-11-27
    ([review](Hardware/firmware/captures/review_2026-11-26_v1.19/INDEPENDENT_REVIEW_v1.19.md));
    V120-F1–F4, 2026-11-27
    ([review](Hardware/firmware/captures/review_2026-11-27_v1.20/INDEPENDENT_REVIEW_v1.20.md)).
  - **How:** `CLI` carries a command line through the USB CLI's own dispatcher, so under every
    guard it has. Each command runs under a ticket the board issues (`CLI_BEGIN`), at most once;
    a session's count never wraps. Every answer names the session and the ticket. `CLI_OUT`
    streams the output with offsets, and a keepalive each second. The answer carries the total
    and a CRC.
  - **Cancel and stop:**
    - A request's own cancel is looked for in everything already received before it runs.
    - "Stop asked" and "stopped" are separate flags.
    - These stop: `beam ramp`, `beam sweep` (a 0 ms dwell too), `panel`, `capture trig`, and
      the print-outs of `capture`, `capture trig` and `strobe wave`. A print-out cut short ends
      `# end PARTIAL`; a stop after its last line is too late and leaves it whole. `cal model`
      stops too, and then publishes nothing.
  - **At the USB console, CR LF is one Enter.** 1.15 read the LF as a stop, so `tools/scope.py`
    got one sample.
  - **From the Pi only:** what would cut the Pi's power needs a trailing `confirm`: `forceoff`,
    `reset force`, `bootsel force`, `adc5vcal <volts>`, and `fault clear` while a fault holds the
    rail up. Plain `off` runs only in RUNNING, as the orderly shutdown.
  - **The beam's 25 % is firmware,** on USB and the Pi. It is on the PWM pin's high time, a
    quarter of the period at most, and no change made while the beam runs stretches a pulse on
    the pin. **It binds the pin** (the owner, 2026-11-26): the LED adds the drive chain's
    stretch, measured per board by the new `BRINGUP_NEW_BOARD.md` Step 6.3b. **The carrier stays
    within 1–200 kHz** on every path (it took 1 Hz to 75 MHz), and a saved carrier in that
    range comes back as saved. The first pulse after a change may be short, never long. `beam
    clamp` runs 1 kHz at 25 %.
  - **`capture ... id=<n>`** says the id back in the record's header.
  - **`cal model` and `scan carrier` put the carrier back register for register.** Before, they
    re-planned it from the frequency read back.
  - **`capture`'s acquisition is not stoppable.** With the watchdog armed, one over 0.5 s is
    refused.
  - **Also fixed:** `beam sweep` downwards stepped ~2^31 Hz off between its ends.
  - **Tests:** host 349/349 (new `stop_test`, with the USB console end to end and the beam's pin
    traced in time, and `pi_link_test`); scope 44/44; `pitrac-link` 141/141 on the Pi,
    135 passed and six POSIX-only skipped on Windows; 210 distinct mutations caught
    ([brief](Hardware/firmware/captures/review_2026-11-27_v1.23/REVIEW_BRIEF_v1.23.md)).
- **`pitrac-link` for protocol 4** (`pi/pitrac_link.py`): `cli`, `shell` and a new `cli-cancel`.
  - On the dedicated, single-producer UART, a stop observed at the last pre-write check
    with zero accepted on the first CLI send means not sent; zero on a **retry** means
    abandon the retry and attempt the original ticket's stop, even on two Ctrl-Cs.
    1.23 also checks the counted stop if the retry wait ends in EIO. Failure to
    deliver the abort still leaves UNKNOWN and the ticket.
  - One absolute 1 s write deadline per frame, checked before each write attempt;
    no wall-clock bound on scheduling or close. A known zero on the first CLI failure
    is exit 1; a partial or unknown prefix is UNKNOWN with the ticket.
  - **Ctrl-C never interrupts it part-way:** from `main()` on, SIGINT is counted and acted on
    only while an outcome is still to be had, and each exit is decided at one point, which
    `main()` returns. A query interrupted before its answer exits 130; an update interrupted
    at the last check before its first APPLY write is not applied, and the board drops what this
    run sent it.
  - **One actual UART producer is required:** it asks the board's update state first, and if
    anything is staged it sends nothing of its image and drops nothing. It drops only what its
    own BEGIN started. Possible APPLY with no conclusive reply: outcome unknown, nothing
    dropped; check `upd-status`. Acknowledged APPLY: accepted, not installation complete.
  - It checks output length and CRC.
  - It takes only answers that name its own session and ticket.
  - A port error, or the board answering as older firmware, once the line may have gone out is
    UNKNOWN, with the ticket. So is a `cli-cancel` that cannot hear the answer: from opening
    the port and setting the tty up to a Ctrl-C before the answer. After a restart it says no
    query can recover the outcome.
  - **An outcome once had stands, for every command:** a stdout or stderr that cannot be
    written, a failing close or a failing message about it change no exit. A line its stream
    cannot take goes to the other, an UNKNOWN's ticket included. `cli` output stdout cannot take
    is counted on stderr, and the exit is the board's.
  - **Output holds nothing up:** each stream is written by a thread of its own, 4 KB at a time;
    one that takes nothing for 2 s is given up, and one whose thread cannot start is
    unavailable, the exit unchanged. A command's output never holds up its stop. After an
    accepted apply, the Pi's shutdown is requested before anything is printed.
  - Its exit codes separate ran, not run, stopped, ran-to-end, incomplete and unknown.
  - It still updates protocol-1 boards; no answer at the update prompt (the end of input, a
    Ctrl-C, no stdin at all) is no. The seq file is gone.
  - 141 tests, among them a real SIGINT at every line each command runs (`Sweep`), the tool
    run as its own process with closed or full pipes for stdout and stderr and with thread
    starts refused (`pi/tests/fake_board_process.py`), and a fake board that keeps the
    firmware's update state, behind a transport that stalls and resumes. The suite never runs
    the real `systemctl poweroff`.
- **`tools/scope.py`** sends one terminator and returns only a whole record of its own request:
  the first record after its command's own echo, carrying the id it sent; lines joined across a
  read timeout; the declared samples, in rows of the declared channels, then exactly `# end`;
  for `capture trig`, the trigger where its pre-trigger share puts it. It needs candidate 1.23 or later.
  It says what it cannot tell apart: an earlier request with the same line and the same id
  (accepted for one supervised user at the console). Its tests, `tools/tests/test_scope.py`,
  run its reader against the board's console code (CTest `scope.reader`), and two run with
  pyserial's own timeout.
- **`BENCH_P8_PI.md` 8.11 is ready for the owner, starting at Step 0**:
  - a Step 0 that takes the board to `STANDBY` before the fixture is touched, saying what USB
    `off` does in each state, and that a shutdown times out at 60 s;
  - J4 empty and J3 disconnected;
  - the USB scope's capture, `cli-cancel` against a held port, and two commands with stdout
    closed;
  - a timed stop gate, the beam's 25 % at 1250 Hz, and the carrier's range;
  - exits by state, with a leave path for a powered FAULT.
- **`HANDOFF.md` §3 rule 10:** the procedural safety rules (the open-load stop, eyes off the LED
  bank) bind software on the Pi too. The owner requires the 25 % beam limit to be enforced in
  firmware.
- **`BRINGUP_NEW_BOARD.md` Step 6.3b (new):** each board's drive stretch at TP5, at the
  104.17 kHz carrier itself and at 150 and 200 kHz, against the pin's high time taken from the
  period on the same trace, with a screening uncertainty, PASS / FAIL / INCONCLUSIVE against a
  +5 ns target, and a consistency check across the three. Nothing is claimed between them. On
  the MSO54B: 200 µs records at 6.25 GS/s, measured over every cycle, a reading counting only
  with 1000 cycles and no missed or extra crossing.
- **`HANDOFF.md` §5 rule 10:** word each claim at the layer it was tested, and test at the
  layer it names; remove a hazard rather than guard after it, and sweep it at every line; read
  a procedure's numbers as the instrument will. §7 has the Pi's Tailscale route.
  **`BENCH_P2_BEAM.md`:** what Q2's two-figure reading resolves; re-runs stop at 200 kHz.
- **`tests/extract_functions.py`** matches definitions at column 0 only, as its docstring
  always said, and copies `#define`s, statics and typedefs by name.

---

## 2026-11-24: firmware 1.12, Board 5, 7c.0–7c.3 with two Mira220s, and focusing by the strobe

- **A route to Phase 7c.1** (PROGRESS §6, 2026-11-16).
  - Upstream PiTrac's `feature/pico` branch switches a streaming Mira220 to slave mode with a
    few I²C register writes after each stream start.
  - The finding and the register sequence are recorded in PROGRESS and in
    `BENCH_P5_P7_MIC_CAMERA.md` 7c.1.
  - No code from upstream is copied: it is GPL-2.0-only.
- **Phase 7c.1 written** (`BENCH_P5_P7_MIC_CAMERA.md`): the Mira220 in slave mode, triggered
  by the board. 7c.2 (the second camera) and 7c.3 (the geometry check) are outlined.
- **Two new Pi tools,** in `Software/camera-comparison/scripts/`; see `TRIGGER.md`:
  - `mira220-trigger.sh` switches a streaming Mira220 between master and slave mode.
  - `trigger-capture.sh` keeps the frames the board's triggers produce.
  - The report is `conversion/triggered_frames.py`.
  - Tests: `tests/test-trigger.sh`, `tests/test-trigger-capture.sh` and
    `conversion/test_triggered_frames.py`. They ran on a PC first, and on the Pi from 2026-11-23
    (7c.2 Step 0).
- **7c.0 and 7c.1 analyser plans fitted to four channels** (the owner's analyser). 7c.1 moves two
  probes, so there is a power-down between them. The capture commands wait 1800 s.
- **7c.0 says how to set up a Pi that lacks the Mira220 driver** (board 1's did).
- **Board 1's Pi is set up for 7c** (PROGRESS §6, 2026-11-18). The records: the sensor powers
  down 1 s after a stream stops (trigger tool, `TRIGGER.md`, 7c.1), and a PowerShell-to-ssh
  trap (`HANDOFF.md` §7).
- **7c.0 PASS on board 1** (2026-11-18).
  - 7c.1 now requires channel 5 bridged onto the trigger channel, with a new Step 0 that checks
    the level.
  - `WIRING_DIAGRAM.md` §7.3 now recommends the bridge.
- **7c.1 PASS on board 1** (2026-11-18): the Mira220 in slave mode, one frame per trigger, and
  `t_cam` about 0.2 µs, not the assumed 100–300 µs. The docs carry the measured value.
- **`trigger-capture.sh` fix:** it lost the last frame's tail, up to 4 KB held in v4l2-ctl's
  stdio buffer.
  - The frames now go out on stdout, unbuffered (`stdbuf -o0 … --stream-to=-`).
  - The test fake holds back each frame's tail the same way, and the test checks that every
    frame is whole.
- **Firmware image 1.12 passed independent software review** with three nonblocking wording findings. Installation on board 1 is pending: `BENCH_P8_PI.md` §8.9c.
  - It retires the `J4: NO CAMERA (CR-09)` printouts and comments.
  - It quotes 7c.1's measured `t_cam` (~0.2 µs) where comments assumed 100–300 µs.
  - It makes the 1.11 review's V111-N1 (watchdog bound) and V111-N2 (late-refusal message)
    wording changes.
  - It adds a new host-test case, `fsm.reset_rise_in_message`: 300/300 pass.
  - An independent build reproduced the BIN and UF2 byte-for-byte. The two version loads are
    the only changed instructions. The review findings are recorded in `PROGRESS.md` §6.
- **A correction:** the Mira220 driver writes `0x1001 = 0x41`, not 0. The PROGRESS 2026-11-13
  entry and 7c.0 Step 2 said otherwise; both are corrected.
- **The stand's geometry, and the reasons for it** (`Hardware/Stand/`; PROGRESS §6, 2026-11-19).
  - `README.md`: each part's position relative to the ball, the optimizer's decision chain, the
    check against the built CAD, the two timing models, and how to make a new layout.
  - `tools/stand_geometry.py` reads the assembly STEP and the board. Its output is
    `built/STAND_GEOMETRY_RH.csv`.
  - `reference_003/` holds byte-exact copies of the optimizer's scene and datums.
  - The CAD files are not in the repo yet: the assembly STEP alone is 171.7 MB.
- **`DEVELOPER_GUIDE.md` §4.6** lists the design doc's beam and freeze geometry as not
  reconciled with the stand.
  - The owner confirms the sheet is about 3 cm, not the doc's 3 mm.
  - The doc's 150 mm first-freeze distance was a loose starting value. How early the first
    freeze can really come is limited by the live readback (~0.2 ms): `Hardware/Stand/README.md`
    §4.1.
- **`Hardware/README.md`** lists the stand. Its rules 1 and 4 now match the owner's 7c and
  Phase 8 permissions.
- **A correction:** the impact sound does not always arrive before FIRE. See PROGRESS §6,
  2026-11-19.
- **`Hardware/Stand/README.md` points to `Github-Personal\Faceplate\Faceplate_Design`**, outside
  this repo: the cleaned-up optimizer, weighted020's record, and the stand's CAD.
  - The copy reproduces the recorded scores exactly (PROGRESS §6, 2026-11-19).
  - The README's description of the optimizer's hash checks is corrected.
- **`PITRAC_V2_STAND_GEOMETRY.html`** (new, repo root): the stand's geometry and why it was chosen, as
  one illustrated page. It has to-scale drawings, the decision timeline, and an interactive model of
  the flash positions and the impact sound.
- **`PITRAC_V2_TECHNICAL_GUIDE.html`:**
  - Its speed text and simulator now describe the 50 %-of-peak length for the ~30 mm sheet:
    a modelled ~38 mm, to be calibrated. 72.67 mm, set on 2026-11-19, was the full-contact
    length and wrong for this use (PROGRESS §6, 2026-11-20).
  - Its stand-off label now gives the built stand's 368.8 mm.
- **`Hardware/firmware/SHOT_PATH_PLAN.md`** (new): the workbench's firmware compatibility handoff,
  checked against the firmware and the controller file.
  - It lists the owner's decisions D1–D8 and work packages WP0–WP6 for the detected-shot
    path.
  - It records the owner's direction: the first flash as soon as reasonable, at any speed
    (§2a, D2, D8).
  - A plan; no firmware changed.
- **7c.3 PASS** (`BENCH_P5_P7_MIC_CAMERA.md`; desk work, 2026-11-20). With 7c.1's `t_cam`, the
  first freeze clears the sheet at every speed. Four whole-ball freezes fit CAM0's view at
  100 m/s if the first flash comes within 289 µs of the trailing edge (47.33 mm spacing).
- **A correction:** the live readback's baseline is ready about 0.2 ms after the switch to
  BURST (198–200 µs on board 1), not 0.4 ms. The 440 µs figure was a whole record, taken while
  the ADC ran at half rate.
  - Corrected: the plan, the Stand README, the stand page, `ARCHITECTURE.md` and
    `DEVELOPER_GUIDE.md`.
  - Three firmware comments wait for the next image (PROGRESS §6, 2026-11-20).
- **The owner decided D1–D8** for the detected-shot path (`SHOT_PATH_PLAN.md` §3a; PROGRESS §8).
  - The ADC switches to current monitoring at the trailing edge (D2).
  - The live fallback is upstream PiTrac's driver pattern (D4).
  - Pulse 0 is fixed at the width that keeps a 100 m/s shot sharp, about 9 µs (D8).
  - **D3 changes a reviewed live-strobe limit:** the span rises from 30 ms to 150 ms, with only
    the first 30 ms watched. It is made in WP5, under independent review.
  - No firmware changed.
- **A TXS0108E per camera** (the owner, 2026-11-20). One module fed from camera 0 would have driven
  an unpowered camera 1, because a Mira220's 1.8 V is up only while it streams.
  - Changed in `WIRING_DIAGRAM.md` (with a new drawing), `BRINGUP_NEW_BOARD.md` Step 13.4 and the
    technical guide's text.
  - The guide's Figures 2.1 and 2.2 were redrawn on 2026-11-24 with a module per camera, with
    B5/A5 jumpered onto B1/A1 on both modules. Figure 2.2 shows each breakout pin by pin.
- **Phase 7c.2 written** (`BENCH_P5_P7_MIC_CAMERA.md`): two Mira220s triggered by the board. No
  firmware change.
- **The Pi tools take two Mira220s** (`Software/camera-comparison`, `TRIGGER.md`):
  - `configure-cameras.sh --bus N`;
  - `trigger-capture.sh` with two `--config`;
  - a new pair report, `conversion/triggered_pairs.py`.
  - Tested under Git Bash on a PC: 109 + 30 + 47 checks and 17 unit tests. On the Pi
    (2026-11-23): the 30 + 47 checks and the 17 unit tests pass.
- **Board 5 brought up through §12** (2026-11-23). It is the COM10 board of the rework batch. The
  partition table is in, r5 is in B and 1.12 in A.
  - A 5 s wait after `picotool reboot -u` is now in `BRINGUP_NEW_BOARD.md` Step 1.3,
    `BENCH_P8_PI.md` §8.7 and `HANDOFF.md` §7. A command sent sooner fails.
  - Step 1.3 covers a board that arrives flashed flat.
  - `BENCH_REWORK_CHECK.md` §3 now takes each board's image from `PROGRESS.md` §10, not r5 by
    rule.
  - The test points can be probed from the back of a powered board: no other-net pad within
    6 mm there, and every via tented (`BRINGUP_NEW_BOARD.md` §2.1, Steps 7.1 and 12.2;
    `HANDOFF.md` §3 rule 8).
  - Steps 6.2 and 6.3 have a method without a scope or analyser: readback and §9 for 6.2, and
    TP5 on a DMM for U9's clamp.
  - **§8–§11 PASS:** phase 1320 ticks (400 ns), vref 3.270 V, Vos +6.2 mV. `BRINGUP_NEW_BOARD.md`
    9.4 and 10.5 add Boards 4 and 5, and 10.3 accepts an ADC5 reading up to ~3700.
  - Board 5 has no soldered leads, so `BRINGUP_NEW_BOARD.md` 12.2 and `NEXT_BOARD_REV.md` no
    longer name it as the lab board.
  - ADC0 at rest: "under 10 codes" was tighter than the ADC's own offset (board 1 read 9–12).
    It is now "about 10, 12 at most", plus a DMM on TP4 (under 2 mV) for a small standing
    current (`BRINGUP_NEW_BOARD.md` 12.3, `BENCH_P6_STROBE.md`, `BENCH_REWORK_CHECK.md`).
  - **§12 PASS:** U5's clamp 134 µs; 9 A at level 436 (42.58 %).
  - `BENCH_P8_PI.md` "First seating" gives R39's true edge gaps (0.38–0.57 mm, clips only). It
    adds a no-clip equivalent: J8.37 and J8.10 read in `STANDBY` through jumper wires in the
    empty J8 socket.
  - **Board 1's Pi on Board 5:** one clean `on`/`off`, and 1000 link pings with 0 failed.
  - **7c.2 Step 0 PASS:** the second camera's overlay is in, and both Mira220s are listed,
    configured and streaming. A Pi reboot keeps the rail up.
  - **7c.2 Steps 3–5 PASS on the firmware and Pi side** (2026-11-24): 12 handshakes, `t_cam`
    0.207–0.240 µs, and every frame paired. A 50-shot soak followed: 50 of 50, all paired.
    Camera 0 is on bus 10 (CAM/DISP 0). The analyser parts are still to run.
  - **The first live session found no LED current** (2026-11-24): an open load at J3. Once the
    owner fixed J3, 9 A solved at level 437 (42.68 %), and the flashes light both cameras.
- **Focusing by the board's strobe** (2026-11-24, `Software/camera-comparison/FOCUS.md`):
  - **`Hardware/firmware/tools/strobe_focus.ps1`** (new): paced live flashes, after BRINGUP
    12.3's checks and staircase and `strobe cal`. Every pulse is judged, and it always ends with
    `strobe live off`.
  - **`focus-preview.sh --hold-flash`:** the preview shows the latest flash-lit frame for up to 3
    s. Four new tests; all 66 preview tests pass on the PC and on the Pi.
  - **`Hardware/firmware/tools/focus_meter.py`** (new): a live sharpness score of each full
    flash-lit frame, for the peak-and-lock focus of `The_One_Board_To_Rule_Them_All.md` §18.2.
  - Both cameras focused (2026-11-24). **`strobe_focus.ps1 -WidthUs "100,20,10"`** compares
    pulse widths in one session. On this bench at 9 A the ball reads 90 / 17.5 / 9 codes (SNR
    64 / 23 / 19), linear in width.
  - **The Mira220 has no analogue gain** (the driver fixes it at 1×). **12-bit output** raised
    the ball's SNR ×1.07–1.29, most at 10 µs, at the same 89 fps. The ball 7 cm closer: ×1.2–1.3
    brighter, still in focus.
- **CR-09's next-layout plan corrected** (`NEXT_BOARD_REV.md`, 2026-11-21):
  - a translator per camera, each fed from its own camera's 1.8 V (a VDDIO pin per camera on
    J4). One translator on a local 1.8 V regulator would drive a camera that is off;
  - "the strobe inputs never read high" becomes "never guaranteed to read high".

---

## 2026-11-16: firmware 1.11, the Pi link and updates from the Pi, Phases 6–8 on board 1

Everything since `b467166` ("Working live pulses after rework", 2026-10-15).

### Where things stand at this commit

- **Board 1** (UID `a764f5332ca5ac53`) runs **image 1.11** in partition A. Image 1.7 is in B as the fallback.
  - **Phase 6 (strobe):** complete (2026-11-10).
  - **Phase 8 (real Pi):** first seating, 8.0b and 8.1–8.10 all PASS (2026-11-02 to 2026-11-12).
  - **Phase 7 (cameras):** 7a and 7b PASS (2026-11-13). 7c.0 is next.
- **Board 4** (one of three additional original boards) shipped on image 1.5, in partition A
  (2026-11-11).
- **Not yet written:**
  - reported ball velocity;
  - the Phase 5 onset detector and mic veto;
  - a strobe fired from a detected ball pass;
  - the shot messages on the Pi link;
  - 7c.1 onward, which needs the Mira220 in external-trigger mode.

### Firmware (`Hardware/firmware/src/`)

Every image went through an independent review. Images that failed review (r3, r4, 1.4, 1.6,
1.8, 1.9, 1.10) were fixed in the next image and never ran on a board. Host tests went from
78 at `a8e08b3` to **299** at 1.11, with mutation checks on every image.

- **Live strobe readback fix** (image `Oct 15 2026 22:09:11`, on board 1 2026-10-16):
  - A pulse is now a run above an absolute floor (baseline + 12 codes, about 72 mA).
  - Each pulse reports a settled level and a held level.
  - OVERCURRENT gains the held level over 10.8 A alongside the existing plateau and
    single-sample checks. It also latches when any two of three consecutive samples exceed
    10.8 A (the owner's choice).
  - A new SHAPE verdict ends live mode when a pulse overshoots or dips.
  - Fixes the 2026-10-13 finding: a turn-on spike could hide the pulse, or a stuck-on current.
- **Phase 8 preparation** (r2, 2026-10-19):
  - J8.37 is driven only while a Pi's 3V3 is up.
  - The USB reboot paths are closed, so `picotool -f` can no longer reboot a running board.
  - Halt telemetry (`hist`, `telemetry.c`).
  - A strobe session cap derived from `strobe cal`.
  - A config-store sequence fix.
- **The Pi serial link and firmware updates from the Pi** (r3–r5, version 1.1, 2026-10-20):
  - UART1 framing with CRC-16 and a sequence byte (`link_frame.c`), the protocol
    (`link_proto.c`) and the service loop (`pi_link.c`).
  - An A/B partition table (`partition_table.json`, built as `pitrac_pt.uf2`).
  - Try-before-you-buy images: an image buys itself at the end of init, and one that never gets
    there is rolled back within about 17 s.
  - `fw_update.c` and `fw_layout.c` write an image sent from the Pi and verify it with SHA-256
    (`sha256.c`).
  - The update note and the telemetry mirror live in RAM that survives the reboot into the new
    image. `tools/check_retained.cmake` stops the build if either one moves.
- **1.2:** r5's code with only the version changed, for the update test. **1.3:** the 10 s
  shutdown holdoff (owner) and two label fixes.
- **Phase 7: the camera handshake** (1.4, fixed in 1.5):
  - PIO1 runs the handshake (`cam_handshake.pio`): the trigger on GPIO10, both camera strobes on
    GPIO8/9, and `t_cam`.
  - FIRE comes at max(first delay, t_cam). `CAM_TIMEOUT` fires nothing.
  - `strobe_gate.pio` gates a dry burst on FIRE.
  - New commands: `cam`, `cam shot` and `cam trig`. `gpio 10 1` is refused while the rail is down,
    a fault is latched or a handshake is running.
  - Code: `camera.c`, `cam_plan.c`.
- **Calibration fixes for board 4** (1.6, released as 1.7):
  - `cal demod` gains a 30 % floor and restores the phase.
  - The saved detect threshold is restored at boot.
  - `cfg save` names its fix.
  - `level` is back to reading the current phase only.
  - The pure maths is split into `cal_math.c` so it can be host-tested.
- **The strobe with a Pi present** (1.8 to 1.11):
  - Live mode may run with a Pi powered. It then arms no watchdog (the owner's decision), and the
    session ends if a Pi appears or goes away.
  - Pi presence is read fresh: the 3V3 sensed now, plus the power FSM's classification.
  - `reset`, `bootsel` and `cfg save` treat a sensed 3V3 as a Pi.
  - `reset` and `bootsel` check again right before the reboot, and refuse while POWERING_ON.
- **Build** (`CMakeLists.txt`):
  - The version is in the IMAGE_DEF (now 1.11).
  - `PITRAC_TBYB` is on by default.
  - `PITRAC_TEST_TRIAL_HANG` builds a test image for rollback.
  - The partition table is built as a UF2.
  - The retained-RAM check runs after every link.

### Host tests (`Hardware/firmware/tests/`)

- **New suites:** `cal_math`, `cam_pio`, `cam_plan`, `config_store`, `engine`, `fw_update`,
  `link`, `strobe_fsm` and `telemetry`. Existing suites (power FSM, strobe live, strobe plan,
  ADC ring, service) gained cases.
- **`pio_sim.c`** runs the PIO programs in a cycle model.
- **`rom_scan.c`** reproduces the boot ROM's partition scanner, as the oracle for update tests.
- **`sdk_standin/`** lets real sources compile on the host.

### The Pi side (`Hardware/firmware/pi/`, new)

- **`pitrac-rpi5-on.service`** raises RPI5_ON (J8.15) once userspace is up.
- **`pitrac-rpi5-on-shutdown.sh`** is the shutdown hook.
- **`90-pitrac-persistent.conf`** keeps the journal across power cycles.
- **`pitrac_link.py`** (`pitrac-link`) is the serial link and the firmware updater.
- **`install.sh`** installs the above. Tests: Python, and the shutdown hook.

### Tools (`Hardware/firmware/tools/`)

- **`pulsegen/`** (new): Pico or Pico 2 test equipment that answers the camera trigger with a
  delayed strobe pair, for 7b. Measured 10–18 ns late on a Pico 2.
- **`p8_cycles.ps1`** (new): runs and checks the 8.5 boot/shutdown cycles over the board's CLI.
- **`check_retained.cmake`** (new): see Build.
- **`flash_swd.sh`** now refuses by default. SWD overwrites the partition table, and a
  try-before-you-buy image never starts after an SWD reset.
- **`check_doc_links.py`** also checks `Hardware/firmware/pi/*.md` and this file.

### Bench results

- **Phase 6, board 1: complete (2026-11-10).**
  - The readback fix was checked live (2026-10-16).
  - 6c Step 3 reached 30 % (2.9 A), with ADC0 within 0.5 % of the Saleae.
  - Step 4: `strobe cal 9` solved level 439 (42.87 %), confirmed at 9.02 A.
  - Steps 4b and 5: bursts at 9 A. The VIR boost goes into hiccup after 50 µs and 100 µs
    pulses (CR-25), and the bank is about 600 µF.
  - Then the session-cap check and Step 6.
- **Phase 8, board 1, with a new Pi 5** (prepared off the board 2026-10-26):
  - 8.0b, 2026-11-02: the no-Pi firmware checks.
  - 8.7, 2026-11-09: the partition table, try-before-you-buy and rollback.
  - First seating and 8.1–8.6, 2026-11-09.
  - 8.8 and 8.9, 2026-11-10: the serial link, and image 1.2 installed from the Pi.
  - 8.9b, 2026-11-12: image 1.7 from the Pi.
  - 8.10, 2026-11-12: the strobe with a Pi present, on 1.11.
- **Phase 7, board 1, 2026-11-13: 7a and 7b PASS.**
  - In 7b, `t_cam` reads 44–63 ns above the analyser.
  - The burst starts 4.0–4.9 µs after FIRE.
  - One stray trigger edge at PSU-on came from the test Pico's input (RP2350 erratum E9), not
    from the board.
- **Board 4:** bring-up started 2026-11-11 (owner).
- **The additional original boards:**
  - A rework plan and check protocol: 162 kΩ across R80, 2 pF C0G across C68/C70, and 1 µF at
    Q9's gate.
  - The COM10 board (UID `6093584a7790419d`) clips at 8 % and 25 % duty. Its optical acceptance
    is pending.

### Decisions recorded (PROGRESS §8)

All by the owner.

- **2026-10-16, the strobe:**
  - A session gate ceiling comes from the calibration, with 70 % kept as the outer bound.
  - `BURST_CHARGE_MAX_MC` stays at 6 mC.
  - Phase 6 thermals are closed on board 1.
  - The next board keeps the boost's hiccup and adds a VIR monitor (CR-25).
- **2026-10-19:** firmware updates from a board-powered Pi are done in firmware: A/B
  partitions and try-before-you-buy, with no hold-up hardware.
- **2026-11-09:**
  - A Pi may sit on J8 for Phase 8 before Phases 2–7 are complete.
  - After an unrequested Pi halt, the rail stays up.
- **2026-11-10:** the shutdown holdoff is 10 s.
- **2026-11-12:**
  - This revision's five prototype boards are brought up by hand. The guided calibration
    (CR-29) waits for the next revision.
  - Live strobe mode arms no watchdog while a Pi is powered.
  - `BENCH_P8_PI.md` §8.10 is approved.
- **2026-11-13:** for 7c, a Pi may sit on J8 and a camera on J4, the camera only through a
  TXS0108E module. The safety rules in `HANDOFF.md`, `CLAUDE.md` and `AGENTS.md` follow.

### Documents

- **[`BRINGUP_NEW_BOARD.md`](Hardware/firmware/BRINGUP_NEW_BOARD.md):** rewritten as a
  step-by-step protocol with a per-board sign-off.
- **[`BENCH_P8_PI.md`](Hardware/firmware/BENCH_P8_PI.md):** new 8.0b, first seating, 8.7, 8.8,
  8.9, 8.9b and 8.10.
- **[`BENCH_P5_P7_MIC_CAMERA.md`](Hardware/firmware/BENCH_P5_P7_MIC_CAMERA.md):** Phase 7
  procedures 7a, 7b and 7c.0, and the outline of 7c.1.
- **[`BENCH_P6_STROBE.md`](Hardware/firmware/BENCH_P6_STROBE.md):** 6c after the readback fix
  (Steps 4, 4b and 5, and the session cap).
- **[`NEXT_BOARD_REV.md`](Hardware/firmware/NEXT_BOARD_REV.md):**
  - **New change requests:**
    - CR-25: the boost hiccup;
    - CR-26: recovering the RP2354 from a seated Pi;
    - CR-27: J8.17 has no copper;
    - CR-28: a temperature sensor at the beam LED;
    - CR-29: a guided self-calibration.
  - **CR-09:** the camera does not level-shift, and the trigger must be held low through boot.
  - **Rework:** existing-board rework with the owner's available parts.
  - **A correction:** the OPA4323's bandwidth is 20 MHz, not 8 MHz.
- **New:**
  - [`REWORK_ORIGINAL_BOARDS.md`](Hardware/firmware/REWORK_ORIGINAL_BOARDS.md) and
    [`BENCH_REWORK_CHECK.md`](Hardware/firmware/BENCH_REWORK_CHECK.md);
  - [`pi/README.md`](Hardware/firmware/pi/README.md).
- **Flashing under try-before-you-buy and the partition table:** `SETUP.md`, `START_HERE.md`,
  `BENCH.md`, `HANDOFF.md`. Use `picotool load -x`, or `bootsel` at the CLI.
- **`BENCH_P3_DETECT.md`:** the sizing correction, and the `level` command.
- **`BENCH_P2_BEAM.md`:** the 35 % effective-duty ceiling.
- **`ARCHITECTURE.md`** and **[`DEVELOPER_GUIDE.md`](DEVELOPER_GUIDE.md):**
  - the new modules;
  - the UART protocol (now implemented) and firmware updates from the Pi;
  - the roadmap.
- **[`Hardware/README.md`](Hardware/README.md):** the phase table.
- **New reference documents at the repo root:**
  - [`WIRING_DIAGRAM.md`](WIRING_DIAGRAM.md): the system harness and pinout, including the
    cameras through one TXS0108E;
  - [`LIGHT_SHEET_TRIGGER_THEORY.md`](LIGHT_SHEET_TRIGGER_THEORY.md): the light-sheet trigger's
    theory and ball-speed estimation;
  - [`PITRAC_V2_VS_V1.md`](PITRAC_V2_VS_V1.md): a comparison with the current PiTrac;
  - `PITRAC_V2_TECHNICAL_GUIDE.html`: a single-page reference combining the three.
- **Repo hygiene:**
  - `.gitattributes` keeps `Hardware/firmware/pi/**` LF, because systemd units break on CRLF.
  - `.gitignore` covers `build_hang/` and `build_v*/`.
  - This changelog.

**Not in the commit:** analyser captures (`Hardware/firmware/captures/`) and build outputs
(`*.uf2`, `*.elf`, `build*/`) are gitignored.
